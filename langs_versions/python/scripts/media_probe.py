"""Live diagnostics for headset / keyboard media buttons (Windows).

    python scripts/media_probe.py

Press the buttons on the headset (play/pause, next, previous) and watch what
arrives.  Each line shows the time, the action and the channel that delivered
it: ``smtc`` (Bluetooth/AVRCP through the Windows media session) or ``hotkey``
(a keyboard media key).  Stop with Ctrl+C and send the output if buttons
misbehave.  Close the player's backend first so the two do not compete.
"""

from __future__ import annotations

import logging
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from uni_audio.media_keys import MediaKeyService  # noqa: E402


class _FakeController:
    def __init__(self) -> None:
        self.playing = False

    def build_state(self) -> dict:
        return {
            "status": "playing" if self.playing else "paused",
            "track": {"title": "UNI Audio probe", "artist": "media buttons test"},
            "position": 0.0,
            "speed": 1.0,
            "volume": 0.8,
            "repeat": "off",
            "shuffle": False,
        }


def main() -> int:
    logging.basicConfig(level=logging.DEBUG, format="%(asctime)s %(levelname)s %(message)s")
    controller = _FakeController()
    service = MediaKeyService(controller, enabled=True)
    service.start()
    print("active:", service.active)
    print("Press headset buttons. Ctrl+C to stop.\n")
    started = time.monotonic()
    try:
        while True:
            for action in service.poll():
                if action == "toggle":
                    controller.playing = not controller.playing
                print(f"[{time.monotonic() - started:7.2f}s] action={action} -> state={'playing' if controller.playing else 'paused'}")
                service.notify_state(force=True)
            service.notify_state()
            time.sleep(0.03)
    except KeyboardInterrupt:
        pass
    finally:
        service.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
