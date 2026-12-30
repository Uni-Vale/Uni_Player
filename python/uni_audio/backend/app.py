"""Backend process entry point and system tray integration.

The backend is intentionally usable without any window.  A QCoreApplication is
used in ``--no-tray``/headless mode; otherwise a Uni_GUI tray icon keeps the app
alive while the UI process comes and goes.
"""

from __future__ import annotations

from ..i18n import get_language, tr
from ..winshell import ensure_shortcut_async, set_process_app_id

import argparse
import logging
import os
import signal
import sys
import time
from pathlib import Path
from typing import Any

from PySide6.QtCore import QCoreApplication, QLockFile, QObject, QProcess, QTimer
from PySide6.QtWidgets import QApplication, QSystemTrayIcon

from .. import __version__
from ..constants import APP_NAME
from ..controller import BackendController
from ..styles import effective_app
from ..icons import system_tray_icon
from ..ipc_server import IpcServerThread
from ..log_setup import setup_logging
from ..media_keys import MediaKeyService
from ..paths import backend_lock_path, backend_log_path

log = logging.getLogger(__name__)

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
        try:
            logging.getLogger("qt").log(levels.get(mode, logging.INFO), "%s", message)
        except Exception:
            pass

    qInstallMessageHandler(handler)


def _launch_ui() -> None:
    """Start the UI process without waiting for it."""
    args = ["-m", "uni_audio.ui"]
    executable = sys.executable
    if os.name == "nt":
        pythonw = Path(sys.executable).with_name("pythonw.exe")
        if pythonw.exists():
            executable = str(pythonw)
    env = os.environ.copy()
    env.setdefault("PYTHONPATH", str(_PROJECT_ROOT))
    try:
        started, _pid = QProcess.startDetached(executable, args, str(_PROJECT_ROOT))
        if not started:
            log.warning("Could not start UI process (startDetached returned false)")
    except Exception:
        log.exception("Could not start UI process")


def _log_startup_banner(app) -> None:
    """Record who/what the backend runs as (pythonw hides console errors)."""
    import getpass

    elevated = "?"
    if os.name == "nt":
        try:
            import ctypes

            elevated = bool(ctypes.windll.shell32.IsUserAnAdmin())
        except Exception:
            pass
    from ..security import integrity_level

    log.info("Process integrity level: %s", integrity_level())
    log.info(
        "Backend starting: pid=%d user=%s elevated=%s python=%s platform=%s tray_available=%s",
        os.getpid(),
        getpass.getuser(),
        elevated,
        sys.executable,
        app.platformName() if hasattr(app, "platformName") else "?",
        QSystemTrayIcon.isSystemTrayAvailable() if isinstance(app, QApplication) else "n/a",
    )


class TrayController(QObject):
    """Tray icon and menu of the backend, built with Uni_GUI (``uniwindow.Tray``)."""

    def __init__(self, controller: BackendController, ipc: IpcServerThread, on_quit) -> None:
        super().__init__()
        from uniwindow.tray import Tray      # widgets are not needed in --no-tray mode

        self.controller = controller
        self.ipc = ipc
        self._last_text = ""
        self._lang = get_language()
        self._shown = True
        self._playing: bool | None = None

        # A click opens the player; the UI itself raises an already open window.
        self.tray = Tray(APP_NAME, icon=system_tray_icon(), app_id="uni-audio", on_click=_launch_ui)
        set_process_app_id()                 # Tray() sets its own AppUserModelID
        self.card = self.tray.menu.card(
            caption=APP_NAME,
            cover=self._cover(""),
            buttons=[("prev", controller.previous), ("play", self._toggle),
                     ("next", lambda: controller.next(auto=False))],
        )
        self.tray.menu.separator()
        self.open_action = self.tray.menu.action(tr("Открыть плеер"), _launch_ui)
        self.tray.menu.separator()
        self.quit_action = self.tray.menu.action(tr("Выход"), on_quit)
        self.refresh()

    @staticmethod
    def _cover(data_url: str) -> str:
        """Track cover (data URL), or the player mark when there is none."""
        if data_url.startswith("data:"):
            return data_url
        try:
            from ..icons import app_icon_path

            return str(app_icon_path())
        except Exception:
            return ""

    def _toggle(self) -> None:
        try:
            self.controller.toggle()
        except Exception:
            log.exception("Tray toggle failed")

    def _retranslate(self) -> None:
        self.open_action.text = tr("Открыть плеер")
        self.quit_action.text = tr("Выход")
        self._last_text = ""

    def refresh(self) -> None:
        if self._lang != get_language():
            self._lang = get_language()
            self._retranslate()
        title, status, playing = self.controller.tray_summary()
        labels = {
            "playing": tr("Играет"),
            "paused": tr("На паузе"),
            "loading": tr("Открывается"),
            "idle": tr("Остановлено"),
            "ended": tr("Завершено"),
            "error": tr("Ошибка"),
        }
        info = self.controller.tray_card()
        text = f"{title}\n{labels.get(status, status)}"
        if text != self._last_text:
            self._last_text = text
            self.card.update(title=title or tr("Ничего не играет"), subtitle=info["artist"])
            self.tray.tooltip = f"{APP_NAME}\n{title}\n{labels.get(status, status)}"
        if playing != self._playing:
            self._playing = playing
            self.card.set_icon(1, "pause" if playing else "play")
        self.card.update(cover=self._cover(info["cover"]))    # repaints only on change

    def set_shown(self, shown: bool) -> None:
        if bool(shown) != self._shown:
            self._shown = bool(shown)
            self.tray.visible = self._shown

    def hide(self) -> None:
        self.tray.close()

    @property
    def visible(self) -> bool:
        return self.tray.shown


