"""Edit text tags (title / artist / album) and the file name of a track."""

from __future__ import annotations

from .i18n import tr

import logging
import os
import re
from pathlib import Path

log = logging.getLogger(__name__)

_BAD_NAME_CHARS = re.compile(r'[<>:"/\\|?*\x00-\x1f]')
_RESERVED = {"con", "prn", "aux", "nul", *(f"com{i}" for i in range(1, 10)), *(f"lpt{i}" for i in range(1, 10))}


class TagWriteError(Exception):
    """The container does not support tags or the file cannot be written."""


def sanitize_stem(name: str) -> str:
    """A safe file-name stem (no path separators, reserved names or edge dots)."""
    stem = _BAD_NAME_CHARS.sub("_", name or "").strip().strip(".")
    if stem.lower() in _RESERVED:
        stem = f"_{stem}"
    return stem[:180]


def read_editable(path: str) -> dict[str, object]:
    """Current tag values and whether the container accepts tag writes."""
    result: dict[str, object] = {"title": "", "artist": "", "album": "", "tags_supported": False}
    try:
        import mutagen

        audio = mutagen.File(path, easy=True)
    except Exception:
        return result
    if audio is None:
        return result
    result["tags_supported"] = _supports_tags(audio)
    tags = getattr(audio, "tags", None)
    if tags is not None:
        for key in ("title", "artist", "album"):
            try:
                values = tags.get(key)
            except Exception:
                values = None
            if values:
                result[key] = str(values[0] if isinstance(values, (list, tuple)) else values)
    return result


def _supports_tags(audio: object) -> bool:
    # Raw ADTS/AC3/video containers either have no tag class or reject add_tags.
    name = type(audio).__name__.lower()
    return not any(token in name for token in ("adts", "ac3", "aac", "mpeg4video", "asf"))


def write_tags(path: str, *, title: str | None, artist: str | None, album: str | None) -> None:
    """Write the given (non-``None``) text tags into ``path``."""
    wanted = {k: v for k, v in (("title", title), ("artist", artist), ("album", album)) if v is not None}
    if not wanted:
        return
    try:
        import mutagen

        audio = mutagen.File(path, easy=True)
    except Exception as exc:
        raise TagWriteError(tr("Не удалось открыть файл для записи тегов")) from exc
    if audio is None or not _supports_tags(audio):
        raise TagWriteError(tr("Этот формат не поддерживает теги"))
    if not os.access(path, os.W_OK):
        raise TagWriteError(tr("Файл защищён от записи"))
    try:
        if getattr(audio, "tags", None) is None:
            audio.add_tags()
        for key, value in wanted.items():
            if value:
                audio[key] = [value]
            elif key in audio:
                del audio[key]
        audio.save()
    except TagWriteError:
        raise
    except Exception as exc:
        log.warning("Tag write failed for %s: %s", path, exc)
        raise TagWriteError(tr("Не удалось записать теги: {error}", error=exc)) from exc


def rename_file(path: str, new_stem: str) -> str:
    """Rename ``path`` keeping its extension; returns the new path."""
    source = Path(path)
    stem = sanitize_stem(new_stem)
    if not stem:
        raise ValueError(tr("Имя файла не может быть пустым"))
    target = source.with_name(stem + source.suffix)
    if target == source:
        return str(source)
    if target.exists() and os.path.normcase(str(target)) != os.path.normcase(str(source)):
        raise ValueError(tr("Файл с таким именем уже существует"))
    os.replace(source, target)
    return str(target)
