"""Qt-facing bridge between QML and the backend IPC client.

The QML layer contains no audio logic: it binds to a small immutable ``player``
map, a queue model and a handful of invokable commands.  Incoming IPC messages
are processed on the GUI thread at 25 Hz, which coalesces progress updates and
keeps redraw work bounded independently of the audio callback rate.
"""

from __future__ import annotations

import logging
import os
import time
from typing import Any

from PySide6.QtCore import (
    QAbstractListModel,
    QModelIndex,
    QObject,
    Property,
    QTimer,
    QUrl,
    QStandardPaths,
    Qt,
    Signal,
    Slot,
)
from PySide6.QtGui import QDesktopServices, QGuiApplication
from PySide6.QtQuick import QQuickWindow

from ..constants import DEFAULT_FADE_MS, DEFAULT_SPEED, DEFAULT_VOLUME, MAX_FADE_MS
from ..i18n import get_language, normalize as _norm_lang, set_language, tr, translations
from ..protocol import initial_settings
from ..about import about_info, allowed_links
from ..styles import STYLE_PARAMS, STYLES, clamp_param, effective_app, styles_payload
from ..settings import SettingsStore
from .backend_control import backend_running, launch_backend
from .ipc_client import UiIpcClient

log = logging.getLogger(__name__)


class QueueModel(QAbstractListModel):
    countChanged = Signal()

    TitleRole = Qt.ItemDataRole.UserRole + 1
    ArtistRole = Qt.ItemDataRole.UserRole + 2
    DurationRole = Qt.ItemDataRole.UserRole + 3
    ActiveRole = Qt.ItemDataRole.UserRole + 4
    IndexRole = Qt.ItemDataRole.UserRole + 5
    GroupRole = Qt.ItemDataRole.UserRole + 6
    MissingRole = Qt.ItemDataRole.UserRole + 7

    def __init__(self) -> None:
        super().__init__()
        self._items: list[dict[str, Any]] = []

    @Property(int, notify=countChanged)
    def count(self) -> int:
        return len(self._items)

    def rowCount(self, parent: QModelIndex = QModelIndex()) -> int:  # type: ignore[override]
        if parent.isValid():
            return 0
        return len(self._items)

    def data(self, index: QModelIndex, role: int = Qt.ItemDataRole.DisplayRole) -> Any:  # type: ignore[override]
        if not index.isValid() or not (0 <= index.row() < len(self._items)):
            return None
        item = self._items[index.row()]
        if role == self.TitleRole:
            return item.get("title", "")
        if role == self.ArtistRole:
            return item.get("artist", "")
        if role == self.DurationRole:
            return item.get("duration", 0.0)
        if role == self.ActiveRole:
            return bool(item.get("active"))
        if role == self.IndexRole:
            return int(item.get("index", index.row()))
        if role == self.GroupRole:
            return str(item.get("group", "") or "")
        if role == self.MissingRole:
            return bool(item.get("missing"))
        return None

    def roleNames(self) -> dict[int, bytes]:  # type: ignore[override]
        return {
            self.TitleRole: b"title",
            self.ArtistRole: b"artist",
            self.DurationRole: b"duration",
            self.ActiveRole: b"active",
            self.IndexRole: b"trackIndex",
            self.GroupRole: b"group",
            self.MissingRole: b"missing",
        }

    def replace(self, items: list[dict[str, Any]]) -> None:
        if items == self._items:
            return
        self.beginResetModel()
        self._items = items
        self.endResetModel()
        self.countChanged.emit()