class BackendApplication:
    def __init__(
        self,
        *,
        enable_tray: bool = True,
        verbose: bool = False,
        enable_media_keys: bool = True,
        play: bool = False,
        paths: list[str] | None = None,
    ) -> None:
        self.play = play
        self.paths = list(paths or [])
        self.enable_tray = enable_tray
        self.verbose = verbose
        self._media_keys_enabled = enable_media_keys
        self._lock: QLockFile | None = None
        self._controller: BackendController | None = None
        self._ipc: IpcServerThread | None = None
        self._tray: TrayController | None = None
        self._media_keys: MediaKeyService | None = None
        self._app: QCoreApplication | None = None
        self._applied_version = -1
        set_process_app_id()

    def run(self) -> int:
        app_cls = QApplication if self.enable_tray else QCoreApplication
        app = app_cls.instance()
        if app is None:
            app = app_cls(sys.argv[:1])
        self._app = app
        app.setApplicationName(APP_NAME)
        if hasattr(app, "setApplicationDisplayName"):
            app.setApplicationDisplayName(APP_NAME)
        app.setApplicationVersion(__version__)
        if isinstance(app, QApplication):
            app.setQuitOnLastWindowClosed(False)

        _log_startup_banner(app)
        self._lock = QLockFile(str(backend_lock_path()))
        self._lock.setStaleLockTime(30_000)
        if not self._lock.tryLock(0):
            from ..log_setup import describe_lock_failure

            # Already running: a second start with --play / files hands them over.
            if self.play:
                return _forward_play(self.paths)
            log.error("Backend lock not acquired: %s", describe_lock_failure(self._lock, backend_lock_path()))
            return 2

        self._controller = BackendController()
        try:
            self._controller.start(autoplay=self.play and not self.paths)
        except Exception:
            log.exception("Could not start audio engine")
            self._cleanup()
            return 1

        self._ipc = IpcServerThread(self._controller)
        self._ipc.start()
        if not self._ipc.wait_ready(3.0):
            log.error("IPC server did not become ready")
        if self._ipc.startup_error:
            log.error("Backend cannot start: %s", self._ipc.startup_error)
            self._cleanup()
            return 1

        if self.paths:
            self._controller.enqueue_command("open_paths", {"paths": self.paths})

        # Media buttons belong to the backend: headset Play/Pause/Next/Stop
        # must keep working when the UI is closed.
        # (Started from _apply_app_settings so the saved on/off choice is honoured.)

        if self.enable_tray and QSystemTrayIcon.isSystemTrayAvailable():
            try:
                self._tray = TrayController(self._controller, self._ipc, self._quit)
            except Exception:
                log.exception("System tray initialization failed; continuing headless")
        elif self.enable_tray:
            log.warning("System tray is not available; backend will run without one")
        self._apply_app_settings()
        ensure_shortcut_async()
        if self._tray is not None:
            log.info("Tray icon visible=%s", self._tray.visible)

        self._timer = QTimer()
        self._timer.setInterval(50)
        self._timer.timeout.connect(self._tick)
        self._timer.start()

        signal.signal(signal.SIGINT, lambda *_: self._quit())
        try:
            signal.signal(signal.SIGTERM, lambda *_: self._quit())
        except (AttributeError, ValueError):
            pass

        # A periodic no-op keeps Python signal handlers responsive when Qt is
        # blocked in its event loop.
        self._signal_timer = QTimer()
        self._signal_timer.setInterval(300)
        self._signal_timer.timeout.connect(lambda: None)
        self._signal_timer.start()

        log.info("Backend ready (pid=%d, tray=%s)", os.getpid(), bool(self._tray))
        try:
            code = app.exec()
        finally:
            self._cleanup()
        return int(code)

    def _tick(self) -> None:
        if self._controller is None or self._ipc is None:
            return
        if self._ipc.startup_error:
            log.error("IPC startup error: %s", self._ipc.startup_error)
            self._quit()
            return
        try:
            self._controller.pump()
            self._apply_app_settings()
            if self._media_keys is not None:
                handled = False
                for action in self._media_keys.poll():
                    self._handle_media_action(action)
                    handled = True
                self._media_keys.notify_state(force=handled)
            for result in self._controller.process_commands():
                self._ipc.send_ack(result.cmd, result.request_id, result.ok, result.message)
            if self._tray is not None:
                self._tray.refresh()
            if self._controller.shutdown_requested:
                log.info("Shutdown requested by UI")
                self._quit()
        except Exception:
            log.exception("Backend timer tick failed")

    def _apply_app_settings(self) -> None:
        """Apply the live-switchable application settings (tray icon, media keys)."""
        if self._controller is None:
            return
        version, app = self._controller.app_settings
        if version == self._applied_version:
            return
        self._applied_version = version
        if self._tray is not None:
            self._tray.set_shown(bool(app.get("tray", True)))
        want_keys = bool(app.get("media_keys", True)) and self._media_keys_enabled
        if want_keys and self._media_keys is None:
            try:
                self._media_keys = MediaKeyService(self._controller, enabled=True)
                self._media_keys.start()
            except Exception:
                log.exception("Media-key initialization failed; continuing without it")
                self._media_keys = None
        elif not want_keys and self._media_keys is not None:
            self._media_keys.close()
            self._media_keys = None
        if self._media_keys is not None:
            style_app = effective_app(app)
            self._media_keys.set_cover_style(
                bool(style_app.get("smtc_round", True)), bool(style_app.get("smtc_pulse", False))
            )

    def _handle_media_action(self, action: str) -> None:
        if self._controller is None:
            return
        try:
            if action == "toggle":
                self._controller.toggle()
            elif action == "play":
                self._controller.play()
            elif action == "pause":
                self._controller.pause()
            elif action == "stop":
                self._controller.stop()
            elif action == "next":
                self._controller.next(auto=False)
            elif action == "previous":
                self._controller.previous()
            else:
                log.debug("Ignoring unknown media action %r", action)
        except Exception:
            log.exception("Media action %r failed", action)

    def _quit(self) -> None:
        """Stop the backend.  The UI is told first so it closes too instead of
        mistaking an intentional exit for a crash and relaunching the server."""
        app = getattr(self, "_app", None)
        if app is None or getattr(self, "_quitting", False):
            return
        self._quitting = True
        ipc = self._ipc
        if ipc is not None and ipc.ui_connected:
            try:
                ipc.send_notification("backend_exit", "")
            except Exception:
                log.debug("Could not announce backend exit", exc_info=True)
            QTimer.singleShot(350, app.quit)  # let the message reach the UI
        else:
            app.quit()

    def _cleanup(self) -> None:
        try:
            if getattr(self, "_timer", None) is not None:
                self._timer.stop()
            if getattr(self, "_signal_timer", None) is not None:
                self._signal_timer.stop()
        except Exception:
            pass
        if self._tray is not None:
            self._tray.hide()
            self._tray = None
        if self._media_keys is not None:
            self._media_keys.close()
            self._media_keys = None
        if self._ipc is not None:
            self._ipc.stop()
            self._ipc.join(timeout=3.0)
            self._ipc = None
        if self._controller is not None:
            self._controller.close()
            self._controller = None
        if self._lock is not None:
            self._lock.unlock()
            self._lock = None
        log.info("Backend stopped")


