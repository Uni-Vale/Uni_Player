"""Audio engine: device selection, streaming decoder and realtime callback.

Threading model
---------------
``AudioEngine`` (control thread)
    Player state and effect configuration.  The backend's Qt timer calls
    :meth:`poll` at ~20 Hz to fold decoder events into the state.

``DecoderWorker`` (audio-decoder)
    Demuxes/decodes only the selected audio stream, resamples to the active
    device rate and writes interleaved float32 frames into a ring buffer.

PortAudio callback thread
    Consumes the ring, performs cheap linear resampling for speed control,
    applies the effects chain, and writes to PortAudio's output buffer.  It
    never performs file I/O, allocates only when a block size changes, and
    never waits for the decoder.

``device-watcher``
    Watches the system default output device and reopens the stream (and the
    decoder at the new sample rate) when the user switches outputs.

The state lock is deliberately not taken in the realtime callback.  Player
switches are simple Python attribute assignments; the callback tolerates the
transient state during a seek by muting until the decoder has re-primed.
"""

from __future__ import annotations

from .i18n import tr

import logging
import queue
import threading
import time
from typing import Any

import numpy as np
import sounddevice as sd

from .constants import (
    DEFAULT_FADE_MS,
    DEFAULT_SPEED,
    DEFAULT_VOLUME,
    MAX_FADE_MS,
    STATUS_ENDED,
    STATUS_ERROR,
    STATUS_IDLE,
    STATUS_LOADING,
    STATUS_PAUSED,
    STATUS_PLAYING,
)
from .decoder import DecoderWorker
from .effects import DspChain
from .events import EngineEvent
from .limiter import LookaheadLimiter
from .metadata import TrackInfo
from .output_devices import (
    DefaultOutput,
    DefaultOutputMonitor,
    OutputDeviceInfo,
    _hostapi_rank,
    match_hint,
    normalize_name,
    query_output_devices,
    refresh_portaudio,
    select_candidates,
)
from .ring_buffer import AudioRingBuffer

log = logging.getLogger(__name__)

_RING_SECONDS = 2.2
_BLOCK_FRAMES = 1024
_DEVICE_CHECK_SECONDS = 1.8
_RETRY_SECONDS = 2.5
_MAX_SCRATCH_SPEED = 4.0

# Loudness meter for the cover animation (see ``_update_level``).
_LEVEL_SUBBLOCK = 256        # ~5 ms: short enough to catch a kick drum
_LEVEL_FAST_RELEASE = 0.08   # s, how quickly a transient dies away
_LEVEL_SLOW_TAU = 1.6        # s, the "average loudness" the transient is compared to


def _is_friendly_output(device: OutputDeviceInfo) -> bool:
    """Hide input-ish endpoints and unreadable driver names from the picker."""
    name = device.name.strip()
    low = name.casefold()
    if not name or name.endswith("()") or "@system32" in low or "hands-free" in low:
        return False
    if any(token in low for token in ("microphone", "микрофон", "line in", "stereo mix", "sound mapper",
                                       "звуковых устр", "первичный звуковой")):
        return False
    return True


