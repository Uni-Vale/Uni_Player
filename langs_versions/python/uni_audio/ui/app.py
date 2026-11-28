"""UI process entry point.

Order matters here:

1. set up logging;
2. run the Vulkan/DXGI/DRM bootstrap *before* QGuiApplication (RHI backend is
   read from the environment during Qt initialization);
3. create the QML application and attach native window effects;
4. start the IPC client and keep it independent from the audio backend.

The window's close button only closes the UI process.  The backend keeps
playing, which is verified by the reconnect test.
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import sys
import time
from pathlib import Path
from typing import Any

from .. import __version__
from ..constants import APP_NAME
from ..log_setup import setup_logging
from ..winshell import set_process_app_id
from ..paths import ui_activation_path, ui_lock_path, ui_log_path
from .graphics import apply_to_qt, configure_graphics, log_runtime_graphics

log = logging.getLogger(__name__)
_QUIET_TEARDOWN = False

_PROJECT_ROOT = Path(__file__).resolve().parents[2]


def _install_qt_logging() -> None:
    from PySide6.QtCore import QtMsgType, qInstallMessageHandler

    levels = {
        QtMsgType.QtDebugMsg: logging.DEBUG,
        QtMsgType.QtInfoMsg: logging.INFO,
        QtMsgType.QtWarningMsg: logging.WARNING,
        QtMsgType.QtCriticalMsg: logging.ERROR,
        QtMsgType.QtFatalMsg: logging.CRITICAL,
    }

    def handler(mode: Any, context: Any, message: str) -> None:
        if "QWaylandTextInputv3" in message and "disableSurface" in message:
            # Harmless focus-change chatter from Qt's Wayland text-input plugin.
            logging.getLogger("qt").debug("%s", message)
            return
        if _QUIET_TEARDOWN:
            # QML context properties are nulled while the engine is being torn
            # down; those binding warnings are noise, not runtime failures.
            return
        try:
            logging.getLogger("qt").log(levels.get(mode, logging.INFO), "%s", message)
        except Exception:
            pass

    qInstallMessageHandler(handler)


class UiApplication:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.graphics = configure_graphics(args.gfx)
        _install_qt_logging()

        from PySide6.QtCore import QLockFile, QTimer
        from PySide6.QtGui import QGuiApplication, QIcon
        from PySide6.QtNetwork import QHostAddress, QTcpServer, QTcpSocket
        from PySide6.QtQml import QQmlApplicationEngine
        from PySide6.QtQuick import QQuickWindow

        self._QTcpServer = QTcpServer
        self._QTcpSocket = QTcpSocket
        self._QHostAddress = QHostAddress
        self._QTimer = QTimer

        set_process_app_id()
        self.app = QGuiApplication(sys.argv[:1])
        self.app.setApplicationName(APP_NAME)
        self.app.setApplicationDisplayName(APP_NAME)
        self.app.setApplicationVersion(__version__)
        try:
            from ..icons import system_tray_icon

            icon = system_tray_icon()
            if icon is not None:
                self.app.setWindowIcon(icon)
        except Exception:
            pass

        self._relaunch_attempt = 0
        self._lock = QLockFile(str(ui_lock_path()))
        self._lock.setStaleLockTime(30_000)
        self._server: Any = None
        self._window: Any = None
        self._bridge: Any = None
        self._ipc: Any = None
        self._engine: Any = None

        self._open_paths = _resolve_paths(getattr(args, "paths", []) or [])
        self._connections: list[Any] = []

        if not self._lock.tryLock(0):
            # The first instance may still be starting its activation server
            # (Explorer launches one process per selected file), so retry briefly.
            activated = False
            for _attempt in range(15):
                if self._activate_existing(self._open_paths):
                    activated = True
                    break
                time.sleep(0.2)
            if not activated:
                from ..log_setup import describe_lock_failure

                log.error("UI lock not acquired: %s", describe_lock_failure(self._lock, ui_lock_path()))
            raise SystemExit(0)

        # Qt 6.12 no longer exposes QVulkanInstance in this binding.  Setting
        # the graphics API is still required; QSG_RHI_BACKEND was set by the
        # bootstrap before QGuiApplication.
        self.qt_api = apply_to_qt(self.graphics)
        log.info("Selected Qt graphics API: %s", self.qt_api)
        from ..security import LOW_INTEGRITY_HELP, integrity_level

        level = integrity_level()
        log.info("Process integrity level: %s", level)
        if level == "low":
            log.warning(LOW_INTEGRITY_HELP)

        from .bridge import UiBridge
        from .ipc_client import UiIpcClient
        from .window_effects import (
            WINDOW_CORNER_RADIUS,
            apply_native_blur,
            log_window_diagnostics,
            apply_window_rounding,
            enable_native_frame_animations,
            prepare_window,
        )

        from .fs_browser import FileBrowser

        self._ipc = UiIpcClient()
        self._ipc.start()
        self._bridge = UiBridge(
            self._ipc,
            autostart_backend=not self.args.no_autostart,
        )
        self._bridge.quitRequested.connect(self.app.quit)

        engine = QQmlApplicationEngine()
        self._engine = engine
        engine.warnings.connect(self._on_qml_warnings)
        engine.rootContext().setContextProperty("bridge", self._bridge)
        engine.rootContext().setContextProperty("queueModel", self._bridge.queue_model)
        self._fs = FileBrowser()
        engine.rootContext().setContextProperty("fs", self._fs)
        qml_file = Path(__file__).with_name("qml") / "Main.qml"
        engine.load(str(qml_file))
        roots = engine.rootObjects()
        if not roots:
            log.error("QML failed to load: %s", qml_file)
            raise SystemExit(1)
        window = roots[0]
        if not isinstance(window, QQuickWindow):
            log.error("QML root object is not a QQuickWindow")
            raise SystemExit(1)
        self._window = window
        prepare_window(window)
        self._bridge.attach_window(window)

        selected_gpu = ""
        if self.graphics.is_vulkan and self.graphics.vulkan_index is not None:
            for device in self.graphics.vulkan_devices:
                if device.index == self.graphics.vulkan_index:
                    selected_gpu = f" · {device.name}"
                    break
        if self.graphics.is_fallback:
            selected_gpu += " · fallback"
        blur = apply_native_blur(window)
        self._blur_mode = blur.mode
        self._bridge.set_graphics_info(
            f"{self.graphics.api_name}{selected_gpu}",
            blur.message,
        )
        log.info("Blur: %s (%s)", blur.mode, blur.message)

        window.sceneGraphError.connect(self._on_scene_graph_error)
        window.sceneGraphInitialized.connect(self._on_scene_graph_initialized)
        window.show()
        # Native minimize/restore animation (Windows only; no-op elsewhere).
        enable_native_frame_animations(window, self.app)
        log_window_diagnostics(window)

        # Files passed on the command line (Explorer "Open with" / context menu).
        if self._open_paths:
            self._bridge.queue_open_paths(self._open_paths)

        # The native window region and the QML glass surface must describe the
        # same rounded rectangle.  On Windows this also clips DWM acrylic to
        # the corners instead of leaving square backdrop slivers; on X11 it
        # uses the shape extension.  Wayland composites the alpha surface, and
        # the QML mask below provides the same geometry there.
        self._window_radius = WINDOW_CORNER_RADIUS
        self._window_rounding = apply_window_rounding
        self._rounding_timer = self._QTimer(self.app)
        self._rounding_timer.setSingleShot(True)
        self._rounding_timer.setInterval(60)
        self._rounding_timer.timeout.connect(self._apply_window_rounding)
        window.widthChanged.connect(self._schedule_window_rounding)
        window.heightChanged.connect(self._schedule_window_rounding)
        self._apply_window_rounding()

        self._QTimer.singleShot(300, self._verify_runtime_graphics)

        self._server = QTcpServer()
        self._server.newConnection.connect(self._on_new_connection)
        if self._server.listen(self._QHostAddress.LocalHost, 0):
            try:
                ui_activation_path().write_text(
                    json.dumps({"port": int(self._server.serverPort())}), encoding="utf-8"
                )
            except OSError:
                log.debug("Could not write UI activation endpoint", exc_info=True)
        else:
            log.warning("Could not start UI activation server: %s", self._server.errorString())

        self.app.aboutToQuit.connect(self._cleanup)
        if args.smoke_test > 0:
            log.info("Smoke test: will exit after %.1f seconds", args.smoke_test)
            self._QTimer.singleShot(max(0.2, args.smoke_test) * 1000, self.app.quit)
        if args.open_playlist:
            window.setProperty("playlistOpen", True)
        if args.screenshot:
            delay_ms = max(200, int(args.screenshot_delay * 1000))
            self._QTimer.singleShot(delay_ms, self._capture_screenshot)

    # ------------------------------------------------------------------
    # Single instance
    # ------------------------------------------------------------------
    def _activate_existing(self, paths: list[str] | None = None) -> bool:
        """Hand the request to the already running UI instead of opening a new one."""
        try:
            payload = json.loads(ui_activation_path().read_text(encoding="utf-8"))
            port = int(payload["port"])
        except (OSError, ValueError, KeyError, json.JSONDecodeError):
            return False
        if sys.platform.startswith("win"):
            try:
                # Let the running instance take the foreground from us.
                import ctypes

                ctypes.WinDLL("user32").AllowSetForegroundWindow(-1)  # ASFW_ANY
            except Exception:
                pass
        socket = self._QTcpSocket()
        socket.connectToHost(self._QHostAddress.LocalHost, port)
        if socket.waitForConnected(500):
            message = json.dumps({"cmd": "open", "paths": list(paths or [])}) if paths else "raise"
            socket.write(message.encode("utf-8") + b"\n")
            socket.waitForBytesWritten(300)
            socket.flush()
            socket.disconnectFromHost()
            if socket.state() != self._QTcpSocket.SocketState.UnconnectedState:
                socket.waitForDisconnected(300)
            return True
        return False

    def _on_new_connection(self) -> None:
        if self._server is None:
            return
        while self._server.hasPendingConnections():
            connection = self._server.nextPendingConnection()
            if connection is None:
                continue
            self._connections.append(connection)
            connection.readyRead.connect(lambda c=connection: self._on_connection_data(c))
            connection.disconnected.connect(lambda c=connection: self._drop_connection(c))
            if connection.bytesAvailable():
                self._on_connection_data(connection)

    def _drop_connection(self, connection: Any) -> None:
        try:
            self._connections.remove(connection)
        except ValueError:
            pass
        connection.deleteLater()

    def _on_connection_data(self, connection: Any) -> None:
        try:
            raw = bytes(connection.readAll()).decode("utf-8", "replace")
        except Exception:
            raw = ""
        for line in raw.splitlines():
            line = line.strip()
            if not line:
                continue
            paths: list[str] = []
            if line.startswith("{"):
                try:
                    data = json.loads(line)
                    if data.get("cmd") == "open":
                        paths = [str(p) for p in data.get("paths", []) if str(p).strip()]
                except (ValueError, AttributeError):
                    pass
            if paths and self._bridge is not None:
                # Same window, same backend: replace the queue and play.
                self._bridge.queue_open_paths(paths)
            self._raise_window()
        connection.disconnectFromHost()

    def _raise_window(self) -> None:
        if self._window is None:
            return
        try:
            from PySide6.QtCore import Qt

            if self._window.windowState() & Qt.WindowState.WindowMinimized:
                self._window.showNormal()
            self._window.show()
            self._window.raise_()
            self._window.requestActivate()
        except Exception:
            log.debug("Could not raise existing window", exc_info=True)

    # ------------------------------------------------------------------
    # Runtime checks / cleanup
    # ------------------------------------------------------------------
    def _on_qml_warnings(self, warnings: list[Any]) -> None:
        for warning in warnings:
            log.warning("QML: %s", warning)

    def _on_scene_graph_error(self, error: Any, message: str) -> None:
        log.error("Qt scene graph error (%s): %s", error, message)
        # Do not silently pretend Vulkan worked.  The app keeps running and
        # can be restarted with --gfx d3d11 / --gfx opengl.
        # The best candidate did not come up: move to the next one in the
        # priority chain by restarting the UI (the RHI backend cannot be
        # switched inside a running process).
        nxt = self.graphics.attempt + 1
        if nxt < len(self.graphics.chain) and not self._relaunch_attempt:
            log.warning("Renderer %s failed; relaunching with %s",
                        self.graphics.backend, self.graphics.chain[nxt])
            self._relaunch_attempt = nxt
            self.app.quit()
            return
        if self._bridge is not None:
            self._bridge.set_graphics_info(
                f"Ошибка рендера: {self.graphics.api_name}",
                "Попробуйте запустить UI с --gfx d3d11 (Windows) или --gfx opengl (Linux).",
            )

    def _schedule_window_rounding(self, *_args: Any) -> None:
        timer = getattr(self, "_rounding_timer", None)
        if timer is not None:
            timer.start()

    def _apply_window_rounding(self) -> None:
        window = getattr(self, "_window", None)
        if window is None:
            return
        try:
            self._window_rounding(window, self._window_radius)
            # KWin stores the blur region as window geometry, so a resize
            # needs a fresh rounded region (Windows keeps its DWM backdrop).
            if getattr(self, "_blur_mode", "") == "kwin-x11":
                from .window_effects import apply_native_blur

                apply_native_blur(window)
        except Exception:
            log.debug("Native window rounding failed", exc_info=True)

    def _on_scene_graph_initialized(self) -> None:
        log_runtime_graphics(self._window)

    def _verify_runtime_graphics(self) -> None:
        log_runtime_graphics(self._window)

    def _capture_screenshot(self) -> None:
        if self._window is None or not self.args.screenshot:
            return
        path = Path(self.args.screenshot).expanduser().resolve()
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            image = self._window.grabWindow()
            if image.save(str(path), "PNG"):
                log.info("UI screenshot saved to %s", path)
            else:
                log.warning("Could not save UI screenshot to %s", path)
        except Exception:
            log.exception("UI screenshot failed")

    def _cleanup(self) -> None:
        global _QUIET_TEARDOWN
        _QUIET_TEARDOWN = True
        try:
            if self._server is not None:
                self._server.close()
            try:
                ui_activation_path().unlink(missing_ok=True)
            except OSError:
                pass
        except Exception:
            pass
        if self._bridge is not None:
            try:
                self._bridge.shutdown()
            except Exception:
                log.debug("Bridge shutdown error", exc_info=True)
        if self._ipc is not None:
            self._ipc.stop()
            self._ipc.join(timeout=1.5)
        if self._lock is not None:
            self._lock.unlock()
            self._lock = None

    def run(self) -> int:
        return int(self.app.exec())


def _resolve_paths(raw: list[str]) -> list[str]:
    """Absolute paths for files given on the command line (cwd differs per launch)."""
    result: list[str] = []
    for item in raw:
        text = str(item).strip().strip('"')
        if not text:
            continue
        try:
            result.append(str(Path(text).expanduser().resolve()))
        except OSError:
            result.append(text)
    return result


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="uni_audio.ui", description="UNI Audio UI")
    parser.add_argument(
        "paths",
        nargs="*",
        help="audio files or folders to open (an already running window is reused)",
    )
    parser.add_argument(
        "--gfx",
        default=os.environ.get("UNI_AUDIO_GFX", "auto"),
        choices=["auto", "vulkan", "d3d11", "d3d12", "opengl", "software"],
        help="Qt RHI backend, tried first; then the GPU-preferred and platform default APIs (auto: d3d11 on Windows, opengl on Linux)",
    )
    parser.add_argument("--verbose", action="store_true", help="enable debug logging")
    parser.add_argument(
        "--no-autostart",
        action="store_true",
        help="do not launch the backend automatically when it is not running",
    )
    parser.add_argument(
        "--smoke-test",
        type=float,
        default=0.0,
        metavar="SECONDS",
        help="load the UI, then exit automatically (diagnostics)",
    )
    parser.add_argument("--screenshot", default="", help="save a UI screenshot (diagnostics)")
    parser.add_argument(
        "--open-playlist",
        action="store_true",
        help=argparse.SUPPRESS,
    )
    parser.add_argument(
        "--screenshot-delay",
        type=float,
        default=1.2,
        metavar="SECONDS",
        help="delay before taking --screenshot",
    )
    parser.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    setup_logging("uni_audio.ui", ui_log_path(), verbose=args.verbose)
    logging.getLogger(__name__).info(
        "Starting %s UI %s | python %s | pid %d",
        APP_NAME,
        __version__,
        sys.version.split()[0],
        os.getpid(),
    )
    try:
        application = UiApplication(args)
    except SystemExit as exc:
        return int(exc.code or 0)
    except Exception:
        log.exception("UI failed to start")
        return 1
    try:
        code = application.run()
    except Exception:
        log.exception("UI runtime failure")
        return 1
    attempt = getattr(application, "_relaunch_attempt", 0)
    if attempt:
        # cleanup() already released the lock; start the next candidate.
        import subprocess

        env = os.environ.copy()
        env["UNI_AUDIO_GFX_ATTEMPT"] = str(attempt)
        try:
            subprocess.Popen([sys.executable, "-m", "uni_audio.ui", *(argv if argv is not None else sys.argv[1:])], env=env)
        except Exception:
            log.exception("Could not relaunch the UI with the next renderer")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
