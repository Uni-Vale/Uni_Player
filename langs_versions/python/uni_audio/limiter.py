"""Look-ahead peak limiter (anti-clipping).

Why it exists
-------------
Loud masters often decode to samples above 0 dBFS (lossy codecs overshoot) and
the reverb/echo chain adds energy on top.  A hard ``np.clip`` flattens those
peaks, which is audible as a rough "farting" distortion and also saturates the
loudness meter that drives the cover animation.  This limiter instead turns the
gain down *smoothly before* each peak arrives, so nothing ever reaches the
ceiling abruptly.

How it works (all vectorised; no per-sample Python loop)
--------------------------------------------------------
1. ``g[n] = min(1, ceiling / max_channels |x[n]|)`` - the gain each sample
   would need on its own.
2. A trailing minimum over ``S`` samples spreads every required reduction over
   the look-ahead window, and two cascaded trailing box means (a triangular
   kernel, ``L1 + L2 - 1 = S``) turn it into a smooth, curved ramp that reaches
   the required gain exactly on the peak sample.  The audio is delayed by
   ``S - 1`` samples so the ramp can start before the peak.  For every sample
   ``j`` the final gain is ``<= g[j]``, so the output can never exceed the
   ceiling.  The curved (rather than straight-line) ramp avoids the kink that
   would add harmonics to low frequencies.
3. An exponential release is added with a closed-form recursion
   ``e[n] = max(r[n], a * e[n-1])`` evaluated through a running maximum, so the
   gain recovers gradually instead of pumping.

When the signal stays below the ceiling the block only passes through the delay
line (a couple of array copies).
"""

from __future__ import annotations

import numpy as np
from numpy.lib.stride_tricks import sliding_window_view

# The limiter exists only to catch samples that would exceed full scale (lossy
# decoders overshoot, effects add energy).  The ceiling therefore sits right at
# full scale: material that stays in range - which is nearly all loud masters
# at normal volume - passes through bit-exact and is never touched.  A lower
# ceiling would make the limiter work on every loud beat and audibly colour
# the sound.
DEFAULT_CEILING = 0.99
DEFAULT_LOOKAHEAD_MS = 6.0   # total attack ramp; long enough not to distort bass
DEFAULT_RELEASE_MS = 150.0   # slow recovery: no pumping

_MAX_CHUNK = 8192  # keeps a**-k well inside float64 for any release time


class LookaheadLimiter:
    def __init__(
        self,
        sample_rate: int,
        channels: int = 2,
        *,
        ceiling: float = DEFAULT_CEILING,
        lookahead_ms: float = DEFAULT_LOOKAHEAD_MS,
        release_ms: float = DEFAULT_RELEASE_MS,
    ) -> None:
        self.sample_rate = int(sample_rate)
        self.channels = int(channels)
        self.ceiling = float(ceiling)
        self._look = max(8, int(round(self.sample_rate * lookahead_ms / 1000.0)))
        self._box1 = (self._look + 1) // 2
        self._box2 = self._look + 1 - self._box1
        self._release = float(np.exp(-1.0 / max(1.0, release_ms * 1e-3 * self.sample_rate)))
        self.primed = False
        self.reset()

    # ------------------------------------------------------------------
    @property
    def latency(self) -> int:
        """Delay in samples added to the signal."""
        return self._look - 1

    @property
    def reducing(self) -> bool:
        """True while any gain reduction is still pending or recovering."""
        return self._active

    def reset(self) -> None:
        keep = self._look - 1
        self._delay = np.zeros((keep, self.channels), dtype=np.float32)
        self._g_hist = np.ones(keep, dtype=np.float64)
        self._m_hist = np.ones(self._box1 - 1, dtype=np.float64)
        self._b_hist = np.ones(self._box2 - 1, dtype=np.float64)
        self._env = 0.0
        self._active = False
        self.primed = False

    # ------------------------------------------------------------------
    def process(self, block: np.ndarray) -> np.ndarray:
        """Limit ``block`` (frames, channels) and return the delayed result.

        The output has the same number of frames as the input and lags it by
        :attr:`latency` samples.
        """
        n = int(block.shape[0])
        if n == 0:
            return block
        if n > _MAX_CHUNK:
            parts = [self.process(block[i : i + _MAX_CHUNK]) for i in range(0, n, _MAX_CHUNK)]
            return np.concatenate(parts, axis=0)

        self.primed = True
        look = self._look
        keep = look - 1

        peak = np.abs(block).max(axis=1).astype(np.float64)
        top = float(peak.max())
        if not np.isfinite(top):
            block = np.nan_to_num(block, nan=0.0, posinf=self.ceiling, neginf=-self.ceiling)
            peak = np.abs(block).max(axis=1).astype(np.float64)
            top = float(peak.max())

        joined = np.concatenate([self._delay, block], axis=0)
        out = joined[:n]
        self._delay = joined[n:].copy()

        if top <= self.ceiling and not self._active:
            return out  # idle fast path: history is all ones already

        need = np.where(peak > self.ceiling, self.ceiling / np.maximum(peak, 1e-12), 1.0)
        g_full = np.concatenate([self._g_hist, need])
        trailing_min = sliding_window_view(g_full, look).min(axis=1)  # (n,)
        m_full = np.concatenate([self._m_hist, trailing_min])
        b1 = _trailing_mean(m_full, self._box1)  # (n,)
        b_full = np.concatenate([self._b_hist, b1])
        smooth = _trailing_mean(b_full, self._box2)  # (n,) triangular-smoothed gain

        reduction = 1.0 - smooth
        a = self._release
        k = np.arange(n, dtype=np.float64)
        decay = a**k
        running = np.maximum.accumulate(reduction / decay)
        env = decay * np.maximum(running, self._env * a)
        gain = (1.0 - env).astype(np.float32)

        self._g_hist = g_full[-keep:].copy()
        self._m_hist = m_full[len(m_full) - (self._box1 - 1) :].copy()
        self._b_hist = b_full[len(b_full) - (self._box2 - 1) :].copy()
        self._env = float(env[-1])
        self._active = bool(
            self._env > 1e-4
            or self._g_hist.min() < 1.0
            or self._m_hist.min() < 1.0
            or self._b_hist.min() < 1.0 - 1e-9
        )
        if not self._active:
            self._env = 0.0
        return out * gain[:, None]

    def flush(self) -> np.ndarray:
        """Return the samples still held in the look-ahead delay line."""
        tail = self.process(np.zeros((self._look - 1, self.channels), dtype=np.float32))
        self.reset()
        return tail


def _trailing_mean(values: np.ndarray, window: int) -> np.ndarray:
    """Mean of each ``window`` consecutive values (output has ``len - window + 1``)."""
    csum = np.concatenate([[0.0], np.cumsum(values)])
    return (csum[window:] - csum[:-window]) / window
