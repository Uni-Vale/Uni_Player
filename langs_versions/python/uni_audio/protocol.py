"""JSON protocol shared by the backend and the UI.

The transport itself is intentionally dumb.  This module defines the envelope,
the command whitelist and payload normalisation.  Keeping every validation in
one place means the UI cannot accidentally put the audio callback into an
invalid state and malformed IPC input is rejected before it reaches the player.

Envelope::

    {
      "v": 1,
      "kind": "command" | "hello" | "state" | "progress" | "ack" | "error",
      "id": "request id, echoed in ack/error",
      "cmd": "seek",
      "data": {...},
      "ts": 1700000000.0
    }
"""

from __future__ import annotations

import sys

import time
from typing import Any, Callable

from .constants import (
    APP_NAME,
    DEFAULT_FADE_MS,
    DEFAULT_REPEAT,
    DEFAULT_SPEED,
    DEFAULT_VOLUME,
    MAX_FADE_MS,
    MAX_QUEUE_ITEMS,
    MAX_PATH_LENGTH,
    MAX_SPEED,
    MIN_SPEED,
    PROTOCOL_VERSION,
    REPEAT_MODES,
)
from .styles import DEFAULT_STYLE, STYLE_PARAMS, STYLES


class ProtocolError(ValueError):
    """Raised for a message that cannot be validated."""


# ---------------------------------------------------------------------------
# Envelope helpers
# ---------------------------------------------------------------------------


def _envelope(kind: str, *, request_id: str | None = None, **extra: Any) -> dict[str, Any]:
    message: dict[str, Any] = {"v": PROTOCOL_VERSION, "kind": kind, "ts": time.time()}
    if request_id is not None:
        message["id"] = request_id
    message.update(extra)
    return message


def hello(client: str = "ui") -> dict[str, Any]:
    return _envelope("hello", data={"client": client, "protocol": PROTOCOL_VERSION})


def command(cmd: str, data: dict[str, Any] | None = None, request_id: str | None = None) -> dict[str, Any]:
    return _envelope("command", request_id=request_id, cmd=cmd, data=data or {})


def state(snapshot: dict[str, Any], request_id: str | None = None) -> dict[str, Any]:
    return _envelope("state", request_id=request_id, data=snapshot)


def progress(data: dict[str, Any]) -> dict[str, Any]:
    return _envelope("progress", data=data)


def level(value: float) -> dict[str, Any]:
    """Tiny, frequently sent loudness sample (0..1) for UI animation."""
    return _envelope("level", data={"level": round(float(value), 3)})


def ack(cmd: str, request_id: str | None, ok: bool = True, message: str | None = None) -> dict[str, Any]:
    data: dict[str, Any] = {"ok": ok, "cmd": cmd}
    if message:
        data["message"] = message
    return _envelope("ack", request_id=request_id, data=data)


def error(
    message: str,
    *,
    code: str = "error",
    request_id: str | None = None,
    cmd: str | None = None,
) -> dict[str, Any]:
    data = {"code": code, "message": str(message)}
    if cmd:
        data["cmd"] = cmd
    return _envelope("error", request_id=request_id, data=data)


def notify(event: str, message: str) -> dict[str, Any]:
    return _envelope("event", data={"event": event, "message": message})


# ---------------------------------------------------------------------------
# Validation
# ---------------------------------------------------------------------------


