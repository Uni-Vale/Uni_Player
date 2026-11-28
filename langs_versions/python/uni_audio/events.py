"""Small thread-safe event objects shared by the audio engine and controller."""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any


@dataclass(slots=True, frozen=True)
class EngineEvent:
    """An event emitted by an audio/decoder thread.

    ``kind`` is one of ``loaded``, ``ready``, ``eof``, ``error``, ``device``
    or ``device_error``.  ``token`` identifies the load/seek operation that
    produced the event; stale events from a previous track/seek are ignored by
    the engine.
    """

    kind: str
    data: Any = None
    token: int = 0
