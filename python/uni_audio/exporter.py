"""Offline render of the current track with the current playback settings.

Mirrors the live signal path: varispeed (linear interpolation, so pitch follows
speed - the "slowed" sound), then the reverb/echo chain, then the same anti-clip
limiter the player uses.  Volume is not baked in.  The file is decoded and
encoded in chunks, so memory stays bounded for long tracks, and the effect tail
is rendered after the last sample.  The track's current cover (custom, embedded
or folder art; nothing when it was removed) is embedded into the result.
"""

from __future__ import annotations

from .i18n import tr

import logging
import math
import os
import threading
from pathlib import Path
from typing import Any, Callable

import av
import numpy as np

from . import covers
from .effects import DspChain
from .limiter import LookaheadLimiter

log = logging.getLogger(__name__)

EXPORT_FORMATS = {
    ".mp3": ("libmp3lame", {"bit_rate": 320_000}),
    ".flac": ("flac", {}),
    ".wav": ("pcm_s16le", {}),
}

_CHUNK_SECONDS = 2.0


class ExportCancelled(Exception):
    pass


def suggested_suffix(speed: float, reverb: dict[str, Any], echo: dict[str, Any]) -> str:
    """Human label such as ``slowed + reverb`` for the current settings."""
    parts: list[str] = []
    if speed < 0.995:
        parts.append("slowed")
    elif speed > 1.005:
        parts.append("sped up")
    if reverb.get("enabled"):
        parts.append("reverb")
    if echo.get("enabled"):
        parts.append("echo")
    return " + ".join(parts)


def _tail_seconds(reverb: dict[str, Any], echo: dict[str, Any]) -> float:
    tail = 0.0
    if reverb.get("enabled"):
        tail = max(tail, 1.5 + 4.0 * float(reverb.get("room_size", 0.5)))
    if echo.get("enabled"):
        feedback = min(0.95, max(0.05, float(echo.get("feedback", 0.3))))
        repeats = math.ceil(math.log(1e-3) / math.log(feedback))
        tail = max(tail, min(10.0, float(echo.get("delay_seconds", 0.28)) * repeats))
    return tail


class _VariSpeed:
    """Streaming linear-interpolation resampler with a carried phase."""

    def __init__(self, speed: float) -> None:
        self.speed = float(speed)
        self._buf = np.zeros((0, 2), dtype=np.float32)
        self._phase = 0.0

    def push(self, block: np.ndarray, final: bool = False) -> np.ndarray:
        if block.size:
            self._buf = np.concatenate([self._buf, block], axis=0)
        n_in = self._buf.shape[0]
        if n_in < 2:
            return np.zeros((0, 2), dtype=np.float32)
        count = int((n_in - 1 - self._phase) / self.speed) + 1
        if count <= 0:
            return np.zeros((0, 2), dtype=np.float32)
        positions = self._phase + np.arange(count, dtype=np.float64) * self.speed
        idx = positions.astype(np.int64)
        np.clip(idx, 0, n_in - 1, out=idx)
        frac = (positions - idx).astype(np.float32)[:, None]
        nxt = np.minimum(idx + 1, n_in - 1)
        out = self._buf[idx] + (self._buf[nxt] - self._buf[idx]) * frac
        consumed = min(n_in, int(self._phase + count * self.speed))
        self._phase = self._phase + count * self.speed - consumed
        self._buf = self._buf[consumed:]
        return out.astype(np.float32, copy=False)


def _decode_blocks(container: av.container.InputContainer, stream, rate: int):
    resampler = av.AudioResampler(format="flt", layout="stereo", rate=rate)

    def to_array(frames) -> np.ndarray | None:
        parts = []
        for frame in frames:
            arr = frame.to_ndarray()  # packed flt stereo -> (1, n*2)
            parts.append(arr.reshape(-1, 2))
        return np.concatenate(parts, axis=0) if parts else None

    for packet in container.demux(stream):
        for frame in packet.decode():
            arr = to_array(resampler.resample(frame))
            if arr is not None:
                yield arr
    arr = to_array(resampler.resample(None))
    if arr is not None:
        yield arr


def _temp_output(suffix: str) -> Path:
    import tempfile

    fd, name = tempfile.mkstemp(prefix="uni_audio_export_", suffix=suffix)
    os.close(fd)
    return Path(name)


def _publish(tmp: Path, dest: Path) -> None:
    import shutil

    try:
        shutil.copyfile(tmp, dest)
    except OSError as exc:
        code = getattr(exc, "winerror", None) or exc.errno
        raise OSError(
            tr("Не удалось записать {dest} ({reason}, код {code}). Выберите другую папку или запустите scripts/doctor.py",
               dest=dest, reason=exc.strerror or exc, code=code)
        ) from exc


def _embed_cover(source: str, rendered: Path) -> None:
    """Put the source track's current cover into the rendered file (best effort)."""
    try:
        found = covers.original_cover(source)
        if found is not None:
            covers.write_embedded(rendered, found[0])
    except Exception as exc:  # a missing cover must never fail the export
        log.warning("Could not embed the cover into the export: %s", exc)


