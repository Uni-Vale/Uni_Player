"""Reconnect-aware IPC client for the UI.

The client lives on a dedicated asyncio thread.  Qt only consumes immutable
messages from a queue and never touches pynng sockets.  This keeps the GUI
responsive, makes automatic reconnect straightforward, and ensures closing the
window can never terminate the backend.
"""

from __future__ import annotations

import asyncio
import logging
import queue
import threading
import time
import uuid
from typing import Any

import pynng

from scripts.data_transfer import DataTransfer

from .. import protocol
from ..constants import PROTOCOL_VERSION

log = logging.getLogger(__name__)

_RECONNECT_MIN = 0.5
_RECONNECT_MAX = 2.0
_STALE_SECONDS = 4.0
_SEND_TIMEOUT = 1.0


class UiIpcClient(threading.Thread):
    def __init__(self) -> None:
        super().__init__(name="ui-ipc", daemon=True)
        self.incoming: "queue.Queue[dict[str, Any]]" = queue.Queue()
        self._outgoing: "queue.SimpleQueue[dict[str, Any]]" = queue.SimpleQueue()
        self._stop_event = threading.Event()
        self._connected = False
        self._connection_epoch = 0
        self._transport: DataTransfer | None = None

    @property
    def connected(self) -> bool:
        return self._connected

    @property
    def connection_epoch(self) -> int:
        """Increments on reconnect; the UI uses it to resend hello-sensitive state."""
        return self._connection_epoch

    def send_command(self, cmd: str, data: dict[str, Any] | None = None, request_id: str | None = None) -> str:
        request_id = request_id or uuid.uuid4().hex
        self._outgoing.put(protocol.command(cmd, data, request_id))
        return request_id

    def stop(self) -> None:
        self._stop_event.set()

    def run(self) -> None:
        try:
            asyncio.run(self._main())
        except Exception:
            log.exception("UI IPC thread crashed")
        finally:
            self._connected = False

    async def _main(self) -> None:
        backoff = _RECONNECT_MIN
        while not self._stop_event.is_set():
            transport = DataTransfer(is_host=False)
            self._transport = transport
            try:
                transport.connect()
                hello = protocol.hello("ui")
                sent = False
                # The dialer is asynchronous; retry hello until the endpoint is
                # listening or the connection attempt times out.
                for _ in range(12):
                    if self._stop_event.is_set():
                        return
                    if await transport.send_message(hello, timeout=0.5):
                        sent = True
                        break
                    await asyncio.sleep(0.15)
                if not sent:
                    raise ConnectionError("backend does not accept messages")
                self._connected = True
                self._connection_epoch += 1
                self.incoming.put(
                    {"kind": "connection", "data": {"connected": True}, "ts": time.time()}
                )
                log.info("Connected to backend")
                backoff = _RECONNECT_MIN
                await self._session(transport)
            except (pynng.Closed, OSError, ConnectionError, RuntimeError) as exc:
                log.debug("IPC connection unavailable: %s", exc)
            except asyncio.CancelledError:
                raise
            except Exception:
                log.debug("IPC connection error", exc_info=True)
            finally:
                transport.close(unlink=False)
                self._transport = None
                was_connected = self._connected
                self._connected = False
                if was_connected:
                    log.info("Disconnected from backend")
                if was_connected or True:
                    self.incoming.put(
                        {"kind": "connection", "data": {"connected": False}, "ts": time.time()}
                    )
                self._drain_outgoing()
            if self._stop_event.is_set():
                break
            await asyncio.sleep(backoff)
            backoff = min(_RECONNECT_MAX, backoff * 1.5)

    async def _session(self, transport: DataTransfer) -> None:
        last_rx = time.monotonic()
        while not self._stop_event.is_set():
            # 1. Send pending commands (non-blocking queue drain).
            for _ in range(16):
                try:
                    message = self._outgoing.get_nowait()
                except queue.Empty:
                    break
                if not await transport.send_message(message, timeout=_SEND_TIMEOUT):
                    raise ConnectionError("send failed")
            # 2. Receive with a short timeout so stop/commands stay responsive.
            try:
                message = await transport.receive_message(timeout=0.1)
            except pynng.Closed:
                raise ConnectionError("socket closed")
            if message is not None:
                last_rx = time.monotonic()
                self.incoming.put(message)
                if message.get("kind") == "state":
                    # The backend only sends state to a connected UI.
                    self._connected = True
            elif time.monotonic() - last_rx > _STALE_SECONDS:
                raise ConnectionError("backend heartbeat lost")
            await asyncio.sleep(0.01)

    def _drain_outgoing(self) -> None:
        while True:
            try:
                self._outgoing.get_nowait()
            except queue.Empty:
                return