def _as_number(value: Any, name: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ProtocolError(f"{name} must be a number")
    value = float(value)
    if value != value:  # NaN
        raise ProtocolError(f"{name} must be finite")
    return value


def _clamp(value: float, low: float, high: float) -> float:
    return max(low, min(high, value))


def _as_bool(value: Any, name: str) -> bool:
    if not isinstance(value, bool):
        raise ProtocolError(f"{name} must be a boolean")
    return value


def _as_str(value: Any, name: str, *, max_len: int = 4096) -> str:
    if not isinstance(value, str):
        raise ProtocolError(f"{name} must be a string")
    if len(value) > max_len:
        raise ProtocolError(f"{name} is too long")
    return value


def _as_paths(value: Any) -> list[str]:
    if not isinstance(value, list):
        raise ProtocolError("paths must be a list")
    if len(value) > MAX_QUEUE_ITEMS:
        raise ProtocolError("too many paths")
    result: list[str] = []
    for raw in value:
        path = _as_str(raw, "path", max_len=MAX_PATH_LENGTH)
        if path:
            result.append(path)
    return result


CommandNormalizer = Callable[[dict[str, Any]], dict[str, Any]]


def _normalize_seek(data: dict[str, Any]) -> dict[str, Any]:
    position = _as_number(data.get("position"), "position")
    if position < 0:
        raise ProtocolError("position must not be negative")
    return {"position": min(position, 24 * 3600.0)}


def _normalize_speed(data: dict[str, Any]) -> dict[str, Any]:
    value = _as_number(data.get("value"), "value")
    return {"value": _clamp(value, MIN_SPEED, MAX_SPEED)}


def _normalize_volume(data: dict[str, Any]) -> dict[str, Any]:
    value = _as_number(data.get("value"), "value")
    return {"value": _clamp(value, 0.0, 1.0)}


def _normalize_reverb(data: dict[str, Any]) -> dict[str, Any]:
    result = {
        "enabled": _as_bool(data.get("enabled", False), "enabled"),
        "room_size": _clamp(_as_number(data.get("room_size", 0.5), "room_size"), 0.0, 1.0),
        "damping": _clamp(_as_number(data.get("damping", 0.5), "damping"), 0.0, 1.0),
        "wet_level": _clamp(_as_number(data.get("wet_level", 0.25), "wet_level"), 0.0, 1.0),
        "dry_level": _clamp(_as_number(data.get("dry_level", 0.8), "dry_level"), 0.0, 1.0),
        "width": _clamp(_as_number(data.get("width", 1.0), "width"), 0.0, 1.0),
    }
    if not result["enabled"] and result["wet_level"] == 0.0:
        result["wet_level"] = 0.25
    return result


def _normalize_echo(data: dict[str, Any]) -> dict[str, Any]:
    result = {
        "enabled": _as_bool(data.get("enabled", False), "enabled"),
        "delay_seconds": _clamp(
            _as_number(data.get("delay_seconds", 0.28), "delay_seconds"), 0.01, 2.0
        ),
        "feedback": _clamp(_as_number(data.get("feedback", 0.28), "feedback"), 0.0, 0.95),
        "mix": _clamp(_as_number(data.get("mix", 0.25), "mix"), 0.0, 1.0),
    }
    return result


def _normalize_fade(data: dict[str, Any]) -> dict[str, Any]:
    value = _as_number(data.get("ms"), "ms")
    return {"ms": int(round(_clamp(value, 0.0, MAX_FADE_MS)))}


def _normalize_stream(data: dict[str, Any]) -> dict[str, Any]:
    """Partial update: only the fields that are present are validated and kept."""
    result: dict[str, Any] = {}
    if "enabled" in data:
        result["enabled"] = _as_bool(data["enabled"], "enabled")
    if "lan" in data:
        result["lan"] = _as_bool(data["lan"], "lan")
    if "volume" in data:
        result["volume"] = _clamp(_as_number(data["volume"], "volume"), 0.0, 1.0)
    if "bitrate" in data:
        kbps = int(_as_number(data["bitrate"], "bitrate"))
        if kbps not in (96, 128, 160, 192, 256, 320):
            raise ProtocolError("unsupported bitrate")
        result["bitrate"] = kbps
    if "port" in data:
        port = _as_number(data["port"], "port")
        if not 1024 <= port <= 65535:
            raise ProtocolError("port must be between 1024 and 65535")
        result["port"] = int(port)
    return result


APP_FLAGS = ("glass", "blur", "cover_pulse", "tray", "media_keys", "animations", "rounded", "fx_tail", "output_auto", "fx_smooth", "fx_carry", "smtc_round", "smtc_pulse")


def _normalize_app(data: dict[str, Any]) -> dict[str, Any]:
    """Partial update of application (not playback) settings."""
    result: dict[str, Any] = {}
    for key in APP_FLAGS:
        if key in data:
            result[key] = _as_bool(data[key], key)
    if "glass_opacity" in data:
        result["glass_opacity"] = _clamp(_as_number(data["glass_opacity"], "glass_opacity"), 0.35, 0.95)
    for key, (low, high, _default) in STYLE_PARAMS.items():
        if key in data:
            result[key] = _clamp(_as_number(data[key], key), low, high)
    if "ui_style" in data:
        style = _as_str(data["ui_style"], "ui_style", max_len=32)
        if style not in STYLES:
            raise ProtocolError("unknown ui style")
        result["ui_style"] = style
    if "output_device" in data:
        result["output_device"] = _as_str(data["output_device"], "output_device", max_len=300)
    return result


def _normalize_language(data: dict[str, Any]) -> dict[str, Any]:
    lang = _as_str(data.get("lang"), "lang", max_len=8)
    if lang not in ("ru", "en"):
        raise ProtocolError("unsupported language")
    return {"lang": lang}


LAST_DIR_KINDS = ("queue", "cover", "export")


def _normalize_last_dir(data: dict[str, Any]) -> dict[str, Any]:
    kind = _as_str(data.get("kind"), "kind", max_len=16)
    if kind not in LAST_DIR_KINDS:
        raise ProtocolError("unknown directory kind")
    return {"kind": kind, "path": _as_str(data.get("path", ""), "path", max_len=MAX_PATH_LENGTH)}


def _normalize_paths(data: dict[str, Any]) -> dict[str, Any]:
    return {"paths": _as_paths(data.get("paths", []))}


def _normalize_index(data: dict[str, Any]) -> dict[str, Any]:
    idx = data.get("index")
    if isinstance(idx, bool) or not isinstance(idx, int):
        raise ProtocolError("index must be an integer")
    if idx < 0:
        raise ProtocolError("index must not be negative")
    return {"index": idx}


def _normalize_repeat(data: dict[str, Any]) -> dict[str, Any]:
    mode = _as_str(data.get("mode"), "mode", max_len=8)
    if mode not in REPEAT_MODES:
        raise ProtocolError("invalid repeat mode")
    return {"mode": mode}


def _normalize_path_arg(data: dict[str, Any]) -> dict[str, Any]:
    path = _as_str(data.get("path"), "path", max_len=MAX_PATH_LENGTH).strip()
    if not path:
        raise ProtocolError("path must not be empty")
    return {"path": path}


def _normalize_set_cover(data: dict[str, Any]) -> dict[str, Any]:
    result = _normalize_path_arg(data)
    crop = data.get("crop")
    if crop is not None:
        if not isinstance(crop, (list, tuple)) or len(crop) != 4:
            raise ProtocolError("crop must be [x, y, w, h]")
        x, y, w, h = (_clamp(_as_number(v, "crop"), 0.0, 1.0) for v in crop)
        if w < 0.01 or h < 0.01:
            raise ProtocolError("crop is too small")
        result["crop"] = [x, y, min(w, 1.0 - x), min(h, 1.0 - y)]
    return result


def _normalize_edit_track(data: dict[str, Any]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, limit in (("filename", 200), ("title", 300), ("artist", 300), ("album", 300)):
        if key in data and data[key] is not None:
            result[key] = _as_str(data[key], key, max_len=limit).strip()
    return result


def _normalize_shuffle(data: dict[str, Any]) -> dict[str, Any]:
    return {"enabled": _as_bool(data.get("enabled"), "enabled")}


_COMMANDS: dict[str, CommandNormalizer | None] = {
    "play": None,
    "pause": None,
    "toggle": None,
    "stop": None,
    "next": None,
    "previous": None,
    "seek": _normalize_seek,
    "set_speed": _normalize_speed,
    "set_volume": _normalize_volume,
    "set_reverb": _normalize_reverb,
    "set_echo": _normalize_echo,
    "set_fade": _normalize_fade,
    "set_stream": _normalize_stream,
    "set_language": _normalize_language,
    "set_app": _normalize_app,
    "set_last_dir": _normalize_last_dir,
    "open_paths": _normalize_paths,
    "play_index": _normalize_index,
    "remove_index": _normalize_index,
    "clear_queue": None,
    "set_repeat": _normalize_repeat,
    "set_shuffle": _normalize_shuffle,
    "export_audio": _normalize_path_arg,
    "cancel_export": None,
    "export_cover": _normalize_path_arg,
    "set_cover": _normalize_set_cover,
    "edit_track": _normalize_edit_track,
    "remove_cover": None,
    "reset_cover": None,
    "request_state": None,
    "refresh_outputs": None,
    "shutdown": None,
}

COMMAND_NAMES = frozenset(_COMMANDS)


def validate_command(message: dict[str, Any]) -> tuple[str, dict[str, Any], str | None]:
    """Validate an incoming command.

    Returns ``(cmd, normalized_data, request_id)`` or raises ``ProtocolError``.
    """
    if not isinstance(message, dict):
        raise ProtocolError("message must be an object")
    if message.get("kind") != "command":
        raise ProtocolError("expected a command message")
    version = message.get("v")
    if version != PROTOCOL_VERSION:
        raise ProtocolError(f"unsupported protocol version: {version!r}")
    cmd = message.get("cmd")
    if not isinstance(cmd, str) or cmd not in _COMMANDS:
        raise ProtocolError(f"unknown command: {cmd!r}")
    data = message.get("data", {})
    if data is None:
        data = {}
    if not isinstance(data, dict):
        raise ProtocolError("command data must be an object")
    normalizer = _COMMANDS[cmd]
    normalized = normalizer(data) if normalizer is not None else {}
    request_id = message.get("id")
    if request_id is not None and not isinstance(request_id, str):
        raise ProtocolError("id must be a string")
    return cmd, normalized, request_id


def is_hello(message: dict[str, Any]) -> bool:
    return isinstance(message, dict) and message.get("kind") == "hello"


def initial_settings() -> dict[str, Any]:
    """The part of a snapshot that is useful before a track is loaded."""
    return {
        "speed": DEFAULT_SPEED,
        "volume": DEFAULT_VOLUME,
        "repeat": DEFAULT_REPEAT,
        "shuffle": False,
        "fade_ms": DEFAULT_FADE_MS,
        "language": "ru",
        "stream": {"enabled": False, "volume": 0.8, "port": 8765, "lan": False, "bitrate": 192},
        "app": {
            # UI style (see styles.py); view settings below are the user's own
            # values for styles that expose them
            "ui_style": DEFAULT_STYLE,
            "glass": True,
            "glass_opacity": 0.74,
            # Aerogel style settings (see styles.py)
            **{key: default for key, (_lo, _hi, default) in STYLE_PARAMS.items()},
            "blur": True,
            "cover_pulse": True,
            "tray": True,
            "media_keys": True,
            "animations": True,
            # compositors that draw their own window border (Hyprland, tiling WMs)
            # round it differently; square corners match them better
            "rounded": not sys.platform.startswith("linux"),
            # effects keep ringing after a pause until they decay
            "fx_tail": False,
            # cross-fade effect changes instead of switching abruptly
            "fx_smooth": True,
            # reverb/echo of the previous track keep ringing over the next one
            "fx_carry": False,
            # Windows media panel: rounded (transparent-corner) cover / cover that beats
            "smtc_round": True,
            "smtc_pulse": False,
            # follow the system default output; off = use output_device
            "output_auto": True,
            "output_device": "",
        },
        "last_dirs": {"queue": "", "cover": "", "export": ""},
        "queue_sources": [],
        "last_track": "",
        "last_position": 0.0,
        "reverb": {
            "enabled": False,
            "room_size": 0.58,
            "damping": 0.45,
            "wet_level": 0.22,
            "dry_level": 0.8,
            "width": 1.0,
        },
        "echo": {
            "enabled": False,
            "delay_seconds": 0.28,
            "feedback": 0.3,
            "mix": 0.22,
        },
    }


def backend_identity() -> dict[str, Any]:
    return {"name": APP_NAME, "protocol": PROTOCOL_VERSION}
