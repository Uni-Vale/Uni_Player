"""Media extensions offered in the file dialogs and the folder write probe (doctor)."""
from __future__ import annotations

from ..i18n import tr

import os
from pathlib import Path

IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif"}
AUDIO_EXTS = {
    ".wav", ".flac", ".mp3", ".ogg", ".opus", ".m4a", ".aac", ".wma", ".aiff", ".aif",
    ".ape", ".mp4", ".mkv", ".webm", ".mov",
}


def probe_folder(folder: str) -> list[tuple[str, bool, str]]:
    """Try create / write / rename / delete in ``folder``; report each stage."""
    results: list[tuple[str, bool, str]] = []
    probe = os.path.join(folder, f"uni-audio-write-test-{os.getpid()}.tmp")
    renamed = probe + ".r"

    def describe(exc: OSError) -> str:
        code = getattr(exc, "winerror", None) or exc.errno
        return tr("{reason} (код {code})", reason=exc.strerror or exc, code=code)

    handle = None
    try:
        handle = open(probe, "wb")
        results.append(("создание", True, ""))
    except OSError as exc:
        results.append(("создание", False, describe(exc)))
        return results
    try:
        handle.write(b"test")
        handle.close()
        results.append(("запись", True, ""))
    except OSError as exc:
        results.append(("запись", False, describe(exc)))
    current = probe
    try:
        os.replace(probe, renamed)
        current = renamed
        results.append(("переименование", True, ""))
    except OSError as exc:
        results.append(("переименование", False, describe(exc)))
    try:
        os.remove(current)
        results.append(("удаление", True, ""))
    except OSError as exc:
        results.append(("удаление", False, describe(exc)))
    return results
