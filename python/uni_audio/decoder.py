"""Streaming audio decoder worker.

The decoder is the only thread that touches the PyAV container.  It streams
audio packets into a pre-allocated ring buffer, resamples to the active output
device's rate and asks the audio callback to do as little as possible.

Design notes
------------
* Video packets are never demuxed or decoded.  ``container.demux(audio_stream)``
  restricts demuxing to the chosen audio stream; embedded artwork is decoded
  separately via an explicitly marked attached-picture stream.
* A persistent thread handles load/seek commands, so track changes do not spawn
  one thread per file and shutdown is deterministic.
* Pre-buffering (a fraction of a second) prevents callbacks from starting on an
  almost empty ring; underruns are still handled gracefully.
"""

from __future__ import annotations

from .i18n import tr

import logging
import queue
import re
import threading
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import av
import numpy as np

from .events import EngineEvent
from .metadata import TrackInfo, read_track_info
from .ring_buffer import AudioRingBuffer

log = logging.getLogger(__name__)

_PREBUFFER_SECONDS = 0.30
_FULL_WAIT_SECONDS = 0.02
_IDLE_WAIT_SECONDS = 0.20
_CHUNK_RESERVE_FRAMES = 16384


@dataclass(slots=True)
class _Load:
    path: str
    sample_rate: int
    start: float = 0.0
    token: int = 0


@dataclass(slots=True)
class _Seek:
    position: float
    token: int = 0


@dataclass(slots=True)
class _Stop:
    pass


@dataclass(slots=True)
class _Release:
    """Close the open file and signal ``done`` (so it can be rewritten)."""

    done: threading.Event


