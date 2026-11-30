"""Internet-radio style HTTP broadcast of the player's output.

The audio callback hands every block (after effects and the pause fade, before
the device volume) to :meth:`StreamHub.push`.  An encoder thread applies the
*stream's own* volume and limiter, encodes MP3 and fans the bytes out to every
connected HTTP listener::

    GET /stream   -> endless ``audio/mpeg`` response (point any player at it)
    GET /         -> tiny web page with an <audio> element and the track title
    GET /status   -> JSON: listeners, track, playing

Design notes
------------
* The audio callback only copies a block into a bounded queue; encoding and
  network I/O never run on the real-time thread.
* Nothing is encoded while nobody listens.
* While playback is paused the encoder keeps emitting silence in real time, so
  clients stay connected instead of timing out.
* The server binds to 127.0.0.1 unless LAN access is enabled explicitly.
* A listener that cannot keep up is dropped instead of growing memory.
"""

from __future__ import annotations

import json
import logging
import queue
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Callable

import numpy as np

from .limiter import LookaheadLimiter

log = logging.getLogger(__name__)

DEFAULT_STREAM_PORT = 8765
DEFAULT_STREAM_VOLUME = 0.8
MIN_PORT = 1024
MAX_PORT = 65535
MAX_LISTENERS = 10
BITRATES = (96, 128, 160, 192, 256, 320)   # kbit/s
DEFAULT_BITRATE = 192
_FRAME = 1152                 # samples per MP3 frame
_LISTENER_QUEUE = 400         # chunks (~10 s) before a slow client is dropped
_SILENCE_AFTER = 0.12         # s without audio before silence is generated
_SUPPORTED_RATES = (32000, 44100, 48000)

_PAGE = """<!doctype html><html lang="en"><meta charset="utf-8"><title>UNI Audio</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>body{font:16px system-ui;background:#14121c;color:#eee;display:grid;place-items:center;height:100vh;margin:0}
main{text-align:center;max-width:90vw}h1{font-size:20px;margin:0 0 6px}#t{opacity:.75;margin-bottom:18px;min-height:1.3em}
audio{width:min(420px,90vw)}</style>
<main><h1>UNI Audio</h1><div id="t">&nbsp;</div><audio controls autoplay src="/stream"></audio></main>
<script>async function u(){try{const r=await fetch('/status');const j=await r.json();
document.getElementById('t').textContent=j.title||'';}catch(e){}}u();setInterval(u,3000);</script></html>"""


def clamp_bitrate(value: Any) -> int:
    try:
        kbps = int(value)
    except (TypeError, ValueError):
        return DEFAULT_BITRATE
    return kbps if kbps in BITRATES else DEFAULT_BITRATE


def clamp_port(value: Any) -> int:
    try:
        port = int(value)
    except (TypeError, ValueError):
        return DEFAULT_STREAM_PORT
    return port if MIN_PORT <= port <= MAX_PORT else DEFAULT_STREAM_PORT


class _Listener:
    def __init__(self) -> None:
        self.queue: "queue.Queue[bytes | None]" = queue.Queue(maxsize=_LISTENER_QUEUE)
        self.dropped = False


class _Encoder:
    """Raw MP3 encoder: float32 (n, 2) blocks in, MP3 byte chunks out."""

    def __init__(self, rate: int, bitrate: int = DEFAULT_BITRATE) -> None:
        import av

        self._av = av
        self.in_rate = int(rate)
        self.out_rate = rate if rate in _SUPPORTED_RATES else (44100 if rate % 44100 == 0 else 48000)
        ctx = av.CodecContext.create("libmp3lame", "w")
        ctx.sample_rate = self.out_rate
        ctx.layout = "stereo"
        ctx.format = "s16p"
        ctx.bit_rate = int(bitrate) * 1000
        ctx.open()
        self._ctx = ctx
        self._resampler = av.AudioResampler(format="s16p", layout="stereo", rate=self.out_rate)
        self._fifo = av.AudioFifo()
        self._pts = 0

    def encode(self, block: np.ndarray) -> list[bytes]:
        av = self._av
        pcm = np.clip(block, -1.0, 1.0)
        pcm = (pcm * 32767.0).astype(np.int16)
        packed = np.ascontiguousarray(pcm).reshape(1, -1)
        frame = av.AudioFrame.from_ndarray(packed, format="s16", layout="stereo")
        frame.sample_rate = self.in_rate
        for resampled in self._resampler.resample(frame):
            self._fifo.write(resampled)
        out: list[bytes] = []
        while self._fifo.samples >= _FRAME:
            chunk = self._fifo.read(_FRAME)
            chunk.pts = self._pts
            self._pts += _FRAME
            for packet in self._ctx.encode(chunk):
                out.append(bytes(packet))
        return out


