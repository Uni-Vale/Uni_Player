"""DSP effect chain built on ``pedalboard``.

Effects are created on the control thread and swapped as a single immutable
object into the audio callback.  Pedalboard's plugin objects are stateful and
must not be reconfigured while they are being processed, so a parameter change
creates a new chain; the old chain is garbage-collected after the callback has
finished using it.
"""

from __future__ import annotations

import logging
from typing import Any

import numpy as np

log = logging.getLogger(__name__)

try:
    from pedalboard import Chain, Delay, Reverb
except Exception:  # pragma: no cover - only relevant on a broken install
    Chain = None  # type: ignore
    Delay = None  # type: ignore
    Reverb = None  # type: ignore


class DspChain:
    """A reversible stream of reverb/echo plugins.

    ``audio`` is passed as a channels-first ``(channels, samples)`` float32
    array, which is the layout pedalboard prefers.
    """

    def __init__(
        self,
        sample_rate: int,
        reverb: dict[str, Any] | None,
        echo: dict[str, Any] | None,
    ) -> None:
        self.sample_rate = int(sample_rate)
        self.reverb = dict(reverb or {})
        self.echo = dict(echo or {})
        self._enabled = False
        self._chain: Any = None
        self._plugins: list[str] = []

        if Chain is None:
            return

        plugins = []
        # Delay before reverb resembles a small send-style echo/room chain.
        if self.echo.get("enabled"):
            try:
                plugins.append(
                    Delay(
                        delay_seconds=float(self.echo.get("delay_seconds", 0.28)),
                        feedback=float(self.echo.get("feedback", 0.3)),
                        mix=float(self.echo.get("mix", 0.22)),
                    )
                )
                self._plugins.append("echo")
            except Exception:
                log.exception("Could not create echo effect")
        if self.reverb.get("enabled"):
            try:
                plugins.append(
                    Reverb(
                        room_size=float(self.reverb.get("room_size", 0.58)),
                        damping=float(self.reverb.get("damping", 0.45)),
                        wet_level=float(self.reverb.get("wet_level", 0.22)),
                        dry_level=float(self.reverb.get("dry_level", 0.8)),
                        width=float(self.reverb.get("width", 1.0)),
                    )
                )
                self._plugins.append("reverb")
            except Exception:
                log.exception("Could not create reverb effect")

        if plugins:
            try:
                self._chain = Chain(plugins)
                self._enabled = True
            except Exception:
                log.exception("Could not create the effects chain")
                self._chain = None
                self._enabled = False

    @property
    def enabled(self) -> bool:
        return self._enabled

    @property
    def plugin_names(self) -> tuple[str, ...]:
        return tuple(self._plugins)

    def process(self, audio: np.ndarray) -> np.ndarray:
        """Process one block.  Never called for disabled chains."""
        if not self._enabled or self._chain is None:
            return audio
        try:
            # Pedalboard may return a fresh array; ensure float32 and a sane
            # shape even for unusual host versions.
            # reset=False: the default (True) wipes reverb/delay state after
            # every call, which cut the tail off at each audio block.
            return self._chain.process(audio, self.sample_rate, reset=False)
        except Exception:
            log.exception("DSP processing failed; bypassing this block")
            return audio

    def reset(self) -> None:
        if self._chain is None:
            return
        try:
            self._chain.reset()
        except Exception:
            pass


class DspSettings:
    """Immutable-ish holder for the current effect settings (control thread)."""

    __slots__ = ("reverb", "echo")

    def __init__(self, reverb: dict[str, Any], echo: dict[str, Any]) -> None:
        self.reverb = dict(reverb)
        self.echo = dict(echo)

    @classmethod
    def defaults(cls) -> "DspSettings":
        from .protocol import initial_settings

        settings = initial_settings()
        return cls(settings["reverb"], settings["echo"])