class DecoderWorker(threading.Thread):
    def __init__(
        self,
        ring: AudioRingBuffer,
        events: "queue.SimpleQueue[EngineEvent]",
        sample_rate: int,
    ) -> None:
        super().__init__(name="audio-decoder", daemon=True)
        self.ring = ring
        self.events = events
        self.sample_rate = int(sample_rate)
        self._commands: "queue.SimpleQueue[Any]" = queue.SimpleQueue()
        self._wake = threading.Event()
        self._stop_event = threading.Event()

        self._container: av.container.InputContainer | None = None
        self._audio_stream: av.audio.stream.AudioStream | None = None
        self._resampler: av.AudioResampler | None = None
        self._packets = None
        self._current_path: str | None = None
        self._eof = False
        self._ready_sent = False
        self._eof_sent = False
        self._seek_target: float | None = None
        self._pending_start = 0.0
        self._prebuffer_frames = int(self.sample_rate * _PREBUFFER_SECONDS)
        self._token = 0

    # ------------------------------------------------------------------
    # Control API (called from the audio engine / controller thread)
    # ------------------------------------------------------------------
    @property
    def current_path(self) -> str | None:
        return self._current_path

    @property
    def eof(self) -> bool:
        return self._eof

    def request_load(self, path: str, sample_rate: int, start: float = 0.0, token: int = 0) -> None:
        self.sample_rate = int(sample_rate)
        self._prebuffer_frames = max(1, int(self.sample_rate * _PREBUFFER_SECONDS))
        self._commands.put(
            _Load(path=path, sample_rate=int(sample_rate), start=max(0.0, start), token=int(token))
        )
        self._wake.set()

    def request_seek(self, position: float, token: int = 0) -> None:
        self._commands.put(_Seek(position=max(0.0, float(position)), token=int(token)))
        self._wake.set()

    def request_stop(self) -> None:
        self._commands.put(_Stop())
        self._wake.set()

    def request_release(self) -> threading.Event:
        """Ask the worker to close the current file; the event is set when done."""
        done = threading.Event()
        self._commands.put(_Release(done))
        self._wake.set()
        return done

    def stop(self) -> None:
        self._stop_event.set()
        self._wake.set()
        self.request_stop()

    # ------------------------------------------------------------------
    # Thread body
    # ------------------------------------------------------------------
    def run(self) -> None:
        log.debug("Decoder worker started at %d Hz", self.sample_rate)
        try:
            while not self._stop_event.is_set():
                if self._container is None:
                    self._wait_for_command()
                    continue
                self._drain_commands()
                if self._container is None:
                    continue
                self._pump()
        except Exception:
            log.exception("Unhandled decoder error")
            self.events.put(EngineEvent("error", tr("Внутренняя ошибка декодера"), self._token))
        finally:
            self._close_stream()
            log.debug("Decoder worker stopped")

    # ------------------------------------------------------------------
    # Command processing
    # ------------------------------------------------------------------
    def _wait_for_command(self) -> None:
        try:
            command = self._commands.get(timeout=_IDLE_WAIT_SECONDS)
        except queue.Empty:
            return
        self._handle_command(command)

    def _drain_commands(self) -> None:
        while not self._stop_event.is_set():
            try:
                command = self._commands.get_nowait()
            except queue.Empty:
                return
            self._handle_command(command)
            if self._container is None:
                return

    def _handle_command(self, command: Any) -> None:
        if isinstance(command, _Load):
            self._load(command)
        elif isinstance(command, _Seek):
            if self._container is not None:
                try:
                    self._seek(command.position, command.token)
                except Exception as exc:
                    log.exception("Seek failed")
                    self._fail(tr("Не удалось перемотать: {error}", error=exc))
            else:
                self._pending_start = command.position
                self._token = command.token
        elif isinstance(command, _Stop):
            self._close_stream()
            self.ring.clear()
        elif isinstance(command, _Release):
            self._close_stream()
            self.ring.clear()
            command.done.set()

    # ------------------------------------------------------------------
    # Opening / seeking
    # ------------------------------------------------------------------
    def _load(self, cmd: _Load) -> None:
        self._close_stream()
        self.ring.clear()
        self._eof = False
        self._ready_sent = False
        self._eof_sent = False
        self._seek_target = None
        self._pending_start = max(0.0, cmd.start)
        self._token = cmd.token

        try:
            info = read_track_info(cmd.path, want_cover=True)
        except Exception as exc:
            log.warning("Cannot read media metadata for %s: %s", cmd.path, exc)
            info = None

        try:
            container = av.open(cmd.path)
            if not container.streams.audio:
                raise ValueError(tr("В файле нет аудиодорожки"))
            audio_stream = container.streams.audio[0]
            self._container = container
            self._audio_stream = audio_stream
            self._current_path = cmd.path
            self._packets = container.demux(audio_stream)
            self.sample_rate = int(cmd.sample_rate)
            self._prebuffer_frames = max(1, int(self.sample_rate * _PREBUFFER_SECONDS))
            self._resampler = av.AudioResampler(
                format="flt",
                layout="stereo",
                rate=self.sample_rate,
            )
            self._eof = False

            if self._pending_start > 0.001:
                self._seek(self._pending_start, self._token)
            else:
                self._seek_target = None

            if info is None:
                info = TrackInfo(
                    path=cmd.path,
                    title=Path(cmd.path).stem,
                    duration=0.0,
                )
            self.events.put(EngineEvent("loaded", info, self._token))
            log.info(
                "Decoding %s | %s %.1f kHz %d ch %s",
                Path(cmd.path).name,
                info.codec or "?",
                info.sample_rate / 1000 if info.sample_rate else 0,
                info.channels,
                info.container,
            )
        except Exception as exc:
            log.warning("Cannot open media %s: %s", cmd.path, exc)
            self._fail(_friendly_error(exc, cmd.path))

    def _seek(self, position: float, token: int | None = None) -> None:
        assert self._container is not None and self._audio_stream is not None
        position = max(0.0, float(position))
        if token is not None:
            self._token = int(token)
        self.ring.clear()
        self._eof = False
        self._eof_sent = False
        self._ready_sent = False
        self._seek_target = position
        self._pending_start = position
        try:
            self._container.seek(int(position * av.time_base), backward=True)
        except Exception:
            # Some streams reject a seek at the very beginning; seeking to 0
            # is equivalently achieved by reopening the demuxer.
            log.debug("Container seek failed; reopening", exc_info=True)
            self._reopen_for_seek(position)
            return
        self._packets = self._container.demux(self._audio_stream)
        self._resampler = av.AudioResampler(
            format="flt",
            layout="stereo",
            rate=self.sample_rate,
        )
        log.debug("Seek to %.3f s", position)

    def _reopen_for_seek(self, position: float) -> None:
        path = self._current_path
        if not path:
            return
        self._close_stream()
        self.request_load(path, self.sample_rate, position, token=self._token)

    # ------------------------------------------------------------------
    # Decoding pump
    # ------------------------------------------------------------------
    def _pump(self) -> None:
        if self._container is None:
            return

        if self._eof:
            if not self._ready_sent:
                self._ready_sent = True
                self.events.put(EngineEvent("ready", token=self._token))
            if not self._eof_sent:
                self._eof_sent = True
                self.events.put(EngineEvent("eof", token=self._token))
            self._wait_for_command()
            return

        if not self._ready_sent and self.ring.available >= self._prebuffer_frames:
            self._ready_sent = True
            self.events.put(EngineEvent("ready", token=self._token))

        # Keep at least one sizeable chunk of free space.  This is a cheap
        # backpressure mechanism and gives the callback time to catch up.
        if self.ring.free < _CHUNK_RESERVE_FRAMES:
            self._wake.wait(_FULL_WAIT_SECONDS)
            self._wake.clear()
            return

        try:
            packet = next(self._packets)
        except StopIteration:
            self._finish_stream()
            return
        except Exception as exc:
            # PyAV raises EOFError (a subclass of FFmpegError) at end of file.
            if _is_eof_error(exc):
                self._finish_stream()
                return
            log.warning("Demux error: %s", exc)
            self._fail(tr("Ошибка чтения файла: {error}", error=exc))
            return

        try:
            frames = packet.decode()
        except Exception as exc:
            if _is_eof_error(exc):
                self._finish_stream()
                return
            log.warning("Decode error: %s", exc)
            self._fail(tr("Ошибка декодирования: {error}", error=exc))
            return

        for frame in frames:
            if self._stop_event.is_set():
                return
            self._consume_frame(frame)
            if self._seek_target is not None or self.ring.free < _CHUNK_RESERVE_FRAMES:
                break

        if self._seek_target is None and self.ring.available >= self._prebuffer_frames and not self._ready_sent:
            self._ready_sent = True
            self.events.put(EngineEvent("ready", token=self._token))

    def _consume_frame(self, frame: av.AudioFrame) -> None:
        if self._resampler is None:
            return
        try:
            resampled = self._resampler.resample(frame)
        except Exception:
            log.debug("Resampler error on a frame", exc_info=True)
            return
        for out in resampled:
            self._push_resampled(out)

    def _push_resampled(self, frame: av.AudioFrame) -> None:
        try:
            samples = frame.to_ndarray()
        except Exception:
            log.debug("Could not convert resampled frame", exc_info=True)
            return
        if samples.size == 0:
            return
        if samples.ndim == 1:
            samples = samples.reshape(-1, 1)
        # Packed format 'flt' -> (1, samples * channels).  Planar formats are
        # also accepted defensively.
        if samples.shape[0] == 1 and samples.shape[1] % 2 == 0:
            samples = samples.reshape(-1, 2)
        elif samples.shape[0] == 2:
            samples = samples.T
        if samples.shape[1] != 2:
            samples = np.repeat(samples[:, :1], 2, axis=1)
        samples = np.ascontiguousarray(samples, dtype=np.float32)

        trim = 0
        if self._seek_target is not None:
            frame_time = _frame_time(frame)
            target = self._seek_target
            if frame_time is None:
                # No timestamp information; assume the demuxer's seek is
                # accurate enough and stop trimming.
                self._seek_target = None
            else:
                end_time = frame_time + samples.shape[0] / max(1, self.sample_rate)
                if end_time <= target + 1e-4:
                    return
                if frame_time < target:
                    trim = int(round((target - frame_time) * self.sample_rate))
                self._seek_target = None
        if trim:
            samples = samples[trim:]
        if samples.size == 0:
            return

        offset = 0
        total = samples.shape[0]
        while offset < total and not self._stop_event.is_set():
            written = self.ring.write(samples[offset:])
            if written <= 0:
                self._wake.wait(_FULL_WAIT_SECONDS)
                self._wake.clear()
                if self._seek_target is not None:
                    # A new seek interrupted our write; drop the rest.
                    return
                continue
            offset += written

    def _finish_stream(self) -> None:
        if self._resampler is not None:
            try:
                for frame in self._resampler.resample(None):
                    self._push_resampled(frame)
            except Exception:
                log.debug("Resampler flush failed", exc_info=True)
        self._eof = True
        if not self._ready_sent:
            self._ready_sent = True
            self.events.put(EngineEvent("ready", token=self._token))
        if not self._eof_sent:
            self._eof_sent = True
            self.events.put(EngineEvent("eof", token=self._token))

    def _fail(self, message: str) -> None:
        self._close_stream()
        self.ring.clear()
        self._eof = True
        self._ready_sent = True
        self._eof_sent = True
        self.events.put(EngineEvent("error", message, self._token))

    def _close_stream(self) -> None:
        self._packets = None
        self._resampler = None
        self._audio_stream = None
        if self._container is not None:
            try:
                self._container.close()
            except Exception:
                pass
        self._container = None
        self._current_path = None
        self._eof = True


