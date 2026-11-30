"""Async IPC server running in a dedicated thread.

The backend owns the listening end of the Pair0 socket.  This thread receives
commands, validates them, and hands them to the controller through a thread-safe
queue.  It also publishes full state snapshots (on version changes) and compact
progress messages at a bounded rate.

No Qt object is touched from this thread.  Shutdown is cooperative and bounded.
"""

from __future__ import annotations

from .i18n import tr

import asyncio
import logging
import queue
import threading
import time
from typing import Any

import pynng

from scripts.data_transfer import DataTransfer

from . import protocol
from .controller import BackendController
from .protocol import ProtocolError

log = logging.getLogger(__name__)

_PROGRESS_INTERVAL_ACTIVE = 0.10
_PROGRESS_INTERVAL_IDLE = 0.50
_SEND_TIMEOUT = 0.75
_LEVEL_INTERVAL = 0.033  # ~30 Hz, and only when the value visibly changes
_LEVEL_EPSILON = 0.012


class IpcServerThread(threading.Thread):
    def __init__(self, controller: BackendController) -> None:
        super().__init__(name="ipc-server", daemon=True)
        self.controller = controller
        self._stop_event = threading.Event()
        self._outbox: "queue.Queue[dict[str, Any]]" = queue.Queue()
        self._ui_connected = False
        self._force_snapshot = False
        self._started_ready = threading.Event()
        self.startup_error: str | None = None
        self._loop: asyncio.AbstractEventLoop | None = None
        self._last_peer_ts = 0.0
        # One UI peer; any number of external API peers that the rest of the
        # system never sees (they only get answers to their own requests).
        self._ui_pipe: Any = None
        self._api_requests: dict[str, tuple[Any, str | None]] = {}
        self._api_serial = 0
        self._api_out: "queue.Queue[tuple[Any, dict[str, Any]]]" = queue.Queue()

    # ------------------------------------------------------------------
    # External, thread-safe API
    # ------------------------------------------------------------------
    @property
    def ui_connected(self) -> bool:
        return self._ui_connected

    def send_ack(
        self,
        cmd: str,
        request_id: str | None,
        ok: bool,
        message: str | None = None,
    ) -> None:
        if self._route_api(protocol.ack(cmd, request_id, ok=ok, message=message), request_id):
            return
        self._outbox.put(protocol.ack(cmd, request_id, ok=ok, message=message))

    def send_error(self, message: str, *, code: str = "error", request_id: str | None = None) -> None:
        if self._route_api(protocol.error(message, code=code, request_id=request_id), request_id):
            return
        self._outbox.put(protocol.error(message, code=code, request_id=request_id))

    def _route_api(self, message: dict[str, Any], request_id: str | None) -> bool:
        """Deliver an answer to the external client that asked; True if it was one."""
        if not request_id:
            return False
        entry = self._api_requests.pop(request_id, None)
        if entry is None:
            return False
        pipe, original = entry
        if original is None:
            return True  # the client did not ask for an answer
        message = dict(message)
        message["id"] = original
        self._api_out.put((pipe, message))
        return True

    def send_notification(self, event: str, message: str) -> None:
        self._outbox.put(protocol.notify(event, message))

    def force_snapshot(self) -> None:
        self._force_snapshot = True

    def stop(self) -> None:
        self._stop_event.set()

    def wait_ready(self, timeout: float = 2.0) -> bool:
        return self._started_ready.wait(timeout)

    # ------------------------------------------------------------------
    # Thread body
    # ------------------------------------------------------------------
    def run(self) -> None:
        loop = asyncio.new_event_loop()
        self._loop = loop
        try:
            asyncio.set_event_loop(loop)
            loop.run_until_complete(self._main())
        except Exception as exc:
            self.startup_error = str(exc)
            log.exception("IPC server failed")
        finally:
            try:
                loop.run_until_complete(loop.shutdown_asyncgens())
            except Exception:
                pass
            loop.close()
            self._loop = None
            log.info("IPC server stopped")

    async def _main(self) -> None:
        transport = DataTransfer(is_host=True)
        try:
            transport.connect()
            transport.on_pipe_removed(self._on_pipe_removed)
        except Exception as exc:
            self.startup_error = tr("Не удалось занять IPC-канал: {error}", error=exc)
            log.error("%s", self.startup_error)
            self._started_ready.set()
            return

        self._started_ready.set()
        log.info("IPC listening at %s", transport.address)
        receiver = asyncio.create_task(self._receive_loop(transport), name="ipc-receive")
        sender = asyncio.create_task(self._send_loop(transport), name="ipc-send")
        publisher = asyncio.create_task(self._publish_loop(), name="ipc-publish")
        try:
            while not self._stop_event.is_set():
                await asyncio.sleep(0.15)
        finally:
            for task in (receiver, sender, publisher):
                task.cancel()
            results = await asyncio.gather(receiver, sender, publisher, return_exceptions=True)
            for result in results:
                if isinstance(result, Exception) and not isinstance(result, asyncio.CancelledError):
                    log.debug("IPC task ended: %s", result)
            transport.close()
            self._ui_connected = False
            # Release any threads waiting on outbound acks.
            while True:
                try:
                    self._outbox.get_nowait()
                except queue.Empty:
                    break

    def _on_pipe_removed(self, pipe_id: int) -> None:
        # Runs on an nng thread: only plain attribute updates.
        ui = self._ui_pipe
        if ui is not None and ui.id == pipe_id:
            self._ui_pipe = None
            self._ui_connected = False
            self._force_snapshot = True
            log.info("UI disconnected (pipe closed)")
        for key in [k for k, (pipe, _o) in self._api_requests.items() if pipe.id == pipe_id]:
            self._api_requests.pop(key, None)

    # ------------------------------------------------------------------
    # Receive / validate commands
    # ------------------------------------------------------------------
    async def _handle_api_message(self, transport: DataTransfer, message: dict[str, Any], pipe: Any) -> None:
        """A command from an external client (not the UI)."""
        if protocol.is_hello(message):
            return  # optional; API peers need no registration
        original = message.get("id") if isinstance(message.get("id"), str) else None
        try:
            cmd, data, _ = protocol.validate_command(message)
        except ProtocolError as exc:
            await transport.send_message(
                {**protocol.error(str(exc), code="protocol", request_id=original)}, timeout=0.5, pipe=pipe
            )
            return
        if cmd == "request_state":
            await transport.send_message(
                protocol.state(self.controller.build_state(), request_id=original), timeout=2.0, pipe=pipe
            )
            return
        if len(self._api_requests) > 512:
            self._api_requests.clear()
        self._api_serial += 1
        internal = f"api-{self._api_serial}"
        self._api_requests[internal] = (pipe, original)
        try:
            self.controller.enqueue_command(cmd, data, internal)
        except Exception:
            log.exception("Cannot enqueue API command %s", cmd)
            self._api_requests.pop(internal, None)
            await transport.send_message(
                protocol.ack(cmd, original, ok=False, message=tr("Внутренняя ошибка")), timeout=0.5, pipe=pipe
            )

    async def _receive_loop(self, transport: DataTransfer) -> None:
        while not self._stop_event.is_set():
            try:
                message, pipe = await transport.receive_from(timeout=0.25)
            except pynng.Closed:
                log.debug("IPC receive socket closed")
                return
            except asyncio.CancelledError:
                raise
            except Exception:
                log.debug("IPC receive error", exc_info=True)
                await asyncio.sleep(0.1)
                continue
            if message is None or pipe is None:
                continue

            ui = self._ui_pipe
            from_ui = ui is not None and ui.id == pipe.id
            if not from_ui:
                client = ""
                if protocol.is_hello(message):
                    data = message.get("data")
                    client = str(data.get("client", "ui")) if isinstance(data, dict) else "ui"
                if client == "ui":
                    if ui is not None:
                        await transport.send_message(
                            protocol.error(tr("UI уже подключён"), code="ui_busy"), timeout=0.5, pipe=pipe
                        )
                        continue
                    self._ui_pipe = pipe
                    self._ui_connected = True
                    self._last_peer_ts = time.monotonic()
                    self._force_snapshot = True
                    log.info("UI connected (hello)")
                    continue
                await self._handle_api_message(transport, message, pipe)
                continue

            self._last_peer_ts = time.monotonic()
            if protocol.is_hello(message):
                self._force_snapshot = True
                continue
            request_id = message.get("id") if isinstance(message.get("id"), str) else None
            try:
                cmd, data, request_id = protocol.validate_command(message)
            except ProtocolError as exc:
                log.warning("Rejected IPC command: %s", exc)
                self.send_error(str(exc), code="protocol", request_id=request_id)
                continue
            try:
                self.controller.enqueue_command(cmd, data, request_id)
            except Exception:
                log.exception("Cannot enqueue command %s", cmd)
                self.send_ack(cmd, request_id, ok=False, message=tr("Внутренняя ошибка"))
        log.debug("IPC receive loop finished")

    async def _publish_loop(self) -> None:
        last_version = -1
        last_progress = 0.0
        last_level = 0.0
        last_level_sent = -1.0
        while not self._stop_event.is_set():
            if not self._ui_connected:
                self._force_snapshot = True
                await asyncio.sleep(0.15)
                continue
            try:
                version = self.controller.version
                now = time.monotonic()
                if self._force_snapshot or version != last_version:
                    state_message = protocol.state(self.controller.build_state())
                    self._enqueue(state_message)
                    last_version = version
                    self._force_snapshot = False
                    last_progress = now
                    last_level_sent = -1.0
                progress = self.controller.build_progress()
                active = progress.get("status") in ("playing", "loading")
                interval = _PROGRESS_INTERVAL_ACTIVE if active else _PROGRESS_INTERVAL_IDLE
                if now - last_progress >= interval:
                    self._enqueue(protocol.progress(progress))
                    last_progress = now
                if now - last_level >= _LEVEL_INTERVAL and self._outbox.qsize() < 16:
                    level = self.controller.current_level() if active else 0.0
                    if abs(level - last_level_sent) >= _LEVEL_EPSILON or (level == 0.0 and last_level_sent != 0.0):
                        self._enqueue(protocol.level(level))
                        last_level_sent = level
                    last_level = now
            except Exception:
                log.exception("State publication failed")
                await asyncio.sleep(0.2)
            await asyncio.sleep(0.03)  # ~30 Hz: the level meter drives the cover animation

    def _enqueue(self, message: dict[str, Any]) -> None:
        # Keep a bounded outbox: stale progress messages are useless and a slow
        # or suspended UI must not make the backend grow memory.
        if self._outbox.qsize() > 48:
            return
        self._outbox.put(message)

    async def _send_loop(self, transport: DataTransfer) -> None:
        while not self._stop_event.is_set():
            try:
                api_pipe, api_message = self._api_out.get_nowait()
            except queue.Empty:
                pass
            else:
                try:
                    await transport.send_message(api_message, timeout=0.5, pipe=api_pipe)
                except asyncio.CancelledError:
                    raise
                except Exception:
                    log.debug("API reply failed", exc_info=True)
                continue
            try:
                message = self._outbox.get_nowait()
            except queue.Empty:
                await asyncio.sleep(0.02)
                continue
            if not self._ui_connected or self._ui_pipe is None:
                continue
            try:
                sent = await transport.send_message(message, timeout=_SEND_TIMEOUT, pipe=self._ui_pipe)
            except asyncio.CancelledError:
                raise
            except Exception:
                log.debug("IPC send failed", exc_info=True)
                sent = False
            if not sent:
                if self._ui_connected:
                    log.info("UI disconnected (send failed)")
                self._ui_connected = False
                self._ui_pipe = None
                self._force_snapshot = True
                # Drain messages addressed to the old UI.
                while True:
                    try:
                        self._outbox.get_nowait()
                    except queue.Empty:
                        break
                await asyncio.sleep(0.2)
        log.debug("IPC send loop finished")