class UiBridge(QObject):
    connectedChanged = Signal()
    playerChanged = Signal()
    coverChanged = Signal()
    errorChanged = Signal()
    graphicsChanged = Signal()
    connectionEpochChanged = Signal()
    backendStartingChanged = Signal()
    levelChanged = Signal()
    exportChanged = Signal()
    noticeChanged = Signal()
    languageChanged = Signal()
    quitRequested = Signal()

    def __init__(
        self,
        ipc: UiIpcClient,
        parent: QObject | None = None,
        *,
        autostart_backend: bool = True,
    ) -> None:
        super().__init__(parent)
        self.ipc = ipc
        self.queue_model = QueueModel()
        self._window: QQuickWindow | None = None
        self._connected = False
        self._connection_epoch = 0
        self._cover = ""
        self._error = ""
        self._last_backend_error = ""
        self._graphics_info = ""
        self._blur_info = ""
        self._state_version = -1
        self._autostart_enabled = bool(autostart_backend) and os.environ.get(
            "UNI_AUDIO_NO_AUTOSTART", "0"
        ).strip() not in ("1", "true", "yes")
        self._backend_starting = False
        self._level = 0.0
        self._export_info: dict[str, Any] = {"state": "idle", "progress": 0.0}
        self._notice = ""
        self._export_dir = ""
        self._notice_seen: int | None = None
        self._pulse_enabled = os.environ.get("UNI_AUDIO_NO_PULSE", "0").strip().lower() not in ("1", "true", "yes")
        self._pending_open: list[str] = []
        self._backend_launch_count = 0
        self._last_backend_launch = 0.0
        self._session_id = 0
        defaults = initial_settings()
        # Language and last folders are known before the backend connects.
        try:
            saved = SettingsStore().load()
        except Exception:
            saved = defaults
        self._language = set_language(saved.get("language"))
        self._last_dirs: dict[str, str] = dict(saved.get("last_dirs") or {})
        self._export_dir = self._last_dirs.get("export", "")
        self._player: dict[str, Any] = {
            "status": "idle",
            "position": 0.0,
            "duration": 0.0,
            "buffering": False,
            "speed": DEFAULT_SPEED,
            "volume": DEFAULT_VOLUME,
            "fade_ms": DEFAULT_FADE_MS,
            "language": self._language,
            "app": self._app_state(saved.get("app") or defaults["app"]),
            "stream": dict(saved.get("stream") or defaults["stream"], running=False, listeners=0, error=""),
            "repeat": "off",
            "shuffle": False,
            "reverb": defaults["reverb"],
            "echo": defaults["echo"],
            "track": None,
            "queue_index": -1,
            "device": None,
            "outputs": [],
            "output_lost": None,
            "scanning": False,
            "error": None,
            "engine_status": "idle",
        }
        self._open_timer = QTimer(self)
        self._open_timer.setSingleShot(True)
        self._open_timer.setInterval(350)
        self._open_timer.timeout.connect(self._flush_pending_open)
        self._timer = QTimer(self)
        self._timer.setInterval(25)
        self._timer.timeout.connect(self._poll)
        self._timer.start()

        self._autostart_timer = QTimer(self)
        self._autostart_timer.setInterval(1000)
        self._autostart_timer.timeout.connect(self._maybe_autostart_backend)
        self._autostart_timer.start()
        # Give the first IPC dial a moment to find an already-running backend
        # before deciding to spawn one.
        QTimer.singleShot(450, self._maybe_autostart_backend)

    # ------------------------------------------------------------------
    # Properties exposed to QML
    # ------------------------------------------------------------------
    @Property(bool, notify=connectedChanged)
    def connected(self) -> bool:
        return self._connected

    @Property("QVariantMap", notify=playerChanged)
    def player(self) -> dict[str, Any]:
        return self._player

    @Property(str, notify=coverChanged)
    def coverSource(self) -> str:
        return self._cover

    @Property(str, notify=errorChanged)
    def errorText(self) -> str:
        return self._error

    @Property(str, notify=graphicsChanged)
    def graphicsInfo(self) -> str:
        return self._graphics_info

    @Property(str, notify=graphicsChanged)
    def blurInfo(self) -> str:
        return self._blur_info

    @Property(float, notify=levelChanged)
    def level(self) -> float:
        """Smoothed 0..1 loudness for artwork animation (own signal, so the
        high-rate updates never re-evaluate the whole ``player`` map)."""
        return self._level

    @Property("QVariantMap", notify=exportChanged)
    def exportInfo(self) -> dict[str, Any]:
        return self._export_info

    @Property(str, notify=noticeChanged)
    def noticeText(self) -> str:
        return self._notice

    @Property(bool, constant=True)
    def pulseEnabled(self) -> bool:
        return self._pulse_enabled

    @Property(int, notify=connectionEpochChanged)
    def connectionEpoch(self) -> int:
        return self._connection_epoch

    @Property(bool, notify=backendStartingChanged)
    def backendStarting(self) -> bool:
        return self._backend_starting

    def attach_window(self, window: QQuickWindow) -> None:
        self._window = window

    def set_graphics_info(self, graphics: str, blur: str) -> None:
        self._graphics_info = graphics
        self._blur_info = blur
        self.graphicsChanged.emit()

    # ------------------------------------------------------------------
    # Incoming messages
    # ------------------------------------------------------------------
    def _poll(self) -> None:
        processed = 0
        while processed < 200:
            try:
                message = self.ipc.incoming.get_nowait()
            except Exception:
                break
            processed += 1
            try:
                self._handle_message(message)
            except Exception:
                log.exception("Could not process UI IPC message")
        connected = self.ipc.connected
        if connected != self._connected:
            self._set_connected(connected)
        epoch = self.ipc.connection_epoch
        if epoch != self._connection_epoch:
            self._connection_epoch = epoch
            self.connectionEpochChanged.emit()

    def _set_connected(self, connected: bool) -> None:
        if connected == self._connected:
            return
        self._connected = connected
        self.connectedChanged.emit()
        if connected:
            self._backend_launch_count = 0
            self._last_backend_launch = 0.0
            self._set_backend_starting(False)
            self._last_backend_error = ""
            if self._error:
                self._error = ""
                self.errorChanged.emit()
            self._flush_pending_open()
        else:
            self._notice_seen = None
            if self._level:
                self._level = 0.0
                self.levelChanged.emit()

    def _set_backend_starting(self, starting: bool) -> None:
        if starting == self._backend_starting:
            return
        self._backend_starting = starting
        self.backendStartingChanged.emit()

    def _maybe_autostart_backend(self) -> None:
        """Launch the backend when it is not running.

        This is a status transition, not a notification: normal startup must
        never produce a toast.  Only a real failure to launch is surfaced as an
        error.
        """
        if not self._autostart_enabled or self._connected:
            return
        if backend_running():
            self._set_backend_starting(True)
            return
        now = time.monotonic()
        if self._backend_starting:
            # Allow the process to publish its endpoint; after a timeout treat
            # the launch as failed and retry with a bounded backoff.
            if now - self._last_backend_launch < 8.0:
                return
            self._set_backend_starting(False)
        if self._backend_launch_count >= 3:
            return
        if now - self._last_backend_launch < 5.0:
            return
        self._last_backend_launch = now
        self._backend_launch_count += 1
        started, error = launch_backend()
        if started:
            self._set_backend_starting(True)
            log.info("Backend not running; started it automatically")
        else:
            self._set_backend_starting(False)
            self._set_error(error or tr("Не удалось запустить backend"))

    def _handle_message(self, message: dict[str, Any]) -> None:
        kind = message.get("kind")
        data = message.get("data")
        if kind == "connection":
            connected = bool(isinstance(data, dict) and data.get("connected"))
            self._set_connected(connected)
            return
        if kind == "state" and isinstance(data, dict):
            self._apply_state(data)
            return
        if kind == "progress" and isinstance(data, dict):
            self._apply_progress(data)
            return
        if kind == "level" and isinstance(data, dict):
            try:
                value = max(0.0, min(1.0, float(data.get("level", 0.0))))
            except (TypeError, ValueError):
                value = 0.0
            if abs(value - self._level) > 1e-3:
                self._level = value
                self.levelChanged.emit()
            return
        if kind == "ack":
            if isinstance(data, dict) and not data.get("ok", True):
                self._set_error(str(data.get("message") or tr("Команда отклонена backend-ом")))
            return
        if kind == "error" and isinstance(data, dict):
            self._set_error(str(data.get("message") or tr("Ошибка IPC")))
            return
        if kind == "event" and isinstance(data, dict) and data.get("event") == "backend_exit":
            # Deliberate exit (tray menu / quit button): follow it, do not relaunch.
            self._autostart_enabled = False
            self._autostart_timer.stop()
            self.quitRequested.emit()
            return
        if kind == "event" and isinstance(data, dict):
            # The backend only sends notifications for failures.  Never turn a
            # normal "track changed"/"backend started" event into an error
            # toast, even if an older backend emits one without a severity.
            severity = str(data.get("severity") or data.get("level") or "info").lower()
            message_text = data.get("message")
            if message_text and severity in ("error", "critical", "fatal"):
                self._set_error(str(message_text))
            elif message_text:
                log.info("Backend event %s: %s", data.get("event", "event"), message_text)

    def _apply_state(self, state: dict[str, Any]) -> None:
        try:
            self._state_version = int(state.get("state_version", 0))
        except (TypeError, ValueError):
            self._state_version = 0
        track = state.get("track") if isinstance(state.get("track"), dict) else None
        self._set_export(state.get("export"))
        self._apply_notice(state.get("notice"))
        reverb = dict(initial_settings()["reverb"])
        if isinstance(state.get("reverb"), dict):
            reverb.update(state["reverb"])
        echo = dict(initial_settings()["echo"])
        if isinstance(state.get("echo"), dict):
            echo.update(state["echo"])
        device = state.get("device") if isinstance(state.get("device"), dict) else None

        player = {
            "status": state.get("status", "idle"),
            "position": float(state.get("position", 0.0) or 0.0),
            "duration": float(state.get("duration", 0.0) or 0.0),
            "buffering": bool(state.get("buffering")),
            "speed": float(state.get("speed", DEFAULT_SPEED) or DEFAULT_SPEED),
            "volume": float(state.get("volume", DEFAULT_VOLUME) or 0.0),
            "fade_ms": int(state.get("fade_ms", DEFAULT_FADE_MS) or 0),
            "language": _norm_lang(state.get("language", self._language)),
            "app": self._app_state(state.get("app")),
            "stream": self._stream_state(state.get("stream")),
            "repeat": state.get("repeat", "off"),
            "shuffle": bool(state.get("shuffle")),
            "reverb": reverb,
            "echo": echo,
            "track": track,
            "queue_index": int(state.get("queue_index", -1) or -1),
            "device": device,
            "outputs": [o for o in (state.get("outputs") or []) if isinstance(o, dict)],
            "output_lost": state.get("output_lost") if isinstance(state.get("output_lost"), str) else None,
            "scanning": bool(state.get("scanning")),
            "error": state.get("error"),
            "engine_status": state.get("status", "idle"),
        }
        self._player = player
        if player["language"] != self._language:
            self._language = set_language(player["language"])
            self.languageChanged.emit()
        dirs = state.get("last_dirs")
        if isinstance(dirs, dict):
            self._last_dirs.update({k: v for k, v in dirs.items() if isinstance(v, str)})
        self.playerChanged.emit()

        cover = state.get("cover") or ""
        if isinstance(cover, str) and cover != self._cover:
            self._cover = cover
            self.coverChanged.emit()

        queue = state.get("queue") if isinstance(state.get("queue"), list) else []
        self.queue_model.replace([item for item in queue if isinstance(item, dict)])

        backend_error = state.get("error") if isinstance(state.get("error"), str) else ""
        if backend_error:
            # A repeated snapshot of the same persistent error must not
            # re-open a toast the user already dismissed.
            if backend_error != self._last_backend_error:
                self._last_backend_error = backend_error
                self._set_error(backend_error)
        elif self._error:
            # A successful full state without an error means the previous one
            # was resolved (new track, recovered device, next attempt, etc.).
            self._last_backend_error = ""
            self._error = ""
            self.errorChanged.emit()

    def _set_export(self, info: Any) -> None:
        if not isinstance(info, dict):
            return
        clean = {
            "state": str(info.get("state", "idle")),
            "progress": float(info.get("progress", 0.0) or 0.0),
        }
        if clean != self._export_info:
            self._export_info = clean
            self.exportChanged.emit()

    def _apply_notice(self, notice: Any) -> None:
        if not isinstance(notice, dict):
            return
        try:
            notice_id = int(notice.get("id", 0))
        except (TypeError, ValueError):
            return
        if self._notice_seen is None:
            # First snapshot after (re)connecting: an old notice is not news.
            self._notice_seen = notice_id
            return
        if notice_id > self._notice_seen:
            self._notice_seen = notice_id
            text = str(notice.get("text") or "")
            if text:
                self._notice = text
                self.noticeChanged.emit()

    def _apply_progress(self, progress: dict[str, Any]) -> None:
        try:
            version = int(progress.get("state_version", self._state_version))
        except (TypeError, ValueError):
            version = self._state_version
        player = dict(self._player)
        player["status"] = progress.get("status", player.get("status"))
        player["position"] = float(progress.get("position", player.get("position", 0.0)) or 0.0)
        player["duration"] = float(progress.get("duration", player.get("duration", 0.0)) or 0.0)
        player["buffering"] = bool(progress.get("buffering", player.get("buffering")))
        if not player.get("device") and progress.get("device_name"):
            player["device"] = {"name": progress["device_name"]}
        self._set_export(progress.get("export"))
        self._player = player
        self.playerChanged.emit()
        if version > self._state_version:
            # A full state was missed (e.g. reconnect).  Ask for one, but do
            # not spam the backend: only once per new version.
            self._state_version = version
            self.ipc.send_command("request_state")

    @Slot(str)
    def reportError(self, message: str) -> None:
        """Publish an application error through the single UI error channel.

        QML components should call this instead of creating their own error
        toasts. Contextual field validation may still be shown inline.
        """
        message = str(message or "").strip()
        if not message:
            return
        self._error = message
        self._last_backend_error = message
        self.errorChanged.emit()
        log.warning("UI error: %s", message)

    def _set_error(self, message: str) -> None:
        # Keep the internal Python call sites on the same public reporting path.
        self.reportError(message)

    # ------------------------------------------------------------------
    # Commands exposed to QML
    # ------------------------------------------------------------------
    @Slot()
    def togglePlay(self) -> None:
        self.ipc.send_command("toggle")

    @Slot()
    def play(self) -> None:
        self.ipc.send_command("play")

    @Slot()
    def pause(self) -> None:
        self.ipc.send_command("pause")

    @Slot(float)
    def seekTo(self, seconds: float) -> None:
        duration = float(self._player.get("duration") or 0.0)
        value = max(0.0, float(seconds))
        if duration > 0:
            value = min(value, duration)
        self.ipc.send_command("seek", {"position": value})

    @Slot(float)
    def setVolume(self, value: float) -> None:
        self.ipc.send_command("set_volume", {"value": max(0.0, min(1.0, float(value)))})

    @Slot(float)
    def setSpeed(self, value: float) -> None:
        self.ipc.send_command("set_speed", {"value": max(0.25, min(4.0, float(value)))})

    @staticmethod
    def _stream_state(raw: Any) -> dict[str, Any]:
        base = dict(initial_settings()["stream"], running=False, listeners=0, error="")
        if isinstance(raw, dict):
            base.update({k: v for k, v in raw.items() if k in base})
        return base

    def _app_state(self, raw: Any) -> dict[str, Any]:
        base = dict(initial_settings()["app"])
        if isinstance(raw, dict):
            base.update({k: v for k, v in raw.items() if k in base})
        # The UI only ever sees the values of the active style (locked view
        # settings already applied); the user's own values stay in the backend.
        return effective_app(base)

    @Slot(str, bool)
    def setAppFlag(self, key: str, value: bool) -> None:
        self.ipc.send_command("set_app", {key: bool(value)})

    @Property("QVariantMap", constant=True)
    def aboutInfo(self) -> dict:
        icon_url = ""
        try:
            from ..icons import app_icon_path

            icon_url = QUrl.fromLocalFile(str(app_icon_path())).toString()
        except Exception:
            log.debug("About icon unavailable", exc_info=True)
        return about_info(icon_url)

    @Property(str, constant=True)
    def grainSource(self) -> str:
        try:
            from ..textures import grain_path

            path = grain_path()
            return QUrl.fromLocalFile(str(path)).toString() if path.exists() else ""
        except Exception:
            log.debug("Grain texture unavailable", exc_info=True)
            return ""

    @Slot(str)
    def openExternal(self, url: str) -> None:
        # Only the links configured in about.py can be opened from QML.
        if url in allowed_links():
            QDesktopServices.openUrl(QUrl(url))

    @Slot(str)
    def copyToClipboard(self, text: str) -> None:
        QGuiApplication.clipboard().setText(str(text))

    @Slot(str, float)
    def setStyleParam(self, key: str, value: float) -> None:
        if key in STYLE_PARAMS:
            self.ipc.send_command("set_app", {key: clamp_param(key, value)})

    @Slot(str)
    def setUiStyle(self, style_id: str) -> None:
        if style_id in STYLES:
            self.ipc.send_command("set_app", {"ui_style": style_id})

    @Property("QVariantList", constant=True)
    def uiStyles(self) -> list:
        return styles_payload()

    @Slot(str)
    def setOutputDevice(self, key: str) -> None:
        self.ipc.send_command("set_app", {"output_device": str(key)})

    @Slot()
    def refreshOutputs(self) -> None:
        self.ipc.send_command("refresh_outputs")

    @Slot(float)
    def setGlassOpacity(self, value: float) -> None:
        self.ipc.send_command("set_app", {"glass_opacity": float(value)})

    @Slot(int)
    def setStreamBitrate(self, kbps: int) -> None:
        self.ipc.send_command("set_stream", {"bitrate": int(kbps)})

    @Property(str, notify=languageChanged)
    def language(self) -> str:
        return self._language

    @Property("QVariantMap", constant=True)
    def translations(self) -> dict[str, str]:
        return translations()

    @Slot(str)
    def setLanguage(self, lang: str) -> None:
        lang = _norm_lang(lang)
        if lang == self._language:
            return
        # Apply locally right away so the UI switches without waiting for the
        # backend round trip; the backend persists it and answers with state.
        self._language = set_language(lang)
        self.languageChanged.emit()
        self.ipc.send_command("set_language", {"lang": lang})

    @Slot(bool)
    def setStreamEnabled(self, enabled: bool) -> None:
        self.ipc.send_command("set_stream", {"enabled": bool(enabled)})

    @Slot(float)
    def setStreamVolume(self, value: float) -> None:
        self.ipc.send_command("set_stream", {"volume": max(0.0, min(1.0, float(value)))})

    @Slot(bool)
    def setStreamLan(self, enabled: bool) -> None:
        self.ipc.send_command("set_stream", {"lan": bool(enabled)})

    @Slot(int)
    def setStreamPort(self, port: int) -> None:
        if 1024 <= int(port) <= 65535:
            self.ipc.send_command("set_stream", {"port": int(port)})
        else:
            self._set_error(tr("Порт должен быть от 1024 до 65535"))

    @Slot(str, result=str)
    def lastDir(self, kind: str) -> str:
        path = self._last_dirs.get(kind, "")
        return path if path and os.path.isdir(path) else ""

    def _remember_dir(self, kind: str, path: str) -> None:
        if path and self._last_dirs.get(kind) != path:
            self._last_dirs[kind] = path
            self.ipc.send_command("set_last_dir", {"kind": kind, "path": path})

    @Slot(float)
    def setFade(self, ms: float) -> None:
        self.ipc.send_command("set_fade", {"ms": max(0, min(MAX_FADE_MS, int(round(float(ms)))))})

    @Slot(bool, float, float, float)
    def setReverb(self, enabled: bool, room: float, damping: float, wet: float) -> None:
        reverb = dict(self._player.get("reverb") or initial_settings()["reverb"])
        reverb.update(
            {
                "enabled": bool(enabled),
                "room_size": max(0.0, min(1.0, float(room))),
                "damping": max(0.0, min(1.0, float(damping))),
                "wet_level": max(0.0, min(1.0, float(wet))),
                "dry_level": max(0.0, min(1.0, 0.9 - float(wet) * 0.4)),
                "width": float(reverb.get("width", 1.0)),
            }
        )
        self.ipc.send_command("set_reverb", reverb)

    @Slot(bool, float, float, float)
    def setEcho(self, enabled: bool, delay: float, feedback: float, mix: float) -> None:
        echo = dict(self._player.get("echo") or initial_settings()["echo"])
        echo.update(
            {
                "enabled": bool(enabled),
                "delay_seconds": max(0.01, min(2.0, float(delay))),
                "feedback": max(0.0, min(0.95, float(feedback))),
                "mix": max(0.0, min(1.0, float(mix))),
            }
        )
        self.ipc.send_command("set_echo", echo)

    @Slot()
    def stopPlayback(self) -> None:
        self.ipc.send_command("stop")

    @Slot()
    def nextTrack(self) -> None:
        self.ipc.send_command("next")

    @Slot()
    def previousTrack(self) -> None:
        self.ipc.send_command("previous")

    @Slot()
    def cycleRepeat(self) -> None:
        current = self._player.get("repeat", "off")
        order = {"off": "all", "all": "one", "one": "off"}
        self.ipc.send_command("set_repeat", {"mode": order.get(current, "off")})

    @Slot()
    def toggleShuffle(self) -> None:
        self.ipc.send_command("set_shuffle", {"enabled": not bool(self._player.get("shuffle"))})

    @Slot(int)
    def playQueueIndex(self, index: int) -> None:
        if 0 <= index < self.queue_model.rowCount():
            self.ipc.send_command("play_index", {"index": int(index)})

    @Slot()
    def clearQueue(self) -> None:
        self.ipc.send_command("clear_queue")

    @Slot("QVariantList")
    def openPaths(self, urls: Any) -> None:
        if not self._connected:
            self._set_error(tr("Backend недоступен. Запустите backend и повторите."))
            return
        paths: list[str] = []
        for raw in urls or []:
            try:
                if isinstance(raw, QUrl):
                    if raw.isLocalFile():
                        paths.append(raw.toLocalFile())
                    else:
                        paths.append(raw.toString())
                else:
                    text = str(raw)
                    if text.startswith("file://"):
                        url = QUrl(text)
                        paths.append(url.toLocalFile() if url.isLocalFile() else text)
                    else:
                        paths.append(text)
            except Exception:
                continue
        if paths:
            first = paths[0]
            self._remember_dir("queue", first if os.path.isdir(first) else os.path.dirname(first))
            self.ipc.send_command("open_paths", {"paths": paths})

    # --- cover art and export ----------------------------------------
    @staticmethod
    def _url_to_path(value: Any) -> str:
        if isinstance(value, QUrl):
            return value.toLocalFile() if value.isLocalFile() else value.toString()
        text = str(value or "")
        if text.startswith("file:"):
            return QUrl(text).toLocalFile()
        return text

    @Slot(result=str)
    def exportSuggestion(self) -> str:
        """``file:`` URL next to the source, named like ``Title (slowed + reverb)``."""
        track = self._player.get("track") or {}
        source = str(track.get("path") or "")
        title = str(track.get("title") or "track")
        parts = []
        speed = float(self._player.get("speed", 1.0) or 1.0)
        if speed < 0.995:
            parts.append("slowed")
        elif speed > 1.005:
            parts.append("sped up")
        if (self._player.get("reverb") or {}).get("enabled"):
            parts.append("reverb")
        if (self._player.get("echo") or {}).get("enabled"):
            parts.append("echo")
        name = title + (f" ({' + '.join(parts)})" if parts else "")
        name = "".join("_" if ch in '<>:"/\\|?*' or ord(ch) < 32 else ch for ch in name).strip(" .") or "track"
        # Last used export folder, else the user's Music folder (writable for
        # normal accounts; the source folder may be a protected location).
        folder = self._export_dir
        if not folder or not os.path.isdir(folder):
            folder = QStandardPaths.writableLocation(QStandardPaths.StandardLocation.MusicLocation)
        if not folder or not os.path.isdir(folder):
            folder = os.path.dirname(source) if source else os.path.expanduser("~")
        return QUrl.fromLocalFile(os.path.join(folder, name + ".mp3")).toString()

    @Slot("QVariant", str)
    def exportAudio(self, url: Any, extension: str) -> None:
        path = self._url_to_path(url)
        ext = "." + (extension or "mp3").lstrip(".").lower()
        if ext not in (".mp3", ".flac", ".wav"):
            ext = ".mp3"
        if os.path.splitext(path)[1].lower() not in (".mp3", ".flac", ".wav"):
            path += ext
        if path:
            self._export_dir = os.path.dirname(path)
            self._remember_dir("export", self._export_dir)
            self.ipc.send_command("export_audio", {"path": path})

    @Slot()
    def cancelExport(self) -> None:
        self.ipc.send_command("cancel_export")

    @Slot(result=str)
    def coverSuggestion(self) -> str:
        track = self._player.get("track") or {}
        source = str(track.get("path") or "")
        title = str(track.get("title") or "cover")
        name = "".join("_" if ch in '<>:"/\\|?*' or ord(ch) < 32 else ch for ch in title).strip(" .") or "cover"
        folder = self.lastDir("cover") or (os.path.dirname(source) if source else os.path.expanduser("~"))
        return QUrl.fromLocalFile(os.path.join(folder, name)).toString()

    @Slot("QVariant")
    def exportCover(self, url: Any) -> None:
        path = self._url_to_path(url)
        if path:
            self._remember_dir("cover", os.path.dirname(path))
            self.ipc.send_command("export_cover", {"path": path})

    @Slot("QVariant")
    def setCover(self, url: Any) -> None:
        self.setCoverCropped(url, [])

    @Slot("QVariant", "QVariant")
    def setCoverCropped(self, url: Any, crop: Any) -> None:
        path = self._url_to_path(url)
        if not path:
            return
        self._remember_dir("cover", os.path.dirname(path))
        payload: dict[str, Any] = {"path": path}
        try:
            values = [float(v) for v in (crop or [])]
        except (TypeError, ValueError):
            values = []
        if len(values) == 4:
            payload["crop"] = values
        self.ipc.send_command("set_cover", payload)

    @Slot(result="QVariant")
    def trackProps(self) -> Any:
        """Fields shown in the track properties dialog (read straight from the file)."""
        track = self._player.get("track") or {}
        path = str(track.get("path") or "")
        if not path:
            return {}
        from . import bridge_tags

        return bridge_tags.read(path)

    @Slot(str, str, str, str)
    def editTrack(self, filename: str, title: str, artist: str, album: str) -> None:
        self.ipc.send_command(
            "edit_track", {"filename": filename, "title": title, "artist": artist, "album": album}
        )

    @Slot()
    def removeCover(self) -> None:
        self.ipc.send_command("remove_cover")

    @Slot()
    def resetCover(self) -> None:
        self.ipc.send_command("reset_cover")

    @Slot()
    def clearNotice(self) -> None:
        if self._notice:
            self._notice = ""
            self.noticeChanged.emit()

    def queue_open_paths(self, paths: list[str]) -> None:
        """Open files coming from the shell ("Open with", context menu).

        They replace the queue and start playing in the *running* backend.
        Explorer starts one process per selected file, so requests arriving
        within a short window are merged into a single ``open_paths``; while the
        backend is still starting they are held until it connects.
        """
        clean = [str(p) for p in paths if str(p).strip()]
        if not clean:
            return
        for path in clean:
            if path not in self._pending_open:
                self._pending_open.append(path)
        self._open_timer.start()

    def _flush_pending_open(self) -> None:
        if not self._pending_open:
            return
        if not self._connected:
            log.info("Holding %d shell-opened path(s) until the backend connects", len(self._pending_open))
            return
        paths, self._pending_open = self._pending_open, []
        self.ipc.send_command("open_paths", {"paths": paths})

    def _flush_pending_open(self) -> None:
        if self._pending_open and self._connected:
            paths, self._pending_open = self._pending_open, []
            self.ipc.send_command("open_paths", {"paths": paths})

    @Slot()
    def requestState(self) -> None:
        self.ipc.send_command("request_state")

    @Slot()
    def clearError(self) -> None:
        if self._error:
            self._error = ""
            self.errorChanged.emit()

    @Slot()
    def launchBackend(self) -> None:
        if backend_running():
            self._set_backend_starting(True)
            self.requestState()
            return
        started, error = launch_backend()
        if started:
            self._last_backend_launch = time.monotonic()
            self._backend_launch_count = max(self._backend_launch_count, 1)
            self._set_backend_starting(True)
        else:
            self._set_error(error or tr("Не удалось запустить backend"))

    @Slot()
    def shutdownBackend(self) -> None:
        self.ipc.send_command("shutdown")

    @Slot()
    def closeWindow(self) -> None:
        if self._window is not None:
            self._window.close()

    @Slot()
    def minimizeWindow(self) -> None:
        if self._window is not None:
            self._window.showMinimized()

    @Slot()
    def startWindowMove(self) -> None:
        if self._window is not None:
            try:
                self._window.startSystemMove()
            except Exception:
                log.debug("startSystemMove is not supported", exc_info=True)

    @Slot(str)
    def startWindowResize(self, edges: str) -> None:
        if self._window is None:
            return
        edge_map = {
            "left": Qt.Edge.LeftEdge,
            "right": Qt.Edge.RightEdge,
            "top": Qt.Edge.TopEdge,
            "bottom": Qt.Edge.BottomEdge,
            "topLeft": Qt.Edge.TopEdge | Qt.Edge.LeftEdge,
            "topRight": Qt.Edge.TopEdge | Qt.Edge.RightEdge,
            "bottomLeft": Qt.Edge.BottomEdge | Qt.Edge.LeftEdge,
            "bottomRight": Qt.Edge.BottomEdge | Qt.Edge.RightEdge,
        }
        edge = edge_map.get(edges)
        if edge is None:
            return
        try:
            self._window.startSystemResize(edge)
        except Exception:
            log.debug("startSystemResize is not supported", exc_info=True)

    def shutdown(self) -> None:
        self._timer.stop()
        self._autostart_timer.stop()
        self.ipc.stop()