def _frame_time(frame: av.AudioFrame) -> float | None:
    try:
        if frame.time is not None:
            return float(frame.time)
    except Exception:
        pass
    return None


def _is_eof_error(exc: BaseException) -> bool:
    if isinstance(exc, (StopIteration, EOFError)):
        return True
    text = str(exc).lower()
    return "end of file" in text or "eof" in text


def _base_name(path: str | None) -> str:
    # Split on both separators: a Windows path must work whatever OS formats it.
    return re.split(r"[\\/]", path)[-1] if path else ""


def _friendly_error(exc: BaseException, path: str | None = None) -> str:
    if isinstance(exc, FileNotFoundError) or getattr(exc, "errno", None) == 2:
        name = _base_name(path)
        return tr("Файл не найден: {name}", name=name) if name else tr("Файл не найден")
    if isinstance(exc, PermissionError):
        name = _base_name(path)
        return tr("Нет доступа к файлу: {name}", name=name) if name else tr("Нет доступа к файлу")
    text = str(exc) or exc.__class__.__name__
    lower = text.lower()
    if "no audio" in lower or "аудиодорож" in lower:
        return tr("В файле нет аудиодорожки")
    if "invalid" in lower or "decoder" in lower:
        return tr("Файл повреждён или формат не поддерживается")
    return tr("Не удалось открыть файл: {error}", error=text)