def export_audio(
    source: str,
    destination: str,
    *,
    speed: float,
    reverb: dict[str, Any],
    echo: dict[str, Any],
    title_suffix: str = "",
    embed_cover: bool = True,
    progress: Callable[[float], None] | None = None,
    cancel: threading.Event | None = None,
) -> Path:
    dest = Path(destination)
    codec_name, codec_opts = EXPORT_FORMATS.get(dest.suffix.lower(), (None, None))
    if codec_name is None:
        raise ValueError(tr("Поддерживаются форматы MP3, FLAC и WAV"))
    if os.path.normcase(os.path.abspath(dest)) == os.path.normcase(os.path.abspath(source)):
        raise ValueError(tr("Нельзя перезаписать исходный файл"))
    speed = max(0.25, min(4.0, float(speed)))

    # Encode into the user's temp folder, then copy into place: only a plain
    # "create + write" is needed in the destination folder (no rename), which
    # also works in folders with unusual ACLs.
    tmp = _temp_output(dest.suffix)
    src = av.open(source)
    out = None
    try:
        if not src.streams.audio:
            raise ValueError(tr("В файле нет аудиодорожки"))
        stream_in = src.streams.audio[0]
        rate = int(stream_in.rate or 44100)
        duration = float(stream_in.duration * stream_in.time_base) if stream_in.duration else 0.0
        if not duration and src.duration:
            duration = src.duration / av.time_base

        chain = DspChain(rate, reverb, echo)
        vary = _VariSpeed(speed)
        limiter = LookaheadLimiter(rate)
        skip = limiter.latency  # the limiter delays the signal; drop that lead-in

        out = av.open(str(tmp), "w", format={".mp3": "mp3", ".flac": "flac", ".wav": "wav"}[dest.suffix.lower()])
        stream_out = out.add_stream(codec_name, rate=rate)
        stream_out.layout = "stereo"
        for key, value in codec_opts.items():
            setattr(stream_out, key, value)
        try:
            tags = dict(src.metadata)
        except Exception:
            tags = {}
        base_title = tags.get("title") or tags.get("TITLE") or Path(source).stem
        for key in ("artist", "album", "date", "genre"):
            value = tags.get(key) or tags.get(key.upper())
            if value:
                out.metadata[key] = value
        out.metadata["title"] = f"{base_title} ({title_suffix})" if title_suffix else base_title

        ctx = stream_out.codec_context
        enc_format = ctx.format.name if ctx.format else "fltp"
        enc_resampler = av.AudioResampler(
            format=enc_format,
            layout="stereo",
            rate=rate,
            frame_size=ctx.frame_size or 0,
        )
        written = 0

        def emit(block: np.ndarray) -> None:
            nonlocal written, skip
            if skip:
                cut = min(skip, block.shape[0])
                block, skip = block[cut:], skip - cut
            if block.shape[0] == 0:
                return
            block = np.clip(block, -1.0, 1.0)  # safety net: the limiter already holds the ceiling
            frame = av.AudioFrame.from_ndarray(
                np.ascontiguousarray(block).reshape(1, -1), format="flt", layout="stereo"
            )
            frame.sample_rate = rate
            for resampled in enc_resampler.resample(frame):
                for packet in stream_out.encode(resampled):
                    out.mux(packet)
            written += block.shape[0]

        def write(block: np.ndarray) -> None:
            if block.shape[0] == 0:
                return
            if chain.enabled:
                processed = chain.process(np.ascontiguousarray(block.T))
                block = np.asarray(processed, dtype=np.float32).T
            emit(limiter.process(np.ascontiguousarray(block)))

        decoded = 0
        for chunk in _decode_blocks(src, stream_in, rate):
            if cancel is not None and cancel.is_set():
                raise ExportCancelled()
            decoded += chunk.shape[0]
            write(vary.push(chunk))
            if progress is not None and duration > 0:
                progress(min(0.92, decoded / rate / duration * 0.92))
        write(vary.push(np.zeros((0, 2), dtype=np.float32), final=True))

        tail = _tail_seconds(reverb, echo) if chain.enabled else 0.0
        remaining = int(tail * rate)
        step = int(_CHUNK_SECONDS * rate)
        total_tail = max(1, remaining)
        while remaining > 0:
            if cancel is not None and cancel.is_set():
                raise ExportCancelled()
            n = min(step, remaining)
            write(np.zeros((n, 2), dtype=np.float32))
            remaining -= n
            if progress is not None:
                progress(0.92 + 0.07 * (1 - remaining / total_tail))

        emit(limiter.flush())
        for resampled in enc_resampler.resample(None):
            for packet in stream_out.encode(resampled):
                out.mux(packet)
        for packet in stream_out.encode(None):
            out.mux(packet)
        out.close()
        out = None
        if embed_cover:
            _embed_cover(source, tmp)
        _publish(tmp, dest)
        try:
            tmp.unlink()
        except OSError:
            pass
        if progress is not None:
            progress(1.0)
        return dest
    except BaseException:
        if out is not None:
            try:
                out.close()
            except Exception:
                pass
        try:
            tmp.unlink()
        except OSError:
            pass
        raise
    finally:
        try:
            src.close()
        except Exception:
            pass