class StreamHub:
    """Owns the encoder thread, the HTTP server and the listener list."""

    def __init__(
        self,
        *,
        port: int = DEFAULT_STREAM_PORT,
        volume: float = DEFAULT_STREAM_VOLUME,
        allow_lan: bool = False,
        bitrate: int = DEFAULT_BITRATE,
        on_change: Callable[[], None] | None = None,
    ) -> None:
        self.port = clamp_port(port)
        self.volume = max(0.0, min(1.0, float(volume)))
        self.allow_lan = bool(allow_lan)
        self.bitrate = clamp_bitrate(bitrate)
        self.on_change = on_change
        self.error = ""
        self.title = ""
        self.playing = False

        self._lock = threading.Lock()
        self._listeners: list[_Listener] = []
        self._blocks: "queue.Queue[tuple[np.ndarray, int]]" = queue.Queue(maxsize=64)
        self._server: ThreadingHTTPServer | None = None
        self._server_thread: threading.Thread | None = None
        self._encoder_thread: threading.Thread | None = None
        self._stop = threading.Event()
        self._running = False
        self._bound_host = ""

    # ------------------------------------------------------------------
    # state
    # ------------------------------------------------------------------
    @property
    def running(self) -> bool:
        return self._running

    @property
    def listener_count(self) -> int:
        with self._lock:
            return len(self._listeners)

    def snapshot(self) -> dict[str, Any]:
        return {
            "running": self._running,
            "port": self.port,
            "volume": round(self.volume, 3),
            "lan": self.allow_lan,
            "bitrate": self.bitrate,
            "listeners": self.listener_count,
            "error": self.error,
        }

    def _changed(self) -> None:
        if self.on_change is not None:
            try:
                self.on_change()
            except Exception:
                log.debug("stream on_change failed", exc_info=True)

    # ------------------------------------------------------------------
    # lifecycle
    # ------------------------------------------------------------------
    def start(self) -> bool:
        """Start serving.  Returns False (and sets ``error``) on failure."""
        if self._running:
            return True
        host = "0.0.0.0" if self.allow_lan else "127.0.0.1"
        hub = self

        class Handler(_Handler):
            owner = hub

        try:
            server = ThreadingHTTPServer((host, self.port), Handler)
        except OSError as exc:
            self.error = f"bind:{self.port}:{exc.strerror or exc}"
            log.warning("Stream server cannot bind %s:%s: %s", host, self.port, exc)
            self._changed()
            return False
        server.daemon_threads = True
        self.error = ""
        self._server = server
        self._bound_host = host
        self._stop.clear()
        self._running = True
        self._server_thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.25}, name="stream-http", daemon=True)
        self._server_thread.start()
        self._encoder_thread = threading.Thread(target=self._encode_loop, name="stream-encoder", daemon=True)
        self._encoder_thread.start()
        log.info("Stream server listening on %s:%s", host, self.port)
        self._changed()
        return True

    def stop(self) -> None:
        if not self._running:
            return
        self._running = False
        self._stop.set()
        server, self._server = self._server, None
        if server is not None:
            try:
                server.shutdown()
                server.server_close()
            except Exception:
                log.debug("stream shutdown failed", exc_info=True)
        with self._lock:
            listeners, self._listeners = self._listeners, []
        for listener in listeners:
            self._wake(listener)
        for thread in (self._server_thread, self._encoder_thread):
            if thread is not None and thread.is_alive():
                thread.join(timeout=2.0)
        self._server_thread = self._encoder_thread = None
        self._drain_blocks()
        self._changed()

    def configure(
        self,
        *,
        port: int | None = None,
        allow_lan: bool | None = None,
        volume: float | None = None,
        bitrate: int | None = None,
    ) -> None:
        """Apply new settings; a changed port/LAN flag restarts a running server."""
        if volume is not None:
            self.volume = max(0.0, min(1.0, float(volume)))
        if bitrate is not None:
            self.bitrate = clamp_bitrate(bitrate)  # picked up by the encoder thread
        restart = False
        if port is not None and clamp_port(port) != self.port:
            self.port = clamp_port(port)
            restart = True
        if allow_lan is not None and bool(allow_lan) != self.allow_lan:
            self.allow_lan = bool(allow_lan)
            restart = True
        if restart and self._running:
            self.stop()
            self.start()

    # ------------------------------------------------------------------
    # audio in (called from the real-time callback: copy and return)
    # ------------------------------------------------------------------
    def push(self, block: np.ndarray, rate: int) -> None:
        if not self._running or not self._listeners:
            return
        try:
            self._blocks.put_nowait((block.copy(), int(rate)))
        except queue.Full:
            pass  # encoder is behind: drop rather than block the callback

    def _drain_blocks(self) -> None:
        try:
            while True:
                self._blocks.get_nowait()
        except queue.Empty:
            pass

    # ------------------------------------------------------------------
    # listeners
    # ------------------------------------------------------------------
    def add_listener(self) -> _Listener | None:
        with self._lock:
            if len(self._listeners) >= MAX_LISTENERS:
                return None
            listener = _Listener()
            self._listeners.append(listener)
        self._changed()
        return listener

    def remove_listener(self, listener: _Listener) -> None:
        with self._lock:
            if listener in self._listeners:
                self._listeners.remove(listener)
        self._changed()

    @staticmethod
    def _wake(listener: _Listener) -> None:
        try:
            listener.queue.put_nowait(None)
        except queue.Full:
            pass

    def _broadcast(self, chunks: list[bytes]) -> None:
        with self._lock:
            listeners = list(self._listeners)
        for listener in listeners:
            for chunk in chunks:
                try:
                    listener.queue.put_nowait(chunk)
                except queue.Full:
                    listener.dropped = True
                    self._wake(listener)
                    break

    # ------------------------------------------------------------------
    # encoder thread
    # ------------------------------------------------------------------
    def _encode_loop(self) -> None:
        encoder: _Encoder | None = None
        limiter: LookaheadLimiter | None = None
        rate = 0
        enc_bitrate = self.bitrate
        gain = self.volume
        last_audio = 0.0
        silence_clock = 0.0
        while not self._stop.is_set():
            item = None
            try:
                item = self._blocks.get(timeout=0.04)
            except queue.Empty:
                pass
            if not self._listeners:
                encoder = None  # restart cleanly when someone connects again
                limiter = None
                self._drain_blocks()
                continue
            now = time.monotonic()
            if item is not None:
                block, rate_in = item
                last_audio = now
                silence_clock = now
            else:
                if now - last_audio < _SILENCE_AFTER:
                    continue
                if rate == 0:
                    rate_in = 48000
                else:
                    rate_in = rate
                elapsed = min(0.2, max(0.0, now - max(silence_clock, last_audio + _SILENCE_AFTER - 0.04)))
                silence_clock = now
                frames = int(elapsed * rate_in)
                if frames <= 0:
                    continue
                block = np.zeros((frames, 2), dtype=np.float32)
            try:
                if encoder is None or rate_in != rate or enc_bitrate != self.bitrate:
                    enc_bitrate = self.bitrate
                    encoder = _Encoder(rate_in, enc_bitrate)
                    limiter = LookaheadLimiter(rate_in)
                    rate = rate_in
                target = self.volume
                if abs(target - gain) > 1e-5:
                    block = block * np.linspace(gain, target, len(block), endpoint=False, dtype=np.float32)[:, None]
                    gain = target
                elif target != 1.0:
                    block = block * np.float32(target)
                assert limiter is not None
                limited = limiter.process(np.ascontiguousarray(block, dtype=np.float32))
                chunks = encoder.encode(limited)
            except Exception:
                log.exception("Stream encoder failure")
                encoder = None
                continue
            if chunks:
                self._broadcast(chunks)