class AudioEngine:
    def __init__(
        self,
        events: "queue.SimpleQueue[EngineEvent]",
        *,
        speed: float = DEFAULT_SPEED,
        volume: float = DEFAULT_VOLUME,
        reverb: dict[str, Any] | None = None,
        echo: dict[str, Any] | None = None,
        fade_ms: float = DEFAULT_FADE_MS,
    ) -> None:
        self.events = events
        self._incoming: "queue.SimpleQueue[EngineEvent]" = queue.SimpleQueue()
        self._stop = threading.Event()
        self._stream_lock = threading.RLock()
        self._state_lock = threading.RLock()

        self._ring = AudioRingBuffer(int(48000 * _RING_SECONDS), 2)
        self._speed = float(speed)
        self._volume = float(volume)
        self._gain_current = float(volume)
        self._phase = 0.0
        self._consumed_frames = 0
        self._base_position = 0.0
        self._sample_rate = 48000
        self._out_channels = 2
        self._fade_remaining = 0
        self._underruns = 0
        self._level = 0.0
        self._level_hold = 0.0
        self._level_fast = 0.0
        self._level_slow = 0.0
        self._xrun_flags = 0
        # Pause/resume fade: ``_gate`` is the linear fade progress (0 = silent,
        # 1 = full level).  The callback moves it towards 1 while playing and
        # towards 0 after a pause, so pausing is a short fade-out rather than a
        # click, and resuming is a fade-in.
        self._fade_seconds = max(0.0, min(MAX_FADE_MS, float(fade_ms))) / 1000.0
        self._gate = 0.0
        self._stop_pending = False
        self._stop_deadline = 0.0

        # Effect tail: after a pause the dry signal fades out but reverb/echo
        # keep ringing until their energy is gone.
        self._fx_smooth = True
        self._dsp_old: DspChain | None = None
        self._xfade_pos = 0
        self._fx_carry = False
        self._tail_enabled = False
        self._tail_active = False
        self._tail_quiet = 0
        self._tail_total = 0
        # Output selection: automatic (follow the system default) or manual.
        self._auto_output = True
        self._manual_key = ""
        self._output_lost: str | None = None
        self._force_check = False
        self._choices_cache: tuple[float, list[dict[str, str]]] = (0.0, [])

        self._status = STATUS_IDLE
        self._desired_play = False
        self._ready = False
        self._buffering = False
        self._eof = False
        self._failed = False
        self._current_path: str | None = None
        self._info: TrackInfo | None = None
        self._duration = 0.0
        self._device: dict[str, Any] | None = None
        self._default_output: DefaultOutput | None = None
        self._fallback_key: str | None = None
        self._fallback_retry_at = 0.0
        self._last_device_error: str | None = None

        self._generation = 0
        self._stream: sd.OutputStream | None = None
        self._decoder: DecoderWorker | None = None
        self._watcher: threading.Thread | None = None
        self._running = False

        self._dsp = DspChain(self._sample_rate, reverb, echo)
        self._limiter = LookaheadLimiter(self._sample_rate)
        # Optional ``tap(block, sample_rate)`` called from the audio callback.
        self._tap: Any = None

        # Pre-allocated callback scratch.  Never allocate in the hot path for
        # the usual fixed block size; _ensure_callback_buffers handles rare
        # devices with a larger callback.
        self._scratch = np.empty((_BLOCK_FRAMES * 4 + 8, 2), dtype=np.float32)
        self._mix = np.empty((_BLOCK_FRAMES, 2), dtype=np.float32)
        self._fx_in = np.empty((2, _BLOCK_FRAMES), dtype=np.float32)

    # ------------------------------------------------------------------
    # Lifecycle
    # ------------------------------------------------------------------
    def start(self) -> None:
        if self._running:
            return
        self._running = True
        self._stop.clear()

        with self._stream_lock:
            devices = query_output_devices()
            if not devices:
                refresh_portaudio()
                devices = query_output_devices()
            hint = self._current_default_output()
            self._default_output = hint
            candidates = select_candidates(devices, hint)
            if not candidates:
                self._emit_device_error(tr("Системное устройство вывода не найдено"))
            else:
                opened_info: OutputDeviceInfo | None = None
                for info in candidates:
                    if self._try_open_output(info, default_output=hint):
                        opened_info = info
                        break
                else:
                    self._set_device_unavailable(tr("Не удалось открыть устройство вывода"))
                if hint is not None and opened_info is not None:
                    if match_hint([opened_info], hint) is None:
                        self._fallback_key = hint.key
                        self._fallback_retry_at = time.monotonic() + 30.0

        self._decoder = DecoderWorker(self._ring, self._incoming, self._sample_rate)
        self._decoder.start()
        self._watcher = threading.Thread(target=self._watch_devices, name="device-watcher", daemon=True)
        self._watcher.start()

    def close(self) -> None:
        if not self._running:
            return
        self._running = False
        self._stop.set()
        watcher, self._watcher = self._watcher, None
        if watcher is not None and watcher.is_alive():
            watcher.join(timeout=2.0)
        decoder, self._decoder = self._decoder, None
        if decoder is not None:
            decoder.stop()
            decoder.join(timeout=2.0)
        with self._stream_lock:
            self._close_output()
        log.info("Audio engine stopped")

    # ------------------------------------------------------------------
    # Device management
    # ------------------------------------------------------------------
    @staticmethod
    def _current_default_output() -> DefaultOutput | None:
        monitor = DefaultOutputMonitor()
        try:
            return monitor.poll()
        finally:
            monitor.close()

    def _watch_devices(self) -> None:
        """Follow the real system default output, not a startup snapshot.

        The monitor returns a friendly name from Core Audio / PipeWire, while
        PortAudio keeps its own (often stale) device list.  A hint that is not
        represented in PortAudio triggers one device-list refresh; the stream
        is only reopened when the selected endpoint actually changed.
        """
        monitor = DefaultOutputMonitor()
        next_check = 0.0
        try:
            while not self._stop.is_set():
                if self._stop.wait(0.25):
                    break
                now = time.monotonic()
                if now < next_check and not self._force_check:
                    continue
                self._force_check = False
                next_check = now + _DEVICE_CHECK_SECONDS
                try:
                    hint = monitor.poll()
                    devices = query_output_devices()
                    if not self._auto_output:
                        self._watch_manual(devices, hint)
                        continue
                    if not devices:
                        self._emit_device_error(tr("Нет доступного устройства вывода"))
                        next_check = now + _RETRY_SECONDS
                        continue

                    hinted = match_hint(devices, hint)
                    with self._stream_lock:
                        current_sig = self._device.get("signature") if self._device else None
                        stream_ok = self._stream is not None and bool(self._stream.active)
                        current_present = current_sig is not None and any(
                            device.signature == current_sig for device in devices
                        )
                        same = current_sig is not None and hinted is not None and current_sig == hinted.signature
                    hint_changed = (
                        hint is not None
                        and (self._default_output is None or self._default_output.key != hint.key)
                    )
                    # If the intended default endpoint cannot be opened and a
                    # fallback output is playing, do not tear the fallback down
                    # every two seconds.  Retry only after a cooldown (or when
                    # the system default actually changes).
                    fallback_active = (
                        stream_ok
                        and current_present
                        and hint is not None
                        and hinted is not None
                        and self._fallback_key == hint.key
                        and current_sig != hinted.signature
                        and now < self._fallback_retry_at
                    )
                    if fallback_active:
                        continue

                    if hint is not None and hinted is None:
                        # PortAudio's cached endpoint list does not contain
                        # the new system default (typical after a bluetooth or
                        # HDMI endpoint appears).  Refreshing PortAudio while
                        # a stream is active is unsafe, so only keep the old
                        # stream while the default has not changed; otherwise
                        # _switch_device closes the stream and rebuilds the
                        # device list.
                        if stream_ok and not hint_changed:
                            continue
                        log.info(
                            "System default output %r is not in PortAudio's list; rebuilding devices",
                            hint.name,
                        )
                        self._switch_device(select_candidates(devices, hint), hint, refresh_first=True)
                        continue

                    if stream_ok and current_present and (hint is None or same):
                        if hint is not None:
                            with self._stream_lock:
                                if self._device is not None:
                                    self._device["default_key"] = hint.key
                                    self._device["default_name"] = hint.name
                        continue

                    candidates = select_candidates(devices, hint)
                    if not candidates:
                        self._emit_device_error(tr("Нет доступного устройства вывода"))
                        next_check = now + _RETRY_SECONDS
                        continue
                    self._switch_device(candidates, hint)
                except Exception:
                    log.exception("Device watcher error")
                    self._emit_device_error(tr("Ошибка наблюдения за аудиоустройством"))
                    next_check = now + _RETRY_SECONDS
        finally:
            monitor.close()

    # ------------------------------------------------------------------
    # Manual output selection
    # ------------------------------------------------------------------
    @staticmethod
    def device_key(device: OutputDeviceInfo) -> str:
        return f"{device.hostapi}|{device.name}"

    def output_choices(self) -> list[dict[str, str]]:
        """Outputs the user can pick from (one entry per physical name)."""
        now = time.monotonic()
        stamp, cached = self._choices_cache
        if cached and now - stamp < 2.0:
            return list(cached)
        try:
            devices = query_output_devices()
        except Exception:
            devices = []
        usable = [d for d in devices if d.max_output_channels > 0 and _is_friendly_output(d)]
        # Windows exposes every endpoint through several APIs; WASAPI matches
        # what the system's own volume panel lists.
        wasapi = [d for d in usable if "wasapi" in d.hostapi.lower()]
        if wasapi:
            usable = wasapi
        best: dict[str, OutputDeviceInfo] = {}
        for device in usable:
            name = normalize_name(device.name)
            known = best.get(name)
            if known is None or _hostapi_rank(device.hostapi) < _hostapi_rank(known.hostapi):
                best[name] = device
        result = [
            {"key": self.device_key(d), "name": d.name, "api": d.hostapi}
            for d in sorted(best.values(), key=lambda d: d.name.casefold())
        ]
        self._choices_cache = (now, result)
        return list(result)

    def set_output_mode(self, auto: bool, key: str = "") -> None:
        with self._state_lock:
            changed = bool(auto) != self._auto_output or (not auto and key != self._manual_key)
            self._auto_output = bool(auto)
            self._manual_key = str(key or "")
        if changed:
            self._output_lost = None
            self._incoming.put(EngineEvent("output_lost", None))
            self._force_check = True

    def set_tail(self, enabled: bool) -> None:
        self._tail_enabled = bool(enabled)

    def set_fx_carry(self, enabled: bool) -> None:
        self._fx_carry = bool(enabled)

    @property
    def output_lost(self) -> str | None:
        return self._output_lost

    def _lose_output(self, message: str) -> None:
        """Manual output vanished: pause, drop the stream and block playback."""
        with self._state_lock:
            self._desired_play = False
            if self._status in (STATUS_PLAYING, STATUS_LOADING):
                self._status = STATUS_PAUSED
        with self._stream_lock:
            self._close_output()
            self._device = None
            self._ready = False
            self._buffering = True
            if self._decoder is not None:
                self._decoder.request_stop()
        already = self._output_lost is not None
        self._output_lost = message
        self._emit_device(None)
        if not already:
            self._last_device_error = None
            self._emit_device_error(message)
            self._incoming.put(EngineEvent("output_lost", message))

    def _notify_blocked(self) -> None:
        self._last_device_error = None
        self._emit_device_error(self._output_lost or tr("Устройство вывода недоступно"))

    def _watch_manual(self, devices: list[OutputDeviceInfo], hint: DefaultOutput | None) -> None:
        key = self._manual_key
        if not key:
            # Nothing chosen yet: behave like auto until the user picks one.
            if self._stream is not None and bool(self._stream.active):
                return
            candidates = select_candidates(devices, hint)
            if candidates:
                self._switch_device(candidates, hint)
            return
        target = next((d for d in devices if self.device_key(d) == key), None)
        with self._stream_lock:
            current_sig = self._device.get("signature") if self._device else None
            stream_ok = self._stream is not None and bool(self._stream.active)
        if target is not None and stream_ok and current_sig == target.signature:
            if self._output_lost is not None:
                self._output_lost = None
                self._incoming.put(EngineEvent("output_lost", None))
            return
        if target is not None and stream_ok:
            # The user picked another device while the old one still works.
            self._switch_device([target])
            return
        # Stream died or the device left: rebuild PortAudio's list safely.
        with self._stream_lock:
            self._close_output()
        refresh_portaudio()
        fresh = query_output_devices()
        target = next((d for d in fresh if self.device_key(d) == key), None)
        if target is None:
            self._lose_output(tr("Выбранное устройство вывода недоступно"))
            return
        if self._output_lost is not None:
            self._output_lost = None
            self._incoming.put(EngineEvent("output_lost", None))
        with self._state_lock:
            self._desired_play = False        # come back paused after a loss
            if self._status in (STATUS_PLAYING, STATUS_LOADING):
                self._status = STATUS_PAUSED
        self._switch_device([target])

    def _switch_device(
        self,
        candidates: list[OutputDeviceInfo],
        hint: DefaultOutput | None = None,
        *,
        refresh_first: bool = False,
    ) -> None:
        with self._stream_lock:
            if self._stop.is_set():
                return
            position = self.position
            path = self._current_path
            desired = self._desired_play
            was_ready = self._ready
            old_rate = self._sample_rate
            was_active = self._stream is not None and bool(self._stream.active)

            self._buffering = True
            self._ready = False
            self._close_output()
            self._device = None
            if path:
                # The old rate's ring contents are unusable if the rate
                # changes.  A device switch is rare, so re-priming is the
                # safest option.
                self._generation += 1
                token = self._generation
                self._base_position = position
                self._consumed_frames = 0
                self._eof = False
                self._failed = False
                self._status = STATUS_LOADING if desired else STATUS_PAUSED
                self._fade_remaining = 0

            if refresh_first:
                # Safe now: the old stream is closed.  This is what makes a
                # just-connected bluetooth endpoint visible to PortAudio.
                refresh_portaudio()
                refreshed = select_candidates(query_output_devices(), hint)
                if refreshed:
                    candidates = refreshed

            opened = False
            opened_info: OutputDeviceInfo | None = None
            for info in candidates:
                if self._try_open_output(info, default_output=hint):
                    opened = True
                    opened_info = info
                    break

            if not opened:
                # The cached list may still contain the endpoint that just
                # disappeared.  Rebuild it once and try the fresh candidates.
                log.info("Opening output failed; refreshing PortAudio devices and retrying")
                refresh_portaudio()
                fresh = query_output_devices()
                for info in select_candidates(fresh, hint):
                    if self._try_open_output(info, default_output=hint):
                        opened = True
                        opened_info = info
                        break

            if not opened:
                self._buffering = True
                self._ready = False
                self._status = STATUS_ERROR if path else STATUS_IDLE
                # Stop filling memory while there is no sink.
                if self._decoder is not None:
                    self._decoder.request_stop()
                self._fallback_key = None
                self._fallback_retry_at = 0.0
                self._emit_device(None)
                self._emit_device_error(tr("Не удалось открыть устройство вывода"))
                return

            self._default_output = hint
            if hint is not None and opened_info is not None:
                if match_hint([opened_info], hint) is None:
                    # We are playing through a fallback.  Keep it stable for a
                    # while instead of retrying the unavailable endpoint every
                    # watcher tick.
                    self._fallback_key = hint.key
                    self._fallback_retry_at = time.monotonic() + 30.0
                    log.info(
                        "System default %r is unavailable; using fallback output %r",
                        hint.name,
                        opened_info.name,
                    )
                else:
                    self._fallback_key = None
                    self._fallback_retry_at = 0.0
            if path:
                new_rate = self._sample_rate
                if new_rate == old_rate and was_ready and was_active:
                    # Same sample rate: the already primed ring is still
                    # valid, so resume without asking the decoder to re-seek.
                    self._generation += 1
                    self._ready = True
                    self._buffering = False
                    self._status = STATUS_PLAYING if desired else STATUS_PAUSED
                    self._fade_remaining = int(self._sample_rate * 0.012)
                else:
                    assert self._decoder is not None
                    self._decoder.request_load(path, new_rate, position, token=token)
            else:
                self._status = STATUS_IDLE
                self._buffering = False

            self._dsp = DspChain(self._sample_rate, self._dsp.reverb, self._dsp.echo)

    def _try_open_output(
        self,
        info: OutputDeviceInfo,
        *,
        default_output: DefaultOutput | None = None,
    ) -> bool:
        """Try to open an output stream.  Must be called with _stream_lock.

        Returns ``False`` after trying the supported formats; the caller picks
        the next candidate and emits one consolidated error only if every
        endpoint failed.
        """
        channels = 2 if info.max_output_channels >= 2 else 1
        rates: list[int] = []
        for candidate in (info.default_samplerate, 48000, 44100):
            try:
                rate = int(round(float(candidate)))
            except (TypeError, ValueError):
                continue
            if 8000 <= rate <= 192000 and rate not in rates:
                rates.append(rate)
        if not rates:
            rates = [48000]

        last_error: Exception | None = None
        for rate in rates:
            try:
                sd.check_output_settings(
                    device=info.index,
                    samplerate=rate,
                    channels=channels,
                    dtype="float32",
                )
            except Exception as exc:
                last_error = exc
                continue
            for latency in ("low", None):
                stream: sd.OutputStream | None = None
                try:
                    # Built before the stream starts so the first callback
                    # already uses a limiter for this sample rate.
                    self._limiter = LookaheadLimiter(rate)
                    stream = sd.OutputStream(
                        device=info.index,
                        samplerate=rate,
                        channels=channels,
                        dtype="float32",
                        blocksize=_BLOCK_FRAMES,
                        latency=latency,
                        callback=self._audio_callback,
                    )
                    stream.start()
                    self._stream = stream
                    self._sample_rate = rate
                    self._out_channels = channels
                    self._device = {
                        "index": info.index,
                        "name": info.name,
                        "hostapi": info.hostapi,
                        "sample_rate": rate,
                        "channels": channels,
                        "signature": info.signature,
                        "default_key": (
                            default_output.key
                            if default_output is not None
                            else info.default_key
                        ),
                        "default_name": (
                            default_output.name
                            if default_output is not None
                            else ""
                        ),
                    }
                    self._last_device_error = None
                    log.info(
                        "Audio output: %s | %s | %d Hz | %d ch | latency=%s",
                        info.name,
                        info.hostapi,
                        rate,
                        channels,
                        latency or "default",
                    )
                    self._emit_device()
                    return True
                except Exception as exc:
                    last_error = exc
                    log.warning(
                        "Cannot open output %s at %d Hz / %d ch (latency=%s): %s",
                        info.name,
                        rate,
                        channels,
                        latency,
                        exc,
                    )
                    try:
                        if stream is not None:
                            stream.close()
                    except Exception:
                        pass
        log.warning("All output formats failed for %s: %s", info.name, last_error)
        return False

    def _close_output(self) -> None:
        stream, self._stream = self._stream, None
        if stream is None:
            return
        try:
            stream.stop(ignore_errors=True)
        except TypeError:
            try:
                stream.stop()
            except Exception:
                pass
        except Exception:
            pass
        try:
            stream.close(ignore_errors=True)
        except TypeError:
            try:
                stream.close()
            except Exception:
                pass
        except Exception:
            pass

    def _set_device_unavailable(self, message: str) -> None:
        self._device = None
        self._emit_device(None)
        self._emit_device_error(message)

    def _emit_device(self, data: dict[str, Any] | None = None) -> None:
        """Publish the active output descriptor (or ``None`` when unavailable)."""
        if data is None and self._device is not None:
            data = dict(self._device)
        if data:
            data.pop("signature", None)
        self._incoming.put(EngineEvent("device", data))

    def _emit_device_error(self, message: str) -> None:
        if message == self._last_device_error:
            return
        self._last_device_error = message
        log.warning("Audio device error: %s", message)
        self._incoming.put(EngineEvent("device_error", message))

    # ------------------------------------------------------------------
    # Transport control
    # ------------------------------------------------------------------
    def load(self, path: str, *, autoplay: bool = True, start: float = 0.0) -> None:
        if self._decoder is None:
            log.error("Audio engine is not running")
            return
        if self._output_lost is not None and autoplay:
            autoplay = False
            self._notify_blocked()
        with self._state_lock:
            self._generation += 1
            token = self._generation
            self._current_path = path
            self._info = None
            self._duration = 0.0
            self._status = STATUS_LOADING
            self._desired_play = bool(autoplay)
            self._ready = False
            self._buffering = True
            self._eof = False
            self._failed = False
            self._base_position = max(0.0, float(start))
            self._consumed_frames = 0
            self._phase = 0.0
            self._fade_remaining = 0
            self._gate = 0.0  # a new track fades in
            self._stop_pending = False
            self._level_slow = 0.0
            if not self._fx_carry:
                self._dsp = DspChain(self._sample_rate, self._dsp.reverb, self._dsp.echo)
            rate = self._sample_rate
        self._decoder.request_load(path, rate, max(0.0, start), token=token)
        log.info("Load request: %s (start=%.2fs)", path, start)

    def unload(self) -> None:
        with self._state_lock:
            self._generation += 1
            self._current_path = None
            self._info = None
            self._duration = 0.0
            self._status = STATUS_IDLE
            self._desired_play = False
            self._ready = False
            self._buffering = False
            self._eof = True
            self._failed = False
            self._base_position = 0.0
            self._consumed_frames = 0
        if self._decoder is not None:
            self._decoder.request_stop()
        self._ring.clear()

    def play(self) -> None:
        if self._output_lost is not None:
            self._notify_blocked()
            return
        with self._state_lock:
            if self._current_path is None:
                return
            if self._status == STATUS_ERROR:
                path = self._current_path
                # Reload after a decode/device error instead of remaining
                # stuck in the error state.
                self.load(path, autoplay=True, start=self._base_position)
                return
            if self._status == STATUS_ENDED or (self._eof and self._ring.available == 0):
                # Restart from the beginning; this mirrors a normal player.
                self._desired_play = True
                self._generation += 1
                token = self._generation
                self._base_position = 0.0
                self._consumed_frames = 0
                self._ready = False
                self._buffering = True
                self._eof = False
                self._failed = False
                self._status = STATUS_LOADING
                if self._decoder is not None:
                    self._decoder.request_seek(0.0, token)
                return
            self._desired_play = True
            self._stop_pending = False
            self._fade_remaining = int(self._sample_rate * 0.012)
            if self._ready and not self._buffering:
                self._status = STATUS_PLAYING

    def pause(self) -> None:
        with self._state_lock:
            self._desired_play = False
            if self._status in (STATUS_PLAYING, STATUS_LOADING):
                self._status = STATUS_PAUSED

    def toggle(self) -> None:
        with self._state_lock:
            playing = self._desired_play
        self.pause() if playing else self.play()

    def stop(self) -> None:
        """Fade out, then rewind to the start (paused)."""
        with self._state_lock:
            if self._current_path is None:
                return
            self._stop_pending = True
            self._stop_deadline = time.monotonic() + self._fade_seconds + 0.4
        self.pause()

    def release_file(self) -> tuple[str, float, bool] | None:
        """Fade out and close the decoder's handle on the current file.

        Used before the audio file itself is rewritten (new cover art): a file
        that is being read must not change underneath the decoder.  Returns a
        snapshot for :meth:`restore_file`, or ``None`` when nothing is loaded.
        Blocks (up to a couple of seconds), so call it off the control thread.
        """
        with self._state_lock:
            path = self._current_path
            decoder = self._decoder
            was_playing = self._desired_play
        if path is None or decoder is None:
            return None
        if was_playing:
            self.pause()
            deadline = time.monotonic() + self._fade_seconds + 0.25
            while self._gate > 0.0 and self._ready and time.monotonic() < deadline:
                time.sleep(0.01)
        with self._state_lock:
            if self._current_path != path:
                return None
            position = self.position
            self._generation += 1  # events of the old stream become stale
            self._ready = False
            self._buffering = True
            self._eof = False
            self._status = STATUS_PAUSED
        decoder.request_release().wait(2.0)
        return path, position, was_playing

    def restore_file(self, snapshot: tuple[str, float, bool]) -> None:
        """Reopen the file released by :meth:`release_file` at the same position."""
        path, position, was_playing = snapshot
        with self._state_lock:
            if self._current_path != path:
                return  # the user already moved on to another track
            autoplay = was_playing or self._desired_play
        self.load(path, autoplay=autoplay, start=position)

    def set_tap(self, tap: Any) -> None:
        """Install (or remove with ``None``) the broadcast tap."""
        self._tap = tap

    def set_fade_ms(self, value: float) -> None:
        with self._state_lock:
            self._fade_seconds = max(0.0, min(MAX_FADE_MS, float(value))) / 1000.0

    @property
    def fade_ms(self) -> int:
        return int(round(self._fade_seconds * 1000.0))

    def seek(self, position: float) -> None:
        with self._state_lock:
            if self._current_path is None or self._decoder is None:
                return
            duration = self._duration
            target = max(0.0, float(position))
            if duration > 0:
                target = min(target, duration)
            self._generation += 1
            token = self._generation
            self._base_position = target
            self._consumed_frames = 0
            self._phase = 0.0
            self._ready = False
            self._buffering = True
            self._eof = False
            self._failed = False
            if self._desired_play:
                self._status = STATUS_PLAYING
            else:
                self._status = STATUS_PAUSED
        self._decoder.request_seek(target, token)
        log.info("Seek to %.3fs", target)

    def set_speed(self, value: float) -> None:
        with self._state_lock:
            self._speed = float(max(0.25, min(4.0, value)))

    def set_volume(self, value: float) -> None:
        with self._state_lock:
            self._volume = float(max(0.0, min(1.0, value)))

    def set_fx_smooth(self, enabled: bool) -> None:
        self._fx_smooth = bool(enabled)

    def set_effects(self, reverb: dict[str, Any], echo: dict[str, Any]) -> None:
        chain = DspChain(self._sample_rate, reverb, echo)
        with self._state_lock:
            old = self._dsp
            if self._fx_smooth and old is not None and (old.enabled or chain.enabled):
                # Cross-fade old -> new chain: no click, reverb tail survives.
                self._xfade_pos = 0
                self._dsp_old = old
            else:
                self._dsp_old = None
            self._dsp = chain

    # ------------------------------------------------------------------
    # State access (control thread; safe for snapshot reads)
    # ------------------------------------------------------------------
    @property
    def ring(self) -> AudioRingBuffer:
        return self._ring

    @property
    def position(self) -> float:
        with self._state_lock:
            base = self._base_position
            consumed = self._consumed_frames
            rate = self._sample_rate
            duration = self._duration
            status = self._status
        if rate <= 0:
            return base
        pos = base + consumed / rate
        if duration > 0:
            pos = min(pos, duration)
        if status == STATUS_ENDED and duration > 0:
            pos = duration
        return max(0.0, pos)

    @property
    def duration(self) -> float:
        with self._state_lock:
            return self._duration

    @property
    def status(self) -> str:
        with self._state_lock:
            return self._status

    @property
    def current_path(self) -> str | None:
        with self._state_lock:
            return self._current_path

    @property
    def info(self) -> TrackInfo | None:
        with self._state_lock:
            return self._info

    @property
    def level(self) -> float:
        """0..1 "energy" of what is being played, for the cover animation.

        Not plain loudness: it measures how far the current short-term level is
        above the track's own recent average, so beats and other sudden changes
        stay visible even in a loud, compressed track.  The value is held at its
        maximum between two reads, so a short hit is not lost when the caller
        polls less often than the audio callback runs.
        """
        if not (self._desired_play and self._ready and not self._buffering and not self._failed):
            self._level = 0.0
            self._level_hold = 0.0
            return 0.0
        value = max(self._level, self._level_hold)
        self._level_hold = self._level
        return float(value)

    def snapshot_transport(self) -> dict[str, Any]:
        with self._state_lock:
            available, capacity = self._ring.stats()
            return {
                "status": self._status,
                "position": round(self.position, 3),
                "duration": round(self._duration, 3),
                "speed": round(self._speed, 4),
                "volume": round(self._volume, 4),
                "buffering": self._buffering,
                "buffer_seconds": round(available / max(1, self._sample_rate), 3),
                "buffer_capacity": round(capacity / max(1, self._sample_rate), 3),
                "device": dict(self._device) if self._device else None,
                "underruns": self._underruns,
                "xruns": self._xrun_flags,
                "desired_play": self._desired_play,
            }

    # ------------------------------------------------------------------
    # Event pump (backend Qt timer)
    # ------------------------------------------------------------------
    def poll(self) -> list[EngineEvent]:
        """Fold decoder/device events into player state.

        Returns events that the controller should react to (track loaded,
        ready, EOF, errors, device changes, ended).
        """
        output: list[EngineEvent] = []
        while True:
            try:
                event = self._incoming.get_nowait()
            except queue.Empty:
                break
            if event.kind in ("loaded", "ready", "eof", "error") and event.token != self._generation:
                log.debug("Ignoring stale decoder event %s token=%s", event.kind, event.token)
                continue
            if event.kind == "loaded":
                info = event.data
                with self._state_lock:
                    self._info = info
                    self._duration = float(getattr(info, "duration", 0.0) or 0.0)
                output.append(event)
            elif event.kind == "ready":
                with self._state_lock:
                    if event.token == self._generation:
                        self._ready = True
                        self._buffering = False
                        self._failed = False
                        self._status = STATUS_PLAYING if self._desired_play else STATUS_PAUSED
                        self._fade_remaining = int(self._sample_rate * 0.012)
                output.append(event)
            elif event.kind == "eof":
                with self._state_lock:
                    self._eof = True
                output.append(event)
            elif event.kind == "error":
                with self._state_lock:
                    self._failed = True
                    self._ready = False
                    self._buffering = False
                    self._desired_play = False
                    self._status = STATUS_ERROR
                output.append(event)
            elif event.kind in ("device", "device_error"):
                output.append(event)
            else:
                output.append(event)
        if self._stop_pending:
            # Stop = fade out first, then rewind.  The callback owns the fade;
            # wait until it reached silence (or give up after a deadline, e.g.
            # when there is no output device).
            if self._desired_play:
                self._stop_pending = False
            elif self._gate <= 0.0 or not self._ready or time.monotonic() >= self._stop_deadline:
                self._stop_pending = False
                self.seek(0.0)
        if self._maybe_finish():
            output.append(EngineEvent("ended", token=self._generation))
        return output

    def _maybe_finish(self) -> bool:
        with self._state_lock:
            if (
                self._eof
                and self._ready
                and self._desired_play
                and not self._buffering
                and self._ring.available <= 1
                and self._status == STATUS_PLAYING
            ):
                self._status = STATUS_ENDED
                self._ready = False
                self._desired_play = False
                self._fade_remaining = 0
                log.info("Track ended: %s", self._current_path)
                return True
        return False

    # ------------------------------------------------------------------
    # Realtime callback
    # ------------------------------------------------------------------
    def _ensure_callback_buffers(self, frames: int) -> None:
        required = max(int(frames * _MAX_SCRATCH_SPEED) + 8, frames + 8)
        if self._scratch.shape[0] < required:
            self._scratch = np.empty((required, 2), dtype=np.float32)
        if self._mix.shape[0] < frames:
            self._mix = np.empty((frames, 2), dtype=np.float32)
        if self._fx_in.shape[1] < frames:
            self._fx_in = np.empty((2, frames), dtype=np.float32)

    def _silence(self, outdata: np.ndarray) -> None:
        outdata.fill(0)
        limiter = self._limiter
        if limiter.primed:
            # Audio still held in the look-ahead delay belongs to a stream that
            # is no longer playing; drop it so it cannot leak into the next one.
            limiter.reset()

    def _update_level(self, block: np.ndarray, frames: int) -> None:
        """Update the cover-animation meter from one pre-volume block.

        The meter answers "how much louder than usual is it right now?":

        * ``fast`` follows the loudest ~5 ms slice of the block (instant attack,
          80 ms release), which catches drum hits that a whole-block RMS dilutes;
        * ``slow`` is the track's own average loudness over a couple of seconds;
        * the level is mostly their ratio in dB, plus a small share of absolute
          loudness so a quiet passage still looks quieter than a loud one.

        Because it is relative, a loud master no longer pins the meter at 1.0:
        steady loudness sits low and every beat or sudden change rises above it.
        """
        sq = np.einsum("ij,ij->i", block, block)  # per-frame energy summed over channels
        total = float(sq.sum())
        channels = max(1, block.shape[1])
        rms = (total / (frames * channels)) ** 0.5
        edges = np.arange(0, frames, _LEVEL_SUBBLOCK)
        sums = np.add.reduceat(sq, edges)
        counts = np.diff(np.append(edges, frames)) * channels
        # Ignore a tiny trailing slice: a handful of samples is not a reliable RMS.
        if sums.size > 1 and counts[-1] < _LEVEL_SUBBLOCK // 2:
            sums, counts = sums[:-1], counts[:-1]
        peak_rms = float(np.sqrt((sums / counts).max()))

        dt = frames / max(1, self._sample_rate)
        fast = self._level_fast
        if peak_rms >= fast:
            fast = peak_rms
        else:
            fast = peak_rms + (fast - peak_rms) * float(np.exp(-dt / _LEVEL_FAST_RELEASE))
        slow = self._level_slow
        if slow <= 0.0:
            slow = max(rms, 1e-4)  # seed with the first block: no start-up burst
        else:
            slow += (rms - slow) * (1.0 - float(np.exp(-dt / _LEVEL_SLOW_TAU)))
        self._level_fast = fast
        self._level_slow = slow

        floor = 1e-4
        fast_db = 20.0 * np.log10(max(fast, floor))
        slow_db = 20.0 * np.log10(max(slow, floor))
        # +0..+7 dB over the average maps onto the animation range; a
        # slice that is only a little louder than usual already shows.
        dynamic = min(1.0, max(0.0, (fast_db - slow_db + 0.5) / 7.0))
        absolute = min(1.0, max(0.0, (fast_db + 50.0) / 44.0))
        instant = (0.22 * absolute + 0.78 * dynamic) * min(1.0, absolute * 4.0)

        prev = self._level
        level = prev + (instant - prev) * (0.9 if instant > prev else 0.25)
        self._level = level
        if level > self._level_hold:
            self._level_hold = level

    def _audio_callback(self, outdata: np.ndarray, frames: int, time_info: Any, status: Any) -> None:
        try:
            if status:
                self._xrun_flags += 1
            playable = self._ready and not self._buffering and not self._failed
            desired = self._desired_play
            if not playable or (not desired and self._gate <= 0.0):
                if not desired:
                    self._gate = 0.0
                if ((not desired and self._tail_enabled) or (not playable and self._fx_carry)) \
                        and self._tail_step(outdata, frames):
                    return
                self._silence(outdata)
                return
            if desired:
                self._tail_active = True
                self._tail_quiet = 0
                self._tail_total = 0

            self._ensure_callback_buffers(frames)
            mix = self._mix[:frames]
            mix.fill(0.0)

            speed = max(0.25, min(_MAX_SCRATCH_SPEED, float(self._speed)))
            unity = abs(speed - 1.0) < 1e-6
            # At normal speed the samples are copied untouched.  A leftover
            # fractional phase from an earlier speed change must not survive:
            # interpolating at a fixed fraction acts as a low-pass filter and
            # would dull the treble for the rest of the track.
            phase = 0.0 if unity else self._phase
            available = self._ring.available
            if available <= 0:
                self._silence(outdata)
                self._underruns += 1
                return

            # How many output samples can be safely interpolated from what is
            # currently buffered?  At normal buffer levels m == frames.  Near
            # EOF (or a transient underrun) this drains the remaining samples
            # instead of stalling forever one frame short of a full block.
            required = int(phase + (frames - 1) * speed) + 2
            n = frames
            if available < required:
                n = int((available - 1 - phase) / speed) + 1
                n = max(0, min(frames, n))
                self._underruns += 1
            if n <= 0:
                self._silence(outdata)
                return
            if n < frames:
                mix.fill(0.0)

            copied, generation = self._ring.peek_into(self._scratch, min(required, available))
            if copied <= 0:
                self._silence(outdata)
                self._underruns += 1
                return

            src = self._scratch[:copied]
            if unity:
                mix[:n] = src[:n]
            else:
                positions = phase + np.arange(n, dtype=np.float32) * speed
                idx = positions.astype(np.int32)
                np.clip(idx, 0, copied - 1, out=idx)
                frac = positions - idx
                next_idx = np.minimum(idx + 1, copied - 1)
                # Linear interpolation in C loops; this is cheap and avoids
                # per-sample Python work.  A short block is ~1k frames at 47 Hz.
                for channel in range(2):
                    a = src[idx, channel]
                    b = src[next_idx, channel]
                    mix[:n, channel] = a + (b - a) * frac

            consumed = min(copied, int(phase + n * speed))
            if consumed <= 0 or not self._ring.discard(consumed, generation):
                self._silence(outdata)
                return
            self._consumed_frames += consumed
            self._phase = phase + n * speed - consumed

            # Short fade-in after seek/device changes.
            fade = self._fade_remaining
            if fade > 0:
                k = min(frames, fade)
                if k > 0:
                    mix[:k] *= np.linspace(0.0, 1.0, k, endpoint=False, dtype=np.float32)[:, None]
                    self._fade_remaining = fade - k

            # Loudness/energy meter for the cover animation (pre-volume, so the
            # artwork follows the music rather than the volume slider).
            try:
                self._update_level(mix[:n], n)
            except Exception:
                self._level = 0.0

            chain = self._dsp
            dsp_on = (chain is not None and chain.enabled) or self._dsp_old is not None
            # With the effect tail on, the gate fades the *dry* signal before
            # the effects so reverb/echo ring out instead of being cut.
            gate_first = dsp_on and (self._tail_enabled or self._fx_carry)
            if gate_first:
                self._apply_gate(mix, frames, desired)
            if dsp_on:
                self._run_dsp(chain, mix, frames)
            if not gate_first:
                # Pause / resume fade after the effects, so a reverb tail is
                # faded out together with the dry signal.
                self._apply_gate(mix, frames, desired)

            self._finish_block(mix, frames, outdata)
        except BaseException:
            # The PortAudio callback must never propagate an exception.
            log.exception("Audio callback failure")
            try:
                outdata.fill(0)
            except Exception:
                pass

    def _run_dsp(self, chain: DspChain | None, mix: np.ndarray, frames: int) -> None:
        old = self._dsp_old
        if old is not None:
            dry = mix.copy()
            out_old = dry.copy()
            self._run_chain(old, out_old, frames)
            out_new = dry
            if chain is not None:
                self._run_chain(chain, out_new, frames)
            total = max(1, int(0.15 * self._sample_rate))
            pos = self._xfade_pos
            t = np.clip((pos + np.arange(1, frames + 1, dtype=np.float64)) / total, 0.0, 1.0)
            t = (t * t * (3.0 - 2.0 * t)).astype(np.float32)[:, None]
            np.copyto(mix, out_old * (1.0 - t) + out_new * t)
            self._xfade_pos = pos + frames
            if self._xfade_pos >= total:
                self._dsp_old = None
            return
        if chain is not None:
            self._run_chain(chain, mix, frames)

    def _run_chain(self, chain: DspChain, mix: np.ndarray, frames: int) -> None:
        if not chain.enabled:
            return
        fx_view = self._fx_in[:, :frames]
        # Pedalboard expects a contiguous channel-first block.  The common
        # case (fixed PortAudio block size) is a zero-copy view; unusual
        # block sizes take one small copy.
        fx = fx_view if fx_view.flags.c_contiguous else np.ascontiguousarray(fx_view)
        np.copyto(fx, mix.T)
        processed = chain.process(fx)
        if isinstance(processed, np.ndarray):
            if processed.shape == (2, frames):
                np.copyto(mix, processed.T)
            elif processed.shape == (frames, 2):
                np.copyto(mix, processed)

    def _apply_gate(self, mix: np.ndarray, frames: int, desired: bool) -> None:
        gate = self._gate
        goal = 1.0 if desired else 0.0
        if gate == goal:
            return
        fade_frames = int(self._fade_seconds * self._sample_rate)
        if fade_frames <= 0:
            gate = goal
        else:
            step = (1.0 if goal > gate else -1.0) / fade_frames
            ramp = np.clip(gate + step * np.arange(1, frames + 1, dtype=np.float64), 0.0, 1.0)
            shaped = (ramp * ramp * (3.0 - 2.0 * ramp)).astype(np.float32)  # smoothstep
            mix *= shaped[:, None]
            gate = float(ramp[-1])
        self._gate = gate
        if fade_frames <= 0 and goal == 0.0:
            mix.fill(0.0)

    def _tail_step(self, outdata: np.ndarray, frames: int) -> bool:
        """Feed silence through the effects while their tail is audible."""
        chain = self._dsp
        if not (self._tail_active and chain is not None
                and (chain.enabled or self._dsp_old is not None)):
            return False
        self._ensure_callback_buffers(frames)
        mix = self._mix[:frames]
        mix.fill(0.0)
        self._run_dsp(chain, mix, frames)
        peak = float(np.max(np.abs(mix))) if frames else 0.0
        rate = max(1, self._sample_rate)
        self._tail_total += frames
        self._tail_quiet = self._tail_quiet + frames if peak < 1e-4 else 0
        if self._tail_quiet > 0.35 * rate or self._tail_total > 25 * rate:
            self._tail_active = False
            chain.reset()
        self._finish_block(mix, frames, outdata)
        return True

    def _finish_block(self, mix: np.ndarray, frames: int, outdata: np.ndarray) -> None:
        # Broadcast tap: the same audio the device plays, but at unity
        # volume (the stream has its own volume control).
        tap = self._tap
        if tap is not None:
            try:
                tap(mix, self._sample_rate)
            except Exception:
                log.debug("stream tap failed", exc_info=True)

        # Smooth device-volume changes over the block.  Applied after the
        # effects (which are linear) so the tap above sees a volume-free signal.
        target = float(self._volume)
        current = self._gain_current
        if abs(target - current) > 1e-5:
            gains = np.linspace(current, target, frames, endpoint=False, dtype=np.float32)
            mix *= gains[:, None]
            self._gain_current = target
        elif target != 1.0:
            mix *= np.float32(target)

        # Anti-clipping: look-ahead limiter instead of a hard clip, so
        # over-0 dBFS peaks (loud masters, effects) are turned down
        # smoothly instead of being flattened into distortion.
        limited = self._limiter.process(mix)
        np.clip(limited, -1.0, 1.0, out=limited)  # safety net only

        channels = outdata.shape[1]
        if channels == 1:
            outdata[:, 0] = limited[:, 0] * 0.5 + limited[:, 1] * 0.5
        elif channels == 2:
            outdata[:] = limited
        else:
            outdata.fill(0)
            outdata[:, :2] = limited
