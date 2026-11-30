"""Backend process entry point and system tray integration.

The backend is intentionally usable without any window.  A QCoreApplication is
used in ``--no-tray``/headless mode; otherwise a QSystemTrayIcon keeps the app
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
from pathlib import Path
from typing import Any

from PySide6.QtCore import QCoreApplication, QLockFile, QObject, QProcess, QTimer, Qt
from PySide6.QtGui import QAction, QColor, QIcon, QPainter, QPainterPath, QPixmap, QPolygonF
from PySide6.QtCore import QPointF, QRectF, QSize
from PySide6.QtWidgets import (
    QApplication, QHBoxLayout, QLabel, QMenu, QSystemTrayIcon, QToolButton, QVBoxLayout, QWidget, QWidgetAction,
)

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


_MENU_STYLE = """
QMenu { background: #181D27; border: 1px solid #2E3647; border-radius: 12px; padding: 6px; }
QMenu::item { color: #F4F7FC; padding: 8px 18px; border-radius: 8px; margin: 1px 2px; }
QMenu::item:selected { background: #2A3345; }
QMenu::separator { height: 1px; background: #2A3242; margin: 5px 8px; }
"""


def _glyph_icon(kind: str, size: int = 22) -> QIcon:
    pix = QPixmap(size * 2, size * 2)
    pix.fill(Qt.GlobalColor.transparent)
    p = QPainter(pix)
    p.setRenderHint(QPainter.RenderHint.Antialiasing)
    p.setPen(Qt.PenStyle.NoPen)
    p.setBrush(QColor("#F4F7FC"))
    s = size * 2

    def poly(points):
        p.drawPolygon(QPolygonF([QPointF(x * s, y * s) for x, y in points]))

    if kind == "play":
        poly([(0.30, 0.20), (0.80, 0.50), (0.30, 0.80)])
    elif kind == "pause":
        p.drawRoundedRect(QRectF(0.26 * s, 0.2 * s, 0.17 * s, 0.6 * s), 2, 2)
        p.drawRoundedRect(QRectF(0.57 * s, 0.2 * s, 0.17 * s, 0.6 * s), 2, 2)
    elif kind == "next":
        poly([(0.22, 0.24), (0.60, 0.50), (0.22, 0.76)])
        p.drawRoundedRect(QRectF(0.66 * s, 0.24 * s, 0.11 * s, 0.52 * s), 2, 2)
    elif kind == "prev":
        poly([(0.78, 0.24), (0.40, 0.50), (0.78, 0.76)])
        p.drawRoundedRect(QRectF(0.23 * s, 0.24 * s, 0.11 * s, 0.52 * s), 2, 2)
    p.end()
    return QIcon(pix)


class TrayCard(QWidget):
    """Media card for the tray menu, in the style of the Windows flyout."""

    def __init__(self, on_prev, on_toggle, on_next) -> None:
        super().__init__()
        self.setFixedWidth(272)
        self.setStyleSheet("background: transparent;")
        self._cover_key = None
        root = QVBoxLayout(self)
        root.setContentsMargins(10, 8, 10, 6)
        root.setSpacing(8)

        head = QHBoxLayout()
        head.setSpacing(10)
        texts = QVBoxLayout()
        texts.setSpacing(2)
        self.app_label = QLabel(APP_NAME)
        self.app_label.setStyleSheet("color:#8A95A8; font-size:10px;")
        self.title = QLabel("")
        self.title.setStyleSheet("color:#F4F7FC; font-size:14px; font-weight:600;")
        self.title.setWordWrap(True)
        self.artist = QLabel("")
        self.artist.setStyleSheet("color:#A9B3C4; font-size:12px;")
        texts.addWidget(self.app_label)
        texts.addWidget(self.title)
        texts.addWidget(self.artist)
        texts.addStretch(1)
        head.addLayout(texts, 1)
        self.cover = QLabel()
        self.cover.setFixedSize(64, 64)
        head.addWidget(self.cover, 0, Qt.AlignmentFlag.AlignTop)
        root.addLayout(head)

        row = QHBoxLayout()
        row.setSpacing(10)
        row.addStretch(1)
        self.btn_prev = self._button("prev", on_prev)
        self.btn_play = self._button("play", on_toggle)
        self.btn_next = self._button("next", on_next)
        for b in (self.btn_prev, self.btn_play, self.btn_next):
            row.addWidget(b)
        row.addStretch(1)
        root.addLayout(row)
        self.set_cover("")

    def _button(self, kind: str, slot) -> QToolButton:
        b = QToolButton()
        b.setIcon(_glyph_icon(kind))
        b.setIconSize(QSize(22, 22))
        b.setFixedSize(40, 32)
        b.setCursor(Qt.CursorShape.PointingHandCursor)
        b.setStyleSheet(
            "QToolButton { background:#242B3A; border:none; border-radius:10px; }"
            "QToolButton:hover { background:#323C50; }"
            "QToolButton:pressed { background:#3B4760; }"
        )
        b.clicked.connect(lambda _=False: slot())
        return b

    def set_playing(self, playing: bool) -> None:
        self.btn_play.setIcon(_glyph_icon("pause" if playing else "play"))

    def set_info(self, title: str, artist: str) -> None:
        self.title.setText(title)
        self.artist.setText(artist)
        self.artist.setVisible(bool(artist))

    def set_cover(self, data_url: str) -> None:
        if data_url == self._cover_key:
            return
        self._cover_key = data_url
        pix = QPixmap()
        if data_url.startswith("data:") and "," in data_url:
            import base64

            try:
                pix.loadFromData(base64.b64decode(data_url.split(",", 1)[1]))
            except Exception:
                pix = QPixmap()
        side = 64
        dpr = 1.0
        try:
            screens = QApplication.screens()
            dpr = max([s.devicePixelRatio() for s in screens] + [self.devicePixelRatioF(), 1.0])
        except Exception:
            pass
        px = int(round(side * dpr))
        out = QPixmap(px, px)
        out.setDevicePixelRatio(dpr)
        out.fill(Qt.GlobalColor.transparent)
        painter = QPainter(out)
        painter.setRenderHint(QPainter.RenderHint.Antialiasing)
        painter.setRenderHint(QPainter.RenderHint.SmoothPixmapTransform)
        path = QPainterPath()
        path.addRoundedRect(QRectF(0, 0, side, side), 8, 8)
        painter.setClipPath(path)
        if pix.isNull():
            # The player mark is already a rounded tile: fill the whole cover
            # box with it, scaled from the large source (no 64px bitmap upscale).
            mark = QPixmap()
            try:
                from ..icons import app_icon_path

                mark = QPixmap(str(app_icon_path()))
            except Exception:
                mark = QPixmap()
            if mark.isNull():
                painter.fillRect(QRectF(0, 0, side, side), QColor("#141C29"))
            else:
                mark = mark.scaled(px, px, Qt.AspectRatioMode.KeepAspectRatio,
                                   Qt.TransformationMode.SmoothTransformation)
                mark.setDevicePixelRatio(dpr)
                painter.drawPixmap(QRectF(0, 0, side, side), mark, QRectF(0, 0, px, px))
        else:
            pix = pix.scaled(px, px, Qt.AspectRatioMode.KeepAspectRatioByExpanding,
                             Qt.TransformationMode.SmoothTransformation)
            painter.drawPixmap(QRectF(0, 0, side, side), pix,
                               QRectF((pix.width() - px) / 2, (pix.height() - px) / 2, px, px))
        painter.end()
        self.cover.setPixmap(out)


class TrayController(QObject):
    def __init__(self, controller: BackendController, ipc: IpcServerThread, on_quit) -> None:
        super().__init__()
        self.controller = controller
        self.ipc = ipc
        self._on_quit = on_quit
        self._last_text = ""
        self._lang = get_language()
        self._shown = True

        self.tray = QSystemTrayIcon(system_tray_icon() or QIcon())
        self.tray.setToolTip(APP_NAME)
        menu = QMenu()
        self.menu = menu
        menu.setStyleSheet(_MENU_STYLE)
        if sys.platform == "win32":
            menu.setWindowFlags(menu.windowFlags() | Qt.WindowType.FramelessWindowHint | Qt.WindowType.NoDropShadowWindowHint)
            menu.setAttribute(Qt.WidgetAttribute.WA_TranslucentBackground, True)

        self.card = TrayCard(
            self.controller.previous,
            self._toggle,
            lambda: self.controller.next(auto=False),
        )
        card_action = QWidgetAction(menu)
        card_action.setDefaultWidget(self.card)
        menu.addAction(card_action)
        menu.addSeparator()

        open_action = self.open_action = QAction(tr("Открыть плеер"), menu)
        open_action.triggered.connect(_launch_ui)
        menu.addAction(open_action)
        menu.addSeparator()

        quit_action = self.quit_action = QAction(tr("Выход"), menu)
        quit_action.triggered.connect(self._on_quit)
        menu.addAction(quit_action)

        self.tray.setContextMenu(menu)
        self.tray.activated.connect(self._activated)
        self.tray.show()
        self.refresh()

    def _activated(self, reason: QSystemTrayIcon.ActivationReason) -> None:
        if reason in (QSystemTrayIcon.ActivationReason.Trigger, QSystemTrayIcon.ActivationReason.DoubleClick):
            _launch_ui()

    def _toggle(self) -> None:
        try:
            self.controller.toggle()
        except Exception:
            log.exception("Tray toggle failed")

    def _retranslate(self) -> None:
        self.open_action.setText(tr("Открыть плеер"))
        self.quit_action.setText(tr("Выход"))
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
        text = f"{title}\n{labels.get(status, status)}"
        if text != self._last_text:
            self._last_text = text
            self.card.set_info(title or tr("Ничего не играет"), self.controller.tray_card()["artist"])
            self.tray.setToolTip(f"{APP_NAME}\n{title}\n{labels.get(status, status)}")
        self.card.set_playing(playing)
        self.card.set_cover(self.controller.tray_card()["cover"])
        # Opening the UI is always safe; playback controls are still useful
        # in the tray even when no track is loaded.
        self.tray.setVisible(self._shown)

    def set_shown(self, shown: bool) -> None:
        self._shown = bool(shown)
        self.tray.setVisible(self._shown)

    def hide(self) -> None:
        self.tray.hide()


class BackendApplication:
    def __init__(
        self,
        *,
        enable_tray: bool = True,
        verbose: bool = False,
        enable_media_keys: bool = True,
    ) -> None:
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

            log.error("Backend lock not acquired: %s", describe_lock_failure(self._lock, backend_lock_path()))
            return 2

        self._controller = BackendController()
        try:
            self._controller.start()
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
            log.info("Tray icon visible=%s", self._tray.tray.isVisible())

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


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="uni_audio.backend", description="UNI Audio backend")
    parser.add_argument("--no-tray", action="store_true", help="run without a system tray icon")
    parser.add_argument(
        "--no-media-keys",
        action="store_true",
        help="do not register headset media buttons (for diagnostics)",
    )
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
    )
    return application.run()


if __name__ == "__main__":
    raise SystemExit(main())