class _Handler(BaseHTTPRequestHandler):
    owner: StreamHub
    protocol_version = "HTTP/1.0"
    server_version = "UNIAudio"

    def log_message(self, format: str, *args: Any) -> None:  # noqa: A002 - stdlib signature
        log.debug("stream http: " + format, *args)

    def _send(self, code: int, body: bytes, content_type: str) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:  # noqa: N802
        path = self.path.split("?", 1)[0]
        hub = self.owner
        if path in ("/stream", "/stream.mp3", "/live"):
            self._serve_stream(hub)
        elif path in ("/", "/index.html"):
            self._send(200, _PAGE.encode("utf-8"), "text/html; charset=utf-8")
        elif path == "/status":
            body = json.dumps(
                {"title": hub.title, "playing": hub.playing, "listeners": hub.listener_count},
                ensure_ascii=False,
            ).encode("utf-8")
            self._send(200, body, "application/json; charset=utf-8")
        else:
            self._send(404, b"Not found", "text/plain; charset=utf-8")

    def do_HEAD(self) -> None:  # noqa: N802
        self.send_response(200)
        self.send_header("Content-Type", "audio/mpeg")
        self.end_headers()

    def _serve_stream(self, hub: StreamHub) -> None:
        listener = hub.add_listener()
        if listener is None:
            self._send(503, b"Too many listeners", "text/plain; charset=utf-8")
            return
        try:
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.send_header("Cache-Control", "no-store")
            self.send_header("icy-name", "UNI Audio")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.flush()
            while hub.running and not listener.dropped:
                try:
                    chunk = listener.queue.get(timeout=1.0)
                except queue.Empty:
                    continue
                if chunk is None:
                    break
                self.wfile.write(chunk)
                self.wfile.flush()
        except (BrokenPipeError, ConnectionError, OSError):
            pass
        finally:
            hub.remove_listener(listener)
