"""UI process entry point.

The window itself (frameless shell, background styles, settings panel, file
dialogs, single instance, renderer selection) comes from Uni_GUI
(``uniwindow``); this module puts the player page into it and connects it to
the audio backend over IPC.

Closing the window only ends the UI process.  The backend keeps playing, which
is verified by the reconnect test.
"""

from __future__ import annotations

import argparse
import logging
import os
import sys
from pathlib import Path
from typing import Any

from .. import __version__
from ..constants import APP_NAME
from ..log_setup import setup_logging
from ..winshell import set_process_app_id
from ..paths import ui_config_dir, ui_log_path

log = logging.getLogger(__name__)
_QUIET_TEARDOWN = False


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
    """The player page inside a Uni_GUI window (``uniwindow.UniApp``)."""

    def __init__(self, args: argparse.Namespace, argv: list[str]) -> None:
        self.args = args
        self.argv = argv
        _install_qt_logging()

        from uniwindow import UniApp

        self.app = UniApp(
            APP_NAME, app_id="uni-audio", subtitle="lightweight player", icon="wave",
            size=(1180, 760), min_size=(980, 650), gfx=args.gfx, single_instance=True,
            config_dir=ui_config_dir(),
        )
        set_process_app_id()      # after UniApp: it sets its own AppUserModelID
        self.app.qt.setApplicationDisplayName(APP_NAME)
        self.app.qt.setApplicationVersion(__version__)
        try:
            from ..icons import system_tray_icon

            icon = system_tray_icon()
            if icon is not None:
                self.app.qt.setWindowIcon(icon)
        except Exception:
            pass

        self._open_paths = _resolve_paths(getattr(args, "paths", []) or [])
        self._bridge: Any = None
        self._ipc: Any = None

    def run(self) -> int:
        # A second start hands its files to the running window before it opens
        # any IPC connection or starts a backend.
        if not self.app.claim_instance(self._open_paths):
            return 0
        self._load()
        try:
            return self.app.run(
                args=self._open_paths,
                relaunch=[sys.executable, "-m", "uni_audio.ui", *self.argv],
            )
        finally:
            self._cleanup()

    def _load(self) -> None:
        from PySide6.QtCore import QTimer

        from ..security import LOW_INTEGRITY_HELP, integrity_level

        level = integrity_level()
        log.info("Process integrity level: %s", level)
        if level == "low":
            log.warning(LOW_INTEGRITY_HELP)

        from .bridge import UiBridge
        from .dialogs import Dialogs
        from .ipc_client import UiIpcClient
        from .shell import TitleBar, ViewSync, add_window_options

        app = self.app
        self._ipc = UiIpcClient()
        self._ipc.start()
        bridge = self._bridge = UiBridge(self._ipc, autostart_backend=not self.args.no_autostart)
        bridge.quitRequested.connect(app.quit)

        self._dialogs = Dialogs(app, bridge, open_playlist=self.args.open_playlist)
        self._title_bar = TitleBar(app, bridge, self._dialogs)
        self._view_sync = ViewSync(app, bridge)
        add_window_options(app)

        qml = Path(__file__).with_name("qml")
        context = {"bridge": bridge, "queueModel": bridge.queue_model, "dialogs": self._dialogs}
        app.set_content(qml / "Main.qml", bleed=True, **context)
        app.set_settings_content(qml / "SettingsContent.qml", width=430, replace=True)
        app.on_drop(bridge.openPaths)
        app.on_open(bridge.queue_open_paths)
        app.on_ready(self._show_graphics_info)
        app.qt.aboutToQuit.connect(_quiet_teardown)

        if self.args.smoke_test > 0:
            log.info("Smoke test: will exit after %.1f seconds", self.args.smoke_test)
            QTimer.singleShot(int(max(0.2, self.args.smoke_test) * 1000), app.quit)
        if self.args.screenshot:
            delay_ms = max(200, int(self.args.screenshot_delay * 1000))
            QTimer.singleShot(delay_ms, self._capture_screenshot)

    def _show_graphics_info(self, info: dict[str, Any]) -> None:
        text = " · ".join(str(v) for v in (info.get("api"), "fallback" if info.get("fallback") else "") if v)
        self._bridge.set_graphics_info(text, str(info.get("blur") or ""))

    def _capture_screenshot(self) -> None:
        path = Path(self.args.screenshot).expanduser().resolve()
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            if self.app.screenshot(path):
                log.info("UI screenshot saved to %s", path)
            else:
                log.warning("Could not save UI screenshot to %s", path)
        except Exception:
            log.exception("UI screenshot failed")

    def _cleanup(self) -> None:
        _quiet_teardown()
        if self._bridge is not None:
            try:
                self._bridge.shutdown()
            except Exception:
                log.debug("Bridge shutdown error", exc_info=True)
        if self._ipc is not None:
            self._ipc.stop()
            self._ipc.join(timeout=1.5)


def _quiet_teardown() -> None:
    global _QUIET_TEARDOWN
    _QUIET_TEARDOWN = True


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
        "--play",
        action="store_true",
        help="play the given paths (or resume the last session) in the background, without a window",
    )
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
    if args.play:  # no window: the backend does the playing
        from .backend_control import launch_backend

        started, error = launch_backend(args=["--play", "--", *_resolve_paths(args.paths)])
        if not started:
            logging.getLogger(__name__).error("%s", error)
        return 0 if started else 1
    try:
        return UiApplication(args, list(sys.argv[1:] if argv is None else argv)).run()
    except Exception:
        log.exception("UI failed")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
