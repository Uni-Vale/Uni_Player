"""A small single-producer/single-consumer float32 ring buffer.

The audio callback is the most sensitive part of the player.  It must never
wait for the decoder and it must avoid allocations.  This ring buffer is
therefore implemented over one pre-allocated NumPy array, with a plain mutex
held only for the short memcpy-like slices (never during DSP).

A monotonically increasing *generation* lets the callback detect a seek/flush
that happened between its ``peek`` and ``discard`` calls and safely mute that
block instead of consuming data from the new stream.
"""

from __future__ import annotations

import threading

import numpy as np


class AudioRingBuffer:
    def __init__(self, capacity_frames: int, channels: int = 2) -> None:
        if capacity_frames <= 0 or channels <= 0:
            raise ValueError("capacity and channels must be positive")
        self._capacity = int(capacity_frames)
        self._channels = int(channels)
        self._buffer = np.zeros((self._capacity, self._channels), dtype=np.float32)
        self._read = 0
        self._write = 0
        self._available = 0
        self._generation = 0
        self._lock = threading.Lock()

    @property
    def channels(self) -> int:
        return self._channels

    @property
    def capacity_frames(self) -> int:
        return self._capacity

    @property
    def available(self) -> int:
        with self._lock:
            return self._available

    @property
    def free(self) -> int:
        with self._lock:
            return self._capacity - self._available

    @property
    def generation(self) -> int:
        with self._lock:
            return self._generation

    def clear(self) -> int:
        """Drop all buffered audio and invalidate in-flight peeks."""
        with self._lock:
            self._read = 0
            self._write = 0
            self._available = 0
            self._generation += 1
            return self._generation

    def write(self, frames: np.ndarray) -> int:
        """Copy interleaved frames into the ring.  Returns frames written."""
        if frames.ndim != 2 or frames.shape[1] != self._channels:
            raise ValueError("frames must have shape (n, channels)")
        count = frames.shape[0]
        if count == 0:
            return 0
        with self._lock:
            n = min(count, self._capacity - self._available)
            if n <= 0:
                return 0
            first = min(n, self._capacity - self._write)
            self._buffer[self._write : self._write + first] = frames[:first]
            rest = n - first
            if rest:
                self._buffer[:rest] = frames[first:n]
            self._write = (self._write + n) % self._capacity
            self._available += n
            return n

    def peek_into(self, destination: np.ndarray, count: int) -> tuple[int, int]:
        """Copy the next frames without consuming them.

        Returns ``(frames_copied, generation)``.  The generation must be passed
        to :meth:`discard` so a concurrent flush cannot corrupt playback.
        """
        if destination.ndim != 2 or destination.shape[1] != self._channels:
            raise ValueError("destination has the wrong shape")
        count = max(0, min(int(count), destination.shape[0]))
        with self._lock:
            n = min(count, self._available)
            if n:
                first = min(n, self._capacity - self._read)
                destination[:first] = self._buffer[self._read : self._read + first]
                rest = n - first
                if rest:
                    destination[first:n] = self._buffer[:rest]
            return n, self._generation

    def discard(self, count: int, expected_generation: int) -> bool:
        """Consume frames if the ring was not flushed since the peek."""
        count = max(0, int(count))
        if count == 0:
            return True
        with self._lock:
            if expected_generation != self._generation:
                return False
            n = min(count, self._available)
            self._read = (self._read + n) % self._capacity
            self._available -= n
            return n == count

    def read_into(self, destination: np.ndarray, count: int) -> int:
        """Convenience consume helper (not used by the realtime callback)."""
        n, generation = self.peek_into(destination, count)
        if n and not self.discard(n, generation):
            return 0
        return n

    def stats(self) -> tuple[int, int]:
        with self._lock:
            return self._available, self._capacity
