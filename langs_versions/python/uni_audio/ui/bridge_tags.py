"""Reads editable tag fields for the UI process (read-only, no backend round trip)."""

from __future__ import annotations

from pathlib import Path

from .. import tags


def read(path: str) -> dict[str, object]:
    values = tags.read_editable(path)
    values["filename"] = Path(path).stem
    values["ext"] = Path(path).suffix
    return values
