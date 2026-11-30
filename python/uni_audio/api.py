"""Python client for controlling a running UNI Audio backend.

The backend socket accepts exactly one UI and any number of external API
clients.  API clients are invisible to the player itself: they do not change
the UI connection state and only receive answers to their own requests.

    from uni_audio.api import UniAudioClient

    with UniAudioClient() as player:
        player.open_paths(["/music/song.mp3"])
        player.play()
        print(player.state()["status"])
        player.set_volume(0.5)

Any protocol command can also be sent with ``player.command("name", key=value)``.
"""

from __future__ import annotations

import json
import time
import uuid
from typing import Any

import pynng

from scripts.data_transfer import MAX_MESSAGE_BYTES, DataTransfer

from . import protocol


class ApiError(RuntimeError):
    """The backend rejected a command or could not be reached."""


class UniAudioClient:
    def __init__(self, timeout: float = 3.0) -> None:
        self.timeout = float(timeout)
        self._sock: pynng.Pair1 | None = None
        self._transfer: DataTransfer | None = None

    # -- connection ------------------------------------------------------
    def connect(self) -> "UniAudioClient":
        if self._sock is not None:
            return self
        transfer = DataTransfer(is_host=False)
        try:
            transfer.connect()
        except Exception as exc:  # endpoint not published -> backend is not running
            raise ApiError(f"UNI Audio backend is not running ({exc})") from exc
        sock = transfer.sock
        assert sock is not None
        sock.recv_timeout = int(self.timeout * 1000)
        sock.send_timeout = int(self.timeout * 1000)
        self._transfer, self._sock = transfer, sock
        return self

    def close(self) -> None:
        if self._transfer is not None:
            self._transfer.close(unlink=False)
        self._transfer = self._sock = None

    def __enter__(self) -> "UniAudioClient":
        return self.connect()

    def __exit__(self, *exc: Any) -> None:
        self.close()

    # -- low level -------------------------------------------------------
    def _request(self, message: dict[str, Any], want: tuple[str, ...]) -> dict[str, Any]:
        sock = self._sock
        if sock is None:
            raise ApiError("not connected")
        request_id = message["id"]
        raw = json.dumps(message, ensure_ascii=False).encode("utf-8")
        deadline = time.monotonic() + self.timeout
        # The dialer connects asynchronously: retry the first send briefly.
        while True:
            try:
                sock.send(raw)
                break
            except pynng.Timeout:
                if time.monotonic() > deadline:
                    raise ApiError("backend does not respond") from None
        while time.monotonic() < deadline:
            try:
                reply = sock.recv()
            except pynng.Timeout:
                break
            if len(reply) > MAX_MESSAGE_BYTES:
                continue
            try:
                payload = json.loads(reply.decode("utf-8"))
            except ValueError:
                continue
            if isinstance(payload, dict) and payload.get("id") == request_id and payload.get("kind") in want + ("error",):
                if payload.get("kind") == "error":
                    raise ApiError(str((payload.get("data") or {}).get("message") or "error"))
                return payload
        raise ApiError("timed out waiting for the backend")

    def command(self, name: str, **data: Any) -> dict[str, Any]:
        """Send a command and return the backend's acknowledgement."""
        reply = self._request(protocol.command(name, data, request_id=uuid.uuid4().hex), ("ack",))
        body = reply.get("data") or {}
        if not body.get("ok", True):
            raise ApiError(str(body.get("message") or f"{name} failed"))
        return body

    def state(self) -> dict[str, Any]:
        """Full player state snapshot (queue, transport, settings...)."""
        reply = self._request(protocol.command("request_state", {}, request_id=uuid.uuid4().hex), ("state",))
        return reply.get("data") or {}

    # -- conveniences ----------------------------------------------------
    def play(self) -> dict[str, Any]: return self.command("play")
    def pause(self) -> dict[str, Any]: return self.command("pause")
    def toggle(self) -> dict[str, Any]: return self.command("toggle")
    def stop(self) -> dict[str, Any]: return self.command("stop")
    def next(self) -> dict[str, Any]: return self.command("next")
    def previous(self) -> dict[str, Any]: return self.command("previous")
    def seek(self, seconds: float) -> dict[str, Any]: return self.command("seek", position=float(seconds))
    def set_volume(self, volume: float) -> dict[str, Any]: return self.command("set_volume", value=float(volume))
    def set_speed(self, speed: float) -> dict[str, Any]: return self.command("set_speed", value=float(speed))
    def set_repeat(self, mode: str) -> dict[str, Any]: return self.command("set_repeat", mode=mode)
    def set_shuffle(self, enabled: bool) -> dict[str, Any]: return self.command("set_shuffle", enabled=bool(enabled))
    def open_paths(self, paths: list[str]) -> dict[str, Any]: return self.command("open_paths", paths=list(paths))
    def play_index(self, index: int) -> dict[str, Any]: return self.command("play_index", index=int(index))
