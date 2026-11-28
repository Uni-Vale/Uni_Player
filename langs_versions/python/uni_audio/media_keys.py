"""Headset / keyboard media-key integration.

The backend owns playback, so it also owns the media buttons.  Keeping the
listener in the backend means headset Play/Pause/Next/Previous/Stop work even
when the UI window is closed.

Platform strategy
-----------------
Windows
    Two independent sources feed one command queue:

    * **System Media Transport Controls (SMTC)** - the path Windows uses for
      Bluetooth (AVRCP) headset buttons.  Most headsets, including the JBL Tune
      series, never produce a keyboard event: Windows hands the button to the
      SMTC session instead, so ``RegisterHotKey`` alone misses them.
    * ``RegisterHotKey`` for physical keyboard media keys.  A dedicated thread
      owns a hidden message queue and forwards ``WM_HOTKEY`` events.

    Presses seen by both sources within a short window are de-duplicated.

Linux
    MPRIS 2 over D-Bus is the standard way for desktop environments to route
    headset and keyboard media buttons to a player.  When a session bus is not
    available (or MPRIS registration is declined), an X11 ``XGrabKey`` listener
    is used as a best-effort fallback.  Wayland has no client-side global key
    grabbing API; MPRIS is the correct and portable path there.

The service never raises into the Qt event loop: failures are logged and the
player continues without media-key support.
"""

from __future__ import annotations

import ctypes
import logging
import os
import queue
import sys
import threading
import time
from dataclasses import dataclass
from typing import Any, Callable

log = logging.getLogger(__name__)

_ACTION_PLAY = "play"
_ACTION_PAUSE = "pause"
_ACTION_TOGGLE = "toggle"
_ACTION_STOP = "stop"
_ACTION_NEXT = "next"
_ACTION_PREVIOUS = "previous"


@dataclass(frozen=True, slots=True)
class MediaCommand:
    action: str
    source: str = ""
    at: float = 0.0


# ---------------------------------------------------------------------------
# Windows: RegisterHotKey + a private message loop
# ---------------------------------------------------------------------------

