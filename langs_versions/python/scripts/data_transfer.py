"""Local IPC transport between the backend (server) and the UI (client).

The original teaching module wrapped a ``pynng.Pair0`` socket in a tiny
send/receive pair.  This version keeps the same idea but adds the pieces the
player needs in practice:

* JSON *message* helpers (commands and events, not just strings);
* an asyncio-safe send lock (the backend sends acknowledgements and state from
  two concurrent tasks);
* sensible socket options and stale-endpoint cleanup;
* a reconnect-friendly client;
* a platform-aware endpoint: Unix sockets (``ipc://``) on Linux/macOS and a
  loopback TCP endpoint on Windows.  The bundled NNG/pynng Windows wheel does
  not implement the ``ipc://`` transport (and ``winpipe://`` is unavailable),
  so a loopback endpoint is the reliable equivalent.  The backend publishes
  the chosen port in a small discovery file, which keeps the protocol and the
  caller API identical on both platforms.

``pynng.Pair1`` is deliberately used instead of a broker: one backend owns a
single UI connection, reconnect is done by recreating the dialer.  This keeps
the transport dependency-free and has essentially zero CPU cost.  The
application layer enforces a single UI process.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import random
from pathlib import Path
from typing import Any

import pynng

from uni_audio.paths import ipc_path

log = logging.getLogger(__name__)

DEFAULT_TIMEOUT = 2.0
MAX_MESSAGE_BYTES = 8 * 1024 * 1024
# pynng exposes Timeout as pynng.Timeout, while asyncio uses TimeoutError.
_TIMEOUTS = (asyncio.TimeoutError, pynng.Timeout)

_WINDOWS_TCP = os.name == "nt"
_WINDOWS_PORT_BASE = 52731
_WINDOWS_PORT_SPAN = 900


def _write_tcp_endpoint(path: Path, address: str) -> None:
    """Atomically publish the loopback address for the UI process."""
    try:
        host, port = _parse_tcp_address(address)
        payload = {
            "transport": "tcp",
            "host": host,
            "port": port,
            "address": address,
            "pid": os.getpid(),
        }
        path.parent.mkdir(parents=True, exist_ok=True)
        temp = path.with_suffix(path.suffix + ".tmp")
        temp.write_text(json.dumps(payload), encoding="utf-8")
        try:
            os.replace(temp, path)
        except PermissionError:
            # A stale file from an elevated run: try to remove it first.
            path.unlink(missing_ok=True)
            os.replace(temp, path)
    except OSError:
        log.warning("Could not publish IPC endpoint file %s", path, exc_info=True)


def _read_tcp_endpoint(path: Path) -> str | None:
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return None
    except (OSError, json.JSONDecodeError):
        return None
    if not isinstance(payload, dict) or payload.get("transport") != "tcp":
        return None
    address = payload.get("address")
    if not isinstance(address, str):
        return None
    if not address.startswith("tcp://127.0.0.1:") and not address.startswith("tcp://[::1]:"):
        return None
    return address


def _parse_tcp_address(address: str) -> tuple[str, int]:
    if not address.startswith("tcp://"):
        raise ValueError("not a tcp address")
    host_port = address[len("tcp://") :]
    host, _, port_text = host_port.rpartition(":")
    if not host:
        raise ValueError("missing TCP host")
    return host, int(port_text)


class DataTransfer:
    """A JSON message endpoint over a local pynng Pair0 socket.

    Parameters
    ----------
    is_host:
        ``True`` for the backend (listen), ``False`` for the UI (dial).
    address:
        Optional complete nng address, for special/test setups.  By default a
        Unix socket path is used on POSIX and a loopback TCP endpoint on
        Windows (published through :func:`uni_audio.paths.ipc_path`).
    """

    ClosedError = pynng.Closed

    def __init__(
        self,
        is_host: bool = False,
        address: str | None = None,
        *,
        socket_path: Path | None = None,
    ) -> None:
        self._is_host = bool(is_host)
        self._explicit_address = address is not None
        self._socket_path: Path | None = None
        self._endpoint_path: Path | None = None
        self._tcp = False
        self._port = 0

        if address is not None:
            self._address: str | None = str(address)
            if address.startswith("ipc://"):
                stripped = address[len("ipc://") :]
                self._socket_path = Path(stripped)
            elif address.startswith("tcp://"):
                self._tcp = True
        elif _WINDOWS_TCP:
            self._tcp = True
            self._endpoint_path = Path(socket_path or ipc_path())
        else:
            path = Path(socket_path or ipc_path())
            self._socket_path = path
            self._address = f"ipc://{path}"

        self._sock: pynng.Pair1 | None = None
        self._send_lock: asyncio.Lock | None = None
        self._closed_by_user = False

    @property
    def sock(self) -> pynng.Pair1 | None:
        return self._sock

    @property
    def address(self) -> str:
        return self._address or ""

    @property
    def is_host(self) -> bool:
        return self._is_host

    @property
    def connected(self) -> bool:
        return self._sock is not None

    def connect(self) -> bool:
        """Open the socket.  Idempotent."""
        if self._sock is not None:
            return True
        self._closed_by_user = False

        if self._is_host:
            # A previous low-level crash may have left a stale Unix socket.
            # The backend lock (single-instance guard) makes this safe.
            if self._socket_path is not None:
                try:
                    self._socket_path.unlink(missing_ok=True)
                except OSError:
                    log.warning("Cannot remove stale IPC endpoint %s", self._socket_path)

            if self._tcp and not self._explicit_address:
                self._listen_tcp_any_port()
            else:
                self._sock = pynng.Pair1(
                    listen=self._address,
                    polyamorous=True,
                    # NNG's receive queue is counted in messages; the maximum
                    # accepted frame size is what matters for cover art.
                    recv_max_size=MAX_MESSAGE_BYTES,
                )
                if self._tcp and self._endpoint_path is not None and self._address:
                    _write_tcp_endpoint(self._endpoint_path, self._address)
        else:
            if self._tcp and not self._explicit_address:
                if self._endpoint_path is None:
                    raise RuntimeError("IPC endpoint file is not configured")
                address = _read_tcp_endpoint(self._endpoint_path)
                if address is None:
                    # The backend may still be starting; the UI retry loop
                    # handles this exception.
                    raise RuntimeError("IPC endpoint is not published yet")
                self._address = address
            # Do not block startup when the backend is not running yet.
            self._sock = pynng.Pair1(
                dial=self._address,
                block_on_dial=False,
                recv_max_size=MAX_MESSAGE_BYTES,
            )
        return True

    def _listen_tcp_any_port(self) -> None:
        """Pick a free loopback port and publish it atomically."""
        start = _WINDOWS_PORT_BASE + random.randrange(_WINDOWS_PORT_SPAN)
        last_error: Exception | None = None
        for offset in range(80):
            port = _WINDOWS_PORT_BASE + ((start - _WINDOWS_PORT_BASE + offset) % _WINDOWS_PORT_SPAN)
            address = f"tcp://127.0.0.1:{port}"
            try:
                sock = pynng.Pair1(
                    listen=address,
                    polyamorous=True,
                    recv_max_size=MAX_MESSAGE_BYTES,
                )
            except Exception as exc:
                last_error = exc
                continue
            self._sock = sock
            self._address = address
            self._port = port
            if self._endpoint_path is not None:
                _write_tcp_endpoint(self._endpoint_path, address)
            log.debug("Windows IPC endpoint listening at %s", address)
            return
        raise RuntimeError(f"cannot bind a local IPC port: {last_error}")

    def reconnect(self) -> bool:
        """Drop the dialer and create a fresh one (client side)."""
        self.close(unlink=False)
        return self.connect()

    def close(self, *, unlink: bool | None = None) -> bool:
        closed = False
        sock, self._sock = self._sock, None
        self._send_lock = None  # a lock is bound to one event loop
        if sock is not None:
            try:
                sock.close()
            except Exception:
                log.debug("Error while closing IPC socket", exc_info=True)
            closed = True
        should_unlink = self._is_host if unlink is None else unlink
        if self._is_host and should_unlink:
            if self._socket_path is not None:
                try:
                    self._socket_path.unlink(missing_ok=True)
                except OSError:
                    pass
                closed = True
            if self._endpoint_path is not None:
                try:
                    self._endpoint_path.unlink(missing_ok=True)
                except OSError:
                    pass
                closed = True
        self._closed_by_user = True
        return closed

    def _require_socket(self) -> pynng.Pair1:
        if self._sock is None:
            raise RuntimeError("IPC socket is not open; call connect() first")
        return self._sock

    def _get_send_lock(self) -> asyncio.Lock:
        if self._send_lock is None:
            self._send_lock = asyncio.Lock()
        return self._send_lock

    def on_pipe_removed(self, callback: Any) -> None:
        """Call ``callback(pipe_id)`` whenever a peer disconnects (host side)."""
        sock = self._require_socket()
        sock.add_post_pipe_remove_cb(lambda pipe: callback(pipe.id))

    async def send_message(
        self, message: dict[str, Any], timeout: float = DEFAULT_TIMEOUT, pipe: Any = None
    ) -> bool:
        """Serialize and send one JSON object.

        Returns ``False`` on a timeout/closed socket instead of raising so a
        publisher loop can simply mark the UI as disconnected and continue.
        """
        sock = self._require_socket()
        try:
            raw = json.dumps(
                message, ensure_ascii=False, separators=(",", ":"), default=_json_default
            ).encode("utf-8")
        except (TypeError, ValueError):
            log.error("Refusing to send a non-JSON-serializable message", exc_info=True)
            return False
        if len(raw) > MAX_MESSAGE_BYTES:
            log.error("IPC message too large: %d bytes", len(raw))
            return False

        async with self._get_send_lock():
            try:
                if pipe is not None:
                    await asyncio.wait_for(sock.asend_msg(pynng.Message(raw, pipe)), timeout=timeout)
                else:
                    await asyncio.wait_for(sock.asend(raw), timeout=timeout)
                return True
            except _TIMEOUTS:
                return False
            except (pynng.Closed, OSError):
                log.debug("IPC send failed: socket closed", exc_info=True)
                return False

    async def receive_message(self, timeout: float | None = None) -> dict[str, Any] | None:
        """Receive one JSON object, or ``None`` on timeout/malformed input.

        ``pynng.Closed`` is allowed to propagate so a worker can stop cleanly.
        """
        payload, _pipe = await self.receive_from(timeout)
        return payload

    async def receive_from(self, timeout: float | None = None) -> tuple[dict[str, Any] | None, Any]:
        """Like :meth:`receive_message` but also returns the sending peer (pipe)."""
        sock = self._require_socket()
        try:
            msg = await asyncio.wait_for(sock.arecv_msg(), timeout=timeout)
        except asyncio.TimeoutError:
            return None, None
        raw = msg.bytes
        pipe = msg.pipe
        if len(raw) > MAX_MESSAGE_BYTES:
            log.warning("Dropping oversized IPC message (%d bytes)", len(raw))
            return None, pipe
        try:
            payload = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            log.warning("Dropping malformed IPC message")
            return None, pipe
        return (payload if isinstance(payload, dict) else None), pipe

    # ------------------------------------------------------------------
    # Legacy string API (kept for small scripts that used the original
    # module).  The player itself uses send_message/receive_message.
    # ------------------------------------------------------------------
    async def send(self, data: str | tuple[str, str | float], timeout: float = DEFAULT_TIMEOUT) -> bool:
        if isinstance(data, tuple) and len(data) == 2 and isinstance(data[0], str):
            return await self.send_message({"legacy": list(data)}, timeout=timeout)
        if isinstance(data, str):
            return await self.send_message({"legacy": data}, timeout=timeout)
        return False

    async def receive(self, timeout: float | None = None) -> Any:
        message = await self.receive_message(timeout)
        if message is None:
            return None
        return message.get("legacy", message)

    async def __aenter__(self) -> "DataTransfer":
        self.connect()
        return self

    async def __aexit__(self, exc_type: Any, exc_val: Any, exc_tb: Any) -> None:
        self.close()


def _json_default(value: Any) -> Any:
    """Allow numpy scalars (common in state snapshots) to be serialized."""
    if hasattr(value, "item"):
        try:
            return value.item()
        except Exception:
            pass
    if isinstance(value, Path):
        return str(value)
    raise TypeError(f"{type(value).__name__} is not JSON serializable")