def _forward_play(paths: list[str], timeout: float = 15.0) -> int:
    """Ask the already running backend to play ``paths`` (or to resume)."""
    from ..api import ApiError, UniAudioClient

    deadline = time.monotonic() + timeout
    while True:  # the other backend may still be starting up
        try:
            with UniAudioClient() as player:
                if paths:
                    player.open_paths(paths)
                else:
                    player.play()
            return 0
        except ApiError as exc:
            if time.monotonic() > deadline:
                log.error("Could not pass playback to the running backend: %s", exc)
                return 1
            time.sleep(0.3)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="uni_audio.backend", description="UNI Audio backend")
    parser.add_argument("--no-tray", action="store_true", help="run without a system tray icon")
    parser.add_argument(
        "--no-media-keys",
        action="store_true",
        help="do not register headset media buttons (for diagnostics)",
    )
    parser.add_argument(
        "paths",
        nargs="*",
        help="audio files or folders to play (handed to the backend if one is already running)",
    )
    parser.add_argument("--play", action="store_true", help="start playing: the given paths or the last session")
    parser.add_argument("--verbose", action="store_true", help="enable debug logging")
    parser.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    setup_logging("uni_audio.backend", backend_log_path(), verbose=args.verbose)
    _install_qt_logging()

    def _excepthook(exc_type, exc, tb):  # pythonw has no console: keep tracebacks in the log
        logging.getLogger(__name__).critical("Uncaught exception", exc_info=(exc_type, exc, tb))

    sys.excepthook = _excepthook
    logging.getLogger(__name__).info(
        "Starting %s %s | python %s | pid %d", APP_NAME, __version__, sys.version.split()[0], os.getpid()
    )
    application = BackendApplication(
        enable_tray=not args.no_tray,
        verbose=args.verbose,
        enable_media_keys=not args.no_media_keys,
        play=args.play or bool(args.paths),
        paths=[str(Path(p).expanduser().resolve()) for p in args.paths if p.strip()],
    )
    return application.run()


if __name__ == "__main__":
    raise SystemExit(main())