if os.name == "nt":
    import ctypes.wintypes as wintypes

    _WM_HOTKEY = 0x0312
    _WM_QUIT = 0x0012
    _MOD_NOREPEAT = 0x4000
    _VK_MEDIA_NEXT_TRACK = 0xB0
    _VK_MEDIA_PREV_TRACK = 0xB1
    _VK_MEDIA_STOP = 0xB2
    _VK_MEDIA_PLAY_PAUSE = 0xB3

    _MEDIA_HOTKEYS = {
        _VK_MEDIA_PLAY_PAUSE: _ACTION_TOGGLE,
        _VK_MEDIA_NEXT_TRACK: _ACTION_NEXT,
        _VK_MEDIA_PREV_TRACK: _ACTION_PREVIOUS,
        _VK_MEDIA_STOP: _ACTION_STOP,
    }

    class _WindowsMediaKeyThread(threading.Thread):
        def __init__(self, sink: "queue.SimpleQueue[MediaCommand]") -> None:
            super().__init__(name="media-keys", daemon=True)
            self._sink = sink
            self._stop_event = threading.Event()
            self._thread_id = 0
            self._registered: list[int] = []
            self._ready = threading.Event()

        @property
        def ready(self) -> threading.Event:
            return self._ready

        @property
        def ok(self) -> bool:
            return bool(self._registered)

        def run(self) -> None:
            try:
                user32 = ctypes.WinDLL("user32", use_last_error=True)
                kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
                user32.RegisterHotKey.argtypes = [
                    wintypes.HWND,
                    ctypes.c_int,
                    wintypes.UINT,
                    wintypes.UINT,
                ]
                user32.RegisterHotKey.restype = wintypes.BOOL
                user32.UnregisterHotKey.argtypes = [wintypes.HWND, ctypes.c_int]
                user32.UnregisterHotKey.restype = wintypes.BOOL
                user32.GetMessageW.argtypes = [
                    ctypes.POINTER(wintypes.MSG),
                    wintypes.HWND,
                    wintypes.UINT,
                    wintypes.UINT,
                ]
                user32.GetMessageW.restype = wintypes.BOOL
                user32.PostThreadMessageW.argtypes = [
                    wintypes.DWORD,
                    wintypes.UINT,
                    wintypes.WPARAM,
                    wintypes.LPARAM,
                ]
                user32.PostThreadMessageW.restype = wintypes.BOOL
                kernel32.GetCurrentThreadId.restype = wintypes.DWORD

                self._thread_id = int(kernel32.GetCurrentThreadId())
                for offset, virtual_key in enumerate(_MEDIA_HOTKEYS, start=1):
                    hotkey_id = 0x5540 + offset
                    if user32.RegisterHotKey(None, hotkey_id, _MOD_NOREPEAT, virtual_key):
                        self._registered.append(hotkey_id)
                    else:
                        log.warning(
                            "Cannot register media key 0x%02X (error %d); another player may own it",
                            virtual_key,
                            ctypes.get_last_error(),
                        )
                self._ready.set()
                if not self._registered:
                    log.warning("No headset media keys could be registered")
                    return

                message = wintypes.MSG()
                while not self._stop_event.is_set():
                    result = user32.GetMessageW(ctypes.byref(message), None, 0, 0)
                    if result <= 0:
                        break
                    if message.message == _WM_HOTKEY:
                        # wParam holds the id registered above, not the VK.
                        action = None
                        for offset, virtual_key in enumerate(_MEDIA_HOTKEYS, start=1):
                            if message.wParam == 0x5540 + offset:
                                action = _MEDIA_HOTKEYS[virtual_key]
                                break
                        if action is not None:
                            self._sink.put(MediaCommand(action, "hotkey", time.monotonic()))
                    elif message.message == _WM_QUIT:
                        break
            except Exception:
                log.exception("Windows media-key thread failed")
            finally:
                self._ready.set()
                try:
                    for hotkey_id in self._registered:
                        user32.UnregisterHotKey(None, hotkey_id)
                except Exception:
                    pass
                self._registered.clear()
                log.info("Windows media-key listener stopped")

        def stop(self) -> None:
            self._stop_event.set()
            if self._thread_id:
                try:
                    user32 = ctypes.WinDLL("user32", use_last_error=True)
                    user32.PostThreadMessageW(self._thread_id, _WM_QUIT, 0, 0)
                except Exception:
                    pass

    # Windows.Media.SystemMediaTransportControlsButton values.
    # Play and Pause are both mapped to "toggle": many headsets alternate Play
    # and Pause on their own idea of the state, so an explicit Pause while the
    # player is already paused (or the reverse) used to be a dead press.
    _SMTC_BUTTON_ACTIONS = {
        0: "toggle",
        1: "toggle",
        2: _ACTION_STOP,
        6: _ACTION_NEXT,
        7: _ACTION_PREVIOUS,
    }

    from .winshell import APP_USER_MODEL_ID as _AUMID

    def _icon_path() -> str:
        try:
            from .icons import app_icon_path

            return str(app_icon_path())
        except Exception:
            return ""

    def _register_app_identity() -> None:
        """Give the SMTC session a name and icon.

        A plain python.exe has no package identity, so Windows labels its media
        session "Unknown application".  Registering the AppUserModelID under
        HKCU (current user only, no admin rights) supplies the display name
        and icon used by the volume/media flyout.
        """
        try:
            import winreg

            key = winreg.CreateKey(winreg.HKEY_CURRENT_USER, rf"Software\Classes\AppUserModelId\{_AUMID}")
            with key:
                winreg.SetValueEx(key, "DisplayName", 0, winreg.REG_SZ, "UNI Audio")
                icon = _icon_path()
                if icon:
                    winreg.SetValueEx(key, "IconUri", 0, winreg.REG_SZ, icon)
        except Exception:
            log.debug("Could not register the app identity", exc_info=True)

    _thumb_cache: dict[str, Any] = {}

    def _load_cover_bytes(path: str) -> tuple[bytes | None, str]:
        """Return (image bytes, cache key) for a data URL, file URI or path."""
        if path.startswith("data:"):
            import base64
            import hashlib

            head, _, payload = path.partition(",")
            if not payload or "base64" not in head:
                return None, ""
            data = base64.b64decode(payload)
            return data, "data:" + hashlib.sha1(data).hexdigest()
        if path.startswith("file:"):
            from urllib.parse import unquote, urlparse

            path = unquote(urlparse(path).path).lstrip("/")
        if not path or not os.path.isfile(path):
            return None, ""
        with open(path, "rb") as handle:
            return handle.read(8 * 1024 * 1024), path

    def _style_cover(data: bytes, rounded: bool, step: int) -> bytes:
        """Square, optionally rounded (real alpha) and optionally scaled cover PNG.

        ``step`` 0..8 shrinks the picture inside a transparent canvas, which
        is how the sound reaction is shown (the flyout cannot animate).
        """
        import io

        from PIL import Image, ImageDraw

        size = 256
        img = Image.open(io.BytesIO(data)).convert("RGBA")
        side = min(img.size)
        left, top = (img.width - side) // 2, (img.height - side) // 2
        img = img.crop((left, top, left + side, top + side)).resize((size, size), Image.Resampling.LANCZOS)
        if rounded:
            mask = Image.new("L", (size * 4, size * 4), 0)
            ImageDraw.Draw(mask).rounded_rectangle((0, 0, size * 4 - 1, size * 4 - 1), radius=size * 4 * 0.17, fill=255)
            mask = mask.resize((size, size), Image.Resampling.LANCZOS)
            img.putalpha(mask)
        if step >= 0:
            scale = 0.80 + 0.20 * max(0, min(8, step)) / 8.0
            inner = max(8, int(size * scale))
            small = img.resize((inner, inner), Image.Resampling.LANCZOS)
            canvas = Image.new("RGBA", (size, size), (0, 0, 0, 0))
            canvas.paste(small, ((size - inner) // 2, (size - inner) // 2), small)
            img = canvas
        out = io.BytesIO()
        img.save(out, "PNG")
        return out.getvalue()

    def _set_thumbnail(updater: Any, path: str, rounded: bool = False, step: int = -1) -> None:
        """Show ``path`` (data URL or image file) as the media-flyout cover.

        The bytes are copied into an in-memory WinRT stream, which avoids file
        URI / sandbox quirks of unpackaged apps.  ``rounded`` / ``step`` bake
        transparent corners and the sound-reaction scale into the picture.
        """
        try:
            data, cache_key = _load_cover_bytes(path)
            if data is None:
                updater.thumbnail = None
                return
            cache_key = f"{cache_key}|{int(rounded)}|{step}"
            ref = _thumb_cache.get(cache_key)
            if ref is None:
                import asyncio

                if rounded or step >= 0:
                    data = _style_cover(data, rounded, step)

                from winrt.windows.storage.streams import (
                    DataWriter,
                    InMemoryRandomAccessStream,
                    RandomAccessStreamReference,
                )

                async def build() -> Any:
                    stream = InMemoryRandomAccessStream()
                    writer = DataWriter(stream)
                    writer.write_bytes(bytearray(data))
                    await writer.store_async()
                    await writer.flush_async()
                    writer.detach_stream()
                    stream.seek(0)
                    return RandomAccessStreamReference.create_from_stream(stream)

                ref = asyncio.run(build())
                if len(_thumb_cache) > 40:
                    _thumb_cache.clear()
                _thumb_cache[cache_key] = ref
            updater.thumbnail = ref
        except Exception:
            log.warning(
                "SMTC cover could not be set (needs the winrt-Windows.Storage.Streams package): %s",
                path[:80],
                exc_info=True,
            )

    class _WindowsSmtcThread(threading.Thread):
        """Own a System Media Transport Controls session.

        Bluetooth headset buttons reach Windows through AVRCP and are delivered
        to the active SMTC session, not as keyboard events.  A ``MediaPlayer``
        is used purely as the host of the session; it never plays anything.
        The session must also mirror the real playback state, because Windows
        decides between Play and Pause from ``PlaybackStatus``.
        """

        def __init__(self, sink: "queue.SimpleQueue[MediaCommand]") -> None:
            super().__init__(name="media-smtc", daemon=True)
            self._sink = sink
            self._stop_event = threading.Event()
            self._ready = threading.Event()
            self._ok = False
            self._lock = threading.Lock()
            self._pending: tuple[str, str, str, str, bool, int] | None = None

        @property
        def ready(self) -> threading.Event:
            return self._ready

        @property
        def ok(self) -> bool:
            return self._ok

        def update(self, status: str, title: str, artist: str, cover: str = "",
                   rounded: bool = False, step: int = -1) -> None:
            with self._lock:
                self._pending = (status, title, artist, cover, rounded, step)

        def run(self) -> None:
            ole32 = None
            player = None
            smtc = None
            token = None
            try:
                ole32 = ctypes.WinDLL("ole32")
                ole32.CoInitializeEx(None, 0)  # COINIT_MULTITHREADED
            except Exception:
                ole32 = None
            try:
                try:
                    ctypes.WinDLL("shell32").SetCurrentProcessExplicitAppUserModelID(
                        ctypes.c_wchar_p(_AUMID)
                    )
                except Exception:
                    pass
                _register_app_identity()
                from winrt.windows.media import (
                    MediaPlaybackStatus,
                    MediaPlaybackType,
                )
                from winrt.windows.media.playback import MediaPlayer

                statuses = {
                    "Playing": MediaPlaybackStatus.PLAYING,
                    "Paused": MediaPlaybackStatus.PAUSED,
                    "Stopped": MediaPlaybackStatus.STOPPED,
                }

                def on_button(sender: Any, args: Any) -> None:
                    try:
                        action = _SMTC_BUTTON_ACTIONS.get(int(args.button))
                        if action:
                            self._sink.put(MediaCommand(action, "smtc", time.monotonic()))
                    except Exception:
                        log.debug("SMTC button handler failed", exc_info=True)

                player = MediaPlayer()
                # Without this the MediaPlayer wires the buttons to itself.
                player.command_manager.is_enabled = False
                smtc = player.system_media_transport_controls
                smtc.is_enabled = True
                smtc.is_play_enabled = True
                smtc.is_pause_enabled = True
                smtc.is_stop_enabled = True
                smtc.is_next_enabled = True
                smtc.is_previous_enabled = True
                smtc.display_updater.type = MediaPlaybackType.MUSIC
                smtc.display_updater.music_properties.title = "UNI Audio"
                smtc.display_updater.update()
                smtc.playback_status = MediaPlaybackStatus.STOPPED
                token = smtc.add_button_pressed(on_button)
                self._ok = True
                log.info("Windows SMTC session registered (Bluetooth headset buttons)")
            except Exception:
                log.warning(
                    "Windows SMTC unavailable - Bluetooth headset buttons may not work. "
                    "Install the dependency: pip install \"winrt-Windows.Media.Playback[all]\" "
                    "\"winrt-Windows.Media[all]\"",
                    exc_info=True,
                )
                self._ready.set()
                return
            self._ready.set()

            applied: tuple[str, str, str, str, bool, int] | None = None
            try:
                while not self._stop_event.wait(0.1):
                    with self._lock:
                        pending, self._pending = self._pending, None
                    if pending is None or pending == applied:
                        continue
                    status, title, artist, cover, rounded, step = pending
                    try:
                        if applied is None or applied[1:] != pending[1:]:
                            props = smtc.display_updater.music_properties
                            props.title = title or "UNI Audio"
                            props.artist = artist or ""
                            # No track cover -> the app icon, never an empty/green tile.
                            _set_thumbnail(smtc.display_updater, cover or _icon_path(), bool(cover) and rounded, step)
                            smtc.display_updater.update()
                        smtc.playback_status = statuses.get(status, MediaPlaybackStatus.STOPPED)
                        applied = pending
                    except Exception:
                        log.debug("SMTC state update failed", exc_info=True)
            except Exception:
                log.exception("Windows SMTC thread failed")
            finally:
                try:
                    if smtc is not None and token is not None:
                        smtc.remove_button_pressed(token)
                except Exception:
                    pass
                try:
                    if player is not None:
                        player.close()
                except Exception:
                    pass
                if ole32 is not None:
                    try:
                        ole32.CoUninitialize()
                    except Exception:
                        pass
                log.info("Windows SMTC session closed")

        def stop(self) -> None:
            self._stop_event.set()


# ---------------------------------------------------------------------------
# Linux: MPRIS 2 service (preferred) and X11 key grab fallback
# ---------------------------------------------------------------------------

if sys.platform.startswith("linux"):
    from PySide6.QtCore import Property, QObject, Slot
    from PySide6.QtDBus import QDBusConnection, QDBusMessage, QDBusVariant

    _MPRIS_SERVICE = "org.mpris.MediaPlayer2.uni_audio"
    _MPRIS_PATH = "/org/mpris/MediaPlayer2"
    _MPRIS_ROOT = "org.mpris.MediaPlayer2"
    _MPRIS_PLAYER = "org.mpris.MediaPlayer2.Player"

    class _MprisRoot(QObject):
        def __init__(self) -> None:
            super().__init__()

        @Property(bool)
        def CanQuit(self) -> bool:  # noqa: N802 - D-Bus property name
            return False

        @Property(bool)
        def CanRaise(self) -> bool:  # noqa: N802
            return True

        @Property(str)
        def Identity(self) -> str:  # noqa: N802
            from ..constants import APP_NAME

            return APP_NAME

        @Property(str)
        def DesktopEntry(self) -> str:  # noqa: N802
            return "uni_audio"

        @Property("QStringList")
        def SupportedUriSchemes(self) -> list[str]:  # noqa: N802
            return ["file"]

        @Property("QStringList")
        def SupportedMimeTypes(self) -> list[str]:  # noqa: N802
            return ["audio/mpeg", "audio/flac", "audio/ogg", "audio/wav", "audio/mp4"]

        @Slot()
        def Raise(self) -> None:  # noqa: N802
            # The backend cannot raise a UI it does not own; this is a hint.
            return None

        @Slot()
        def Quit(self) -> None:  # noqa: N802
            return None

    class _MprisPlayer(QObject):
        def __init__(
            self,
            sink: "queue.SimpleQueue[MediaCommand]",
            snapshot: Callable[[], dict[str, Any]],
        ) -> None:
            super().__init__()
            self._sink = sink
            self._snapshot = snapshot

        def _enqueue(self, action: str) -> None:
            self._sink.put(MediaCommand(action, "mpris", time.monotonic()))

        @Slot()
        def PlayPause(self) -> None:  # noqa: N802
            self._enqueue(_ACTION_TOGGLE)

        @Slot()
        def Play(self) -> None:  # noqa: N802
            self._enqueue(_ACTION_PLAY)

        @Slot()
        def Pause(self) -> None:  # noqa: N802
            self._enqueue(_ACTION_PAUSE)

        @Slot()
        def Stop(self) -> None:  # noqa: N802
            self._enqueue(_ACTION_STOP)

        @Slot()
        def Next(self) -> None:  # noqa: N802
            self._enqueue(_ACTION_NEXT)

        @Slot()
        def Previous(self) -> None:  # noqa: N802
            self._enqueue(_ACTION_PREVIOUS)

        @Slot()
        def Seek(self, offset: int) -> None:  # noqa: N802
            return None

        @Slot("qlonglong")
        def SetPosition(self, track_id: Any, position: int) -> None:  # noqa: N802
            return None

        @Slot(str)
        def OpenUri(self, uri: str) -> None:  # noqa: N802
            return None

        @Property(str)
        def PlaybackStatus(self) -> str:  # noqa: N802
            status = str(self._snapshot().get("status", "idle"))
            if status == "playing":
                return "Playing"
            if status in ("paused", "loading"):
                return "Paused"
            return "Stopped"

        @Property(str)
        def LoopStatus(self) -> str:  # noqa: N802
            repeat = str(self._snapshot().get("repeat", "off"))
            return "Track" if repeat == "one" else ("Playlist" if repeat == "all" else "None")

        @Property(float)
        def Rate(self) -> float:  # noqa: N802
            try:
                return float(self._snapshot().get("speed", 1.0))
            except (TypeError, ValueError):
                return 1.0

        @Property(bool)
        def Shuffle(self) -> bool:  # noqa: N802
            return bool(self._snapshot().get("shuffle"))

        @Property(float)
        def Volume(self) -> float:  # noqa: N802
            try:
                return float(self._snapshot().get("volume", 0.8))
            except (TypeError, ValueError):
                return 0.8

        @Property("qlonglong")
        def Position(self) -> int:  # noqa: N802
            try:
                return int(float(self._snapshot().get("position", 0.0)) * 1_000_000)
            except (TypeError, ValueError):
                return 0

        @Property(bool)
        def CanControl(self) -> bool:  # noqa: N802
            return True

        @Property(bool)
        def CanPlay(self) -> bool:  # noqa: N802
            return True

        @Property(bool)
        def CanPause(self) -> bool:  # noqa: N802
            return True

        @Property(bool)
        def CanGoNext(self) -> bool:  # noqa: N802
            return True

        @Property(bool)
        def CanGoPrevious(self) -> bool:  # noqa: N802
            return True

        @Property(bool)
        def CanSeek(self) -> bool:  # noqa: N802
            return False

        @Property(float)
        def MinimumRate(self) -> float:  # noqa: N802
            return 0.25

        @Property(float)
        def MaximumRate(self) -> float:  # noqa: N802
            return 4.0

        @Property("QVariantMap")
        def Metadata(self) -> dict[str, Any]:  # noqa: N802
            snapshot = self._snapshot()
            track = snapshot.get("track") if isinstance(snapshot.get("track"), dict) else {}
            title = str(track.get("title") or "UNI Audio")
            artist = str(track.get("artist") or "")
            album = str(track.get("album") or "")
            try:
                from PySide6.QtDBus import QDBusObjectPath

                track_id = QDBusObjectPath("/org/uni_audio/track/0")
            except Exception:
                track_id = "/org/uni_audio/track/0"
            length = 0
            try:
                length = int(float(track.get("duration") or 0.0) * 1_000_000)
            except (TypeError, ValueError):
                pass
            metadata: dict[str, Any] = {
                "mpris:trackid": track_id,
                "xesam:title": title,
                "xesam:artist": [artist] if artist else [],
                "xesam:album": album,
            }
            if length > 0:
                metadata["mpris:length"] = length
            return metadata

    class _MprisService:
        def __init__(self, sink: "queue.SimpleQueue[MediaCommand]", snapshot: Callable[[], dict[str, Any]]) -> None:
            self._sink = sink
            self._snapshot = snapshot
            self._bus: QDBusConnection | None = None
            self._root: _MprisRoot | None = None
            self._player: _MprisPlayer | None = None
            self._last_state: tuple[Any, ...] | None = None

        def start(self) -> bool:
            try:
                bus = QDBusConnection.sessionBus()
                if not bus.isConnected():
                    log.info("No D-Bus session bus; MPRIS media keys are unavailable")
                    return False
                self._root = _MprisRoot()
                self._player = _MprisPlayer(self._sink, self._snapshot)
                if not bus.registerService(_MPRIS_SERVICE):
                    log.info("MPRIS service name is already taken; media keys disabled")
                    return False
                options = (
                    QDBusConnection.RegisterOption.ExportAllSlots
                    | QDBusConnection.RegisterOption.ExportAllProperties
                )
                root_ok = bus.registerObject(_MPRIS_PATH, _MPRIS_ROOT, self._root, options)
                player_ok = bus.registerObject(_MPRIS_PATH, _MPRIS_PLAYER, self._player, options)
                if not (root_ok and player_ok):
                    log.warning("MPRIS object registration failed (root=%s, player=%s)", root_ok, player_ok)
                    bus.unregisterService(_MPRIS_SERVICE)
                    return False
                self._bus = bus
                log.info("MPRIS media-key service registered as %s", _MPRIS_SERVICE)
                return True
            except Exception:
                log.debug("MPRIS registration failed", exc_info=True)
                return False

        def notify_state(self) -> None:
            bus, player = self._bus, self._player
            if bus is None or player is None:
                return
            try:
                status = player.PlaybackStatus
                metadata = player.Metadata
                state = (status, metadata.get("xesam:title"), metadata.get("xesam:artist"))
                if state == self._last_state:
                    return
                self._last_state = state
                message = QDBusMessage.createSignal(
                    _MPRIS_PATH,
                    "org.freedesktop.DBus.Properties",
                    "PropertiesChanged",
                )
                message.setArguments(
                    [
                        _MPRIS_PLAYER,
                        {"PlaybackStatus": QDBusVariant(status)},
                        [],
                    ]
                )
                bus.send(message)
            except Exception:
                log.debug("Could not emit MPRIS PropertiesChanged", exc_info=True)

        def close(self) -> None:
            bus = self._bus
            if bus is None:
                return
            try:
                bus.unregisterObject(_MPRIS_PATH)
            except Exception:
                pass
            try:
                bus.unregisterService(_MPRIS_SERVICE)
            except Exception:
                pass
            self._bus = None
            self._root = None
            self._player = None

    class _XKeyEvent(ctypes.Structure):
        _fields_ = [
            ("type", ctypes.c_int),
            ("serial", ctypes.c_ulong),
            ("send_event", ctypes.c_int),
            ("display", ctypes.c_void_p),
            ("window", ctypes.c_ulong),
            ("root", ctypes.c_ulong),
            ("subwindow", ctypes.c_ulong),
            ("time", ctypes.c_ulong),
            ("x", ctypes.c_int),
            ("y", ctypes.c_int),
            ("x_root", ctypes.c_int),
            ("y_root", ctypes.c_int),
            ("state", ctypes.c_uint),
            ("keycode", ctypes.c_uint),
            ("same_screen", ctypes.c_int),
        ]

    class _XEvent(ctypes.Union):
        _fields_ = [
            ("type", ctypes.c_int),
            ("xkey", _XKeyEvent),
            ("pad", ctypes.c_long * 24),
        ]

    class _X11MediaKeyThread(threading.Thread):
        _KEY_ACTIONS = {
            0x1008FF14: _ACTION_TOGGLE,  # XF86AudioPlay
            0x1008FF31: _ACTION_PAUSE,  # XF86AudioPause
            0x1008FF15: _ACTION_STOP,  # XF86AudioStop
            0x1008FF16: _ACTION_PREVIOUS,  # XF86AudioPrev
            0x1008FF17: _ACTION_NEXT,  # XF86AudioNext
        }

        def __init__(self, sink: "queue.SimpleQueue[MediaCommand]") -> None:
            super().__init__(name="media-keys-x11", daemon=True)
            self._sink = sink
            self._stop_event = threading.Event()
            self._display: int | None = None
            self._keycodes: dict[int, int] = {}
            self._lib = None

        def run(self) -> None:
            try:
                lib = ctypes.CDLL("libX11.so.6")
                self._lib = lib
                lib.XOpenDisplay.argtypes = [ctypes.c_char_p]
                lib.XOpenDisplay.restype = ctypes.c_void_p
                lib.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
                lib.XDefaultRootWindow.restype = ctypes.c_ulong
                lib.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
                lib.XKeysymToKeycode.restype = ctypes.c_ubyte
                lib.XGrabKey.argtypes = [
                    ctypes.c_void_p,
                    ctypes.c_int,
                    ctypes.c_uint,
                    ctypes.c_ulong,
                    ctypes.c_int,
                    ctypes.c_int,
                    ctypes.c_int,
                ]
                lib.XUngrabKey.argtypes = [
                    ctypes.c_void_p,
                    ctypes.c_int,
                    ctypes.c_uint,
                    ctypes.c_ulong,
                ]
                lib.XSelectInput.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_long]
                lib.XPending.argtypes = [ctypes.c_void_p]
                lib.XPending.restype = ctypes.c_int
                lib.XNextEvent.argtypes = [ctypes.c_void_p, ctypes.POINTER(_XEvent)]
                lib.XFlush.argtypes = [ctypes.c_void_p]
                lib.XCloseDisplay.argtypes = [ctypes.c_void_p]

                display = lib.XOpenDisplay(None)
                if not display:
                    log.info("X11 display unavailable; X11 media-key fallback disabled")
                    return
                self._display = int(display)
                root = int(lib.XDefaultRootWindow(display))
                lib.XSelectInput(display, root, 1)  # KeyPressMask
                for keysym in self._KEY_ACTIONS:
                    keycode = int(lib.XKeysymToKeycode(display, keysym))
                    if keycode:
                        # AnyModifier (0x8000) so Num/Caps Lock do not block it.
                        lib.XGrabKey(display, keycode, 0x8000, root, 1, 1, 1)
                        self._keycodes[keycode] = keysym
                lib.XFlush(display)
                log.info("X11 media-key listener active (%d keys)", len(self._keycodes))

                event = _XEvent()
                while not self._stop_event.is_set():
                    while lib.XPending(display):
                        lib.XNextEvent(display, ctypes.byref(event))
                        if event.type == 2 and event.xkey.keycode in self._keycodes:  # KeyPress
                            action = self._KEY_ACTIONS.get(self._keycodes[event.xkey.keycode])
                            if action:
                                self._sink.put(MediaCommand(action, "x11", time.monotonic()))
                    time.sleep(0.05)
            except Exception:
                log.debug("X11 media-key listener failed", exc_info=True)
            finally:
                if self._display and self._lib is not None:
                    try:
                        display = ctypes.c_void_p(self._display)
                        root = int(self._lib.XDefaultRootWindow(display))
                        for keycode in self._keycodes:
                            self._lib.XUngrabKey(display, keycode, 0x8000, root)
                        self._lib.XCloseDisplay(display)
                    except Exception:
                        pass
                self._display = None

        def stop(self) -> None:
            self._stop_event.set()


# ---------------------------------------------------------------------------
# Public facade
# ---------------------------------------------------------------------------


class MediaKeyService:
    """Own the platform media-key listener and expose a simple action queue."""

    def __init__(self, controller: Any | None = None, *, enabled: bool = True) -> None:
        self._controller = controller
        self._enabled = bool(enabled) and os.environ.get("UNI_AUDIO_MEDIA_KEYS", "1").strip() not in ("0", "false", "no")
        self._commands: "queue.SimpleQueue[MediaCommand]" = queue.SimpleQueue()
        self._windows: Any = None
        self._mpris: Any = None
        self._x11: Any = None
        self._smtc: Any = None
        self._started = False
        self._last_command: MediaCommand | None = None
        self._last_notify = 0.0
        self._cover_round = True
        self._cover_pulse = False
        self._pulse_level = 0.0
        self._pulse_step = 8
        self._last_pulse = 0.0

    def set_cover_style(self, rounded: bool, pulse: bool) -> None:
        if rounded != self._cover_round or pulse != self._cover_pulse:
            self._cover_round = bool(rounded)
            self._cover_pulse = bool(pulse)
            self._pulse_step = 8
            self._last_notify = 0.0

    def _pulse_tick(self, playing: bool) -> int:
        """Smoothed, quantised sound level for the flyout cover (-1 = off)."""
        if not self._cover_pulse:
            return -1
        if not playing:
            self._pulse_step = 8
            return 8
        now = time.monotonic()
        if now - self._last_pulse >= 0.12:
            self._last_pulse = now
            try:
                raw = float(self._controller.raw_level()) if self._controller is not None else 0.0
            except Exception:
                raw = 0.0
            # fast attack, slow release
            self._pulse_level = raw if raw > self._pulse_level else self._pulse_level * 0.7 + raw * 0.3
            self._pulse_step = int(round(max(0.0, min(1.0, self._pulse_level)) * 8))
        return self._pulse_step

    @property
    def active(self) -> bool:
        return bool(self._windows or self._mpris or self._x11 or self._smtc)

    def start(self) -> None:
        if self._started or not self._enabled:
            return
        self._started = True
        if os.name == "nt":
            try:
                self._smtc = _WindowsSmtcThread(self._commands)
                self._smtc.start()
                self._smtc.ready.wait(3.0)
                if not self._smtc.ok:
                    self._smtc = None
            except Exception:
                log.debug("Windows SMTC setup failed", exc_info=True)
                self._smtc = None
            try:
                self._windows = _WindowsMediaKeyThread(self._commands)
                self._windows.start()
                self._windows.ready.wait(1.0)
                if self._windows.ok:
                    log.info("Media keys enabled (Windows RegisterHotKey)")
                else:
                    self._windows = None
            except Exception:
                log.debug("Windows media-key setup failed", exc_info=True)
            return
        if sys.platform.startswith("linux"):
            try:
                self._mpris = _MprisService(self._commands, self._snapshot)
                if self._mpris.start():
                    log.info("Headset media keys enabled (MPRIS)")
                    return
                self._mpris = None
            except Exception:
                log.debug("MPRIS media-key setup failed", exc_info=True)
            try:
                self._x11 = _X11MediaKeyThread(self._commands)
                self._x11.start()
                log.info("Headset media keys enabled (X11 fallback)")
            except Exception:
                log.debug("X11 media-key fallback failed", exc_info=True)

    def _snapshot(self) -> dict[str, Any]:
        controller = self._controller
        if controller is None:
            return {}
        try:
            state = controller.build_state()
            return state if isinstance(state, dict) else {}
        except Exception:
            return {}

    def poll(self) -> list[str]:
        actions: list[str] = []
        while True:
            try:
                command = self._commands.get_nowait()
            except queue.Empty:
                break
            if not command.action:
                continue
            last = self._last_command
            # A single press must never toggle twice (SMTC may emit Play+Pause).
            if (
                last is not None
                and last.action == "toggle"
                and command.action in ("toggle", "play", "pause")
                and command.at - last.at < 0.25
            ):
                log.debug("Dropping repeated toggle from %s", command.source)
                continue
            # Some stacks report one physical press through two channels
            # (e.g. SMTC and a hotkey).  Drop the echo from a different source.
            if (
                last is not None
                and last.action == command.action
                and last.source != command.source
                and command.at - last.at < 0.3
            ):
                log.debug("Dropping duplicate %s from %s", command.action, command.source)
                continue
            self._last_command = command
            log.info("Media command: %s (via %s)", command.action, command.source or "?")
            actions.append(command.action)
        return actions

    def notify_state(self, *, force: bool = False) -> None:
        if self._mpris is None and self._smtc is None:
            return
        now = time.monotonic()
        pulsing = self._cover_pulse and self._smtc is not None
        if not force and now - self._last_notify < (0.12 if pulsing else 0.25):
            return
        self._last_notify = now
        if self._smtc is not None:
            snapshot = self._snapshot()
            track = snapshot.get("track") if isinstance(snapshot.get("track"), dict) else {}
            status = str(snapshot.get("status", "idle"))
            if status == "playing":
                label = "Playing"
            elif status in ("paused", "loading"):
                label = "Paused"
            else:
                label = "Stopped"
            self._smtc.update(
                label,
                str(track.get("title") or ""),
                str(track.get("artist") or ""),
                str(snapshot.get("cover") or ""),
                self._cover_round,
                self._pulse_tick(status == "playing"),
            )
        if self._mpris is not None:
            self._mpris.notify_state()

    def close(self) -> None:
        for item in (self._windows, self._x11, self._smtc):
            if item is not None:
                try:
                    item.stop()
                except Exception:
                    pass
        if self._mpris is not None:
            try:
                self._mpris.close()
            except Exception:
                pass
        self._windows = None
        self._x11 = None
        self._smtc = None
        self._mpris = None
        self._started = False
        log.info("Media-key service stopped")
