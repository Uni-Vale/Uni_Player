"""Tiny JSON settings store.

Deliberately dependency-free and atomic: settings are written to a temporary
file next to the real one and then replaced.  Corrupt files fall back to
defaults rather than preventing playback.
"""

from __future__ import annotations

import json
import logging
import os
import tempfile
from pathlib import Path
from typing import Any

from .constants import MAX_FADE_MS
from .paths import settings_path
from .protocol import initial_settings
from .styles import STYLE_PARAMS, clamp_param, normalize_style

log = logging.getLogger(__name__)


class SettingsStore:
    def __init__(self, path: Path | None = None) -> None:
        self.path = path or settings_path()
        self.data = self._defaults()

    @staticmethod
    def _defaults() -> dict[str, Any]:
        base = initial_settings()
        return {
            "volume": base["volume"],
            "speed": base["speed"],
            "repeat": base["repeat"],
            "shuffle": base["shuffle"],
            "fade_ms": base["fade_ms"],
            "language": base["language"],
            "stream": dict(base["stream"]),
            "app": dict(base["app"]),
            "last_dirs": dict(base["last_dirs"]),
            "queue_sources": [],
            "last_track": "",
            "last_position": 0.0,
            "reverb": base["reverb"],
            "echo": base["echo"],
        }

    def load(self) -> dict[str, Any]:
        defaults = self._defaults()
        try:
            raw = json.loads(self.path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            self.data = defaults
            return self.data
        except (OSError, json.JSONDecodeError) as exc:
            log.warning("Cannot read settings %s: %s", self.path, exc)
            self.data = defaults
            return self.data
        if not isinstance(raw, dict):
            self.data = defaults
            return self.data
        # Merge field by field and clamp lightly; protocol validation still
        # happens for IPC commands.
        data = defaults
        try:
            if isinstance(raw.get("volume"), (int, float)):
                data["volume"] = max(0.0, min(1.0, float(raw["volume"])))
            if isinstance(raw.get("speed"), (int, float)):
                data["speed"] = max(0.25, min(4.0, float(raw["speed"])))
            if raw.get("repeat") in ("off", "one", "all"):
                data["repeat"] = raw["repeat"]
            if isinstance(raw.get("shuffle"), bool):
                data["shuffle"] = raw["shuffle"]
            fade = raw.get("fade_ms")
            if isinstance(fade, (int, float)) and not isinstance(fade, bool):
                data["fade_ms"] = int(max(0, min(MAX_FADE_MS, fade)))
            if raw.get("language") in ("ru", "en"):
                data["language"] = raw["language"]
            stream = raw.get("stream")
            if isinstance(stream, dict):
                if isinstance(stream.get("enabled"), bool):
                    data["stream"]["enabled"] = stream["enabled"]
                if isinstance(stream.get("lan"), bool):
                    data["stream"]["lan"] = stream["lan"]
                vol = stream.get("volume")
                if isinstance(vol, (int, float)) and not isinstance(vol, bool):
                    data["stream"]["volume"] = max(0.0, min(1.0, float(vol)))
                kbps = stream.get("bitrate")
                if kbps in (96, 128, 160, 192, 256, 320) and not isinstance(kbps, bool):
                    data["stream"]["bitrate"] = kbps
                port = stream.get("port")
                if isinstance(port, int) and not isinstance(port, bool) and 1024 <= port <= 65535:
                    data["stream"]["port"] = port
            app = raw.get("app")
            if isinstance(app, dict):
                for key, default in data["app"].items():
                    value = app.get(key)
                    if isinstance(default, bool) and isinstance(value, bool):
                        data["app"][key] = value
                    elif key == "output_device" and isinstance(value, str):
                        data["app"][key] = value[:300]
                    elif key == "ui_style":
                        data["app"][key] = normalize_style(value)
                    elif key == "glass_opacity" and isinstance(value, (int, float)) and not isinstance(value, bool):
                        data["app"][key] = max(0.35, min(0.95, float(value)))
                    elif key in STYLE_PARAMS and isinstance(value, (int, float)) and not isinstance(value, bool):
                        data["app"][key] = clamp_param(key, value)
            dirs = raw.get("last_dirs")
            if isinstance(dirs, dict):
                for kind in data["last_dirs"]:
                    if isinstance(dirs.get(kind), str):
                        data["last_dirs"][kind] = dirs[kind]
            sources = raw.get("queue_sources")
            if isinstance(sources, list):
                data["queue_sources"] = [x for x in sources if isinstance(x, str) and x][:500]
            if isinstance(raw.get("last_track"), str):
                data["last_track"] = raw["last_track"]
            pos = raw.get("last_position")
            if isinstance(pos, (int, float)) and not isinstance(pos, bool) and pos == pos:
                data["last_position"] = max(0.0, float(pos))
            for key in ("reverb", "echo"):
                candidate = raw.get(key)
                if isinstance(candidate, dict):
                    merged = dict(data[key])
                    for field, value in candidate.items():
                        if field in merged and isinstance(value, (bool, int, float)):
                            merged[field] = value
                    data[key] = merged
        except Exception:
            log.exception("Invalid settings content; using defaults")
            self.data = defaults
            return self.data
        self.data = data
        return data

    def save(self, data: dict[str, Any] | None = None) -> None:
        if data is not None:
            self.data = data
        try:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            fd, temp_name = tempfile.mkstemp(prefix="settings-", suffix=".json", dir=self.path.parent)
            try:
                with os.fdopen(fd, "w", encoding="utf-8") as handle:
                    json.dump(self.data, handle, ensure_ascii=False, indent=2)
                    handle.flush()
                    os.fsync(handle.fileno())
                os.replace(temp_name, self.path)
            finally:
                try:
                    os.unlink(temp_name)
                except OSError:
                    pass
        except OSError:
            log.warning("Cannot save settings to %s", self.path, exc_info=True)
