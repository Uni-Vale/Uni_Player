"""Cover art helpers: extract the picture, change it in the audio file itself.

Changing the cover (right-click menu) rewrites the *embedded picture of the
original audio file* with ``mutagen``.  Because that is destructive, the first
time a file is modified its original embedded picture is saved to the
application's config directory, so "restore original" can put it back.

For formats whose tags cannot be written (video containers, raw ADTS, ...) or
files that are read-only, the change falls back to a *player-only override*: a
custom picture or a "no cover" marker stored in the config directory, keyed by
the track path, which is honoured whenever metadata is read.
"""

from __future__ import annotations

from .i18n import tr

import base64
import hashlib
import io
import json
import logging
import os
import struct
from dataclasses import dataclass
from pathlib import Path

import av
from PIL import Image

from .paths import config_dir

log = logging.getLogger(__name__)

MAX_COVER_BYTES = 25 * 1024 * 1024
MAX_HISTORY = 60
# bare streams have no place for a picture: never write tags into them
_RAW_STREAMS = (".aac", ".adts", ".ac3", ".eac3")
_FOLDER_COVERS = ("cover.jpg", "cover.jpeg", "cover.png", "folder.jpg", "folder.png", "front.jpg")
_EXT_BY_FORMAT = {"JPEG": ".jpg", "PNG": ".png", "WEBP": ".webp", "BMP": ".bmp", "GIF": ".gif"}


def _store() -> Path:
    path = config_dir() / "covers"
    path.mkdir(parents=True, exist_ok=True)
    return path


def _key(track_path: str) -> str:
    normalized = os.path.normcase(os.path.abspath(track_path))
    return hashlib.sha1(normalized.encode("utf-8", "surrogatepass")).hexdigest()


def _custom_files(track_path: str) -> list[Path]:
    return sorted(_store().glob(_key(track_path) + ".*"))


def _marker(track_path: str) -> Path:
    return _store() / (_key(track_path) + ".none")


def history_file() -> Path:
    return _store() / "history.json"


def history() -> list[dict]:
    """Pictures applied on this PC, newest first: ``{"path": str, "crop": [x, y, w, h] | None}``."""
    try:
        items = json.loads(history_file().read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return []
    return [i for i in items if isinstance(i, dict) and isinstance(i.get("path"), str)] if isinstance(items, list) else []


def remember(image_path: str, crop: "list[float] | None" = None) -> None:
    entry = {"path": os.path.abspath(image_path), "crop": [float(v) for v in crop] if crop else None}
    items = [entry] + [i for i in history() if i != entry]
    try:
        history_file().write_text(json.dumps(items[:MAX_HISTORY], ensure_ascii=False), encoding="utf-8")
    except OSError:
        log.warning("Cover history could not be saved", exc_info=True)


def get_override(track_path: str) -> tuple[str, Path | None] | None:
    """``("custom", file)``, ``("removed", None)`` or ``None`` (no override)."""
    try:
        for file in _custom_files(track_path):
            if file.suffix != ".none":
                return "custom", file
        if _marker(track_path).exists():
            return "removed", None
    except OSError:
        log.debug("Cover override lookup failed", exc_info=True)
    return None


def _clear(track_path: str) -> None:
    for file in _custom_files(track_path):
        try:
            file.unlink()
        except OSError:
            pass


def set_custom(track_path: str, image_path: str, crop: "list[float] | None" = None) -> None:
    """Use ``image_path`` as the cover of ``track_path`` (validated, copied)."""
    source = Path(image_path)
    if not source.is_file():
        raise ValueError(tr("Файл изображения не найден"))
    if source.stat().st_size > MAX_COVER_BYTES:
        raise ValueError(tr("Изображение слишком большое (максимум 25 МБ)"))
    data = crop_image_bytes(source.read_bytes(), crop)
    try:
        with Image.open(io.BytesIO(data)) as image:
            image.load()
            fmt = (image.format or "PNG").upper()
    except Exception as exc:
        raise ValueError(tr("Не удалось прочитать изображение")) from exc
    ext = _EXT_BY_FORMAT.get(fmt)
    if ext is None:  # unusual format: normalise to PNG
        buffer = io.BytesIO()
        with Image.open(io.BytesIO(data)) as image:
            image.convert("RGBA").save(buffer, format="PNG")
        data, ext = buffer.getvalue(), ".png"
    _clear(track_path)
    try:
        _marker(track_path).unlink()
    except OSError:
        pass
    (_store() / (_key(track_path) + ext)).write_bytes(data)


def remove(track_path: str) -> None:
    """Hide the cover of this track (embedded and folder art alike)."""
    _clear(track_path)
    _marker(track_path).write_bytes(b"")


def reset(track_path: str) -> None:
    """Drop any override and fall back to the original (embedded/folder) art."""
    _clear(track_path)
    try:
        _marker(track_path).unlink()
    except OSError:
        pass


def _embedded_bytes(track_path: str) -> bytes | None:
    container = av.open(track_path)
    try:
        attached = int(av.stream.Disposition.attached_pic)
        for stream in container.streams.video:
            try:
                disposition = int(getattr(stream, "disposition", 0) or 0)
            except (TypeError, ValueError):
                disposition = 0
            if not (disposition & attached):
                continue
            for packet in container.demux(stream):
                data = bytes(packet)
                if data:
                    return data
    finally:
        try:
            container.close()
        except Exception:
            pass
    return None


def original_cover(track_path: str) -> tuple[bytes, str] | None:
    """The picture as stored (custom > embedded > folder), with a file extension."""
    override = get_override(track_path)
    if override is not None:
        kind, file = override
        if kind == "removed" or file is None:
            return None
        return file.read_bytes(), file.suffix
    data = None
    try:
        data = _embedded_bytes(track_path)
    except Exception:
        log.debug("Embedded cover read failed", exc_info=True)
    if data:
        return data, _guess_ext(data)
    folder = Path(track_path).parent
    for name in _FOLDER_COVERS:
        candidate = folder / name
        try:
            if candidate.is_file():
                return candidate.read_bytes(), candidate.suffix.lower() or ".jpg"
        except OSError:
            continue
    return None


def _guess_ext(data: bytes) -> str:
    try:
        with Image.open(io.BytesIO(data)) as image:
            return _EXT_BY_FORMAT.get((image.format or "").upper(), ".jpg")
    except Exception:
        return ".jpg"


def export_cover(track_path: str, destination: str) -> Path:
    found = original_cover(track_path)
    if found is None:
        raise ValueError(tr("У трека нет обложки"))
    data, ext = found
    dest = Path(destination)
    if dest.suffix.lower() not in (".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif"):
        dest = dest.with_name(dest.name + ext)
    if os.path.normcase(os.path.abspath(dest)) == os.path.normcase(os.path.abspath(track_path)):
        raise ValueError(tr("Нельзя перезаписать исходный файл"))
    dest.write_bytes(data)
    return dest


# ---------------------------------------------------------------------------
# Writing the picture into the audio file
# ---------------------------------------------------------------------------


class CoverWriteError(Exception):
    """The picture could not be written into / removed from the audio file."""


@dataclass(slots=True)
class CoverResult:
    #: ``"file"`` - the audio file itself was changed, ``"player"`` - only the
    #: player-side override was stored (``reason`` says why).
    mode: str
    reason: str = ""


def crop_image_bytes(data: bytes, crop: "tuple[float, float, float, float] | list[float] | None") -> bytes:
    """Crop ``data`` to ``crop`` = (x, y, w, h) as fractions of the image (0..1).

    The result is re-encoded in memory (JPEG stays JPEG, everything else PNG);
    the original file is never touched.
    """
    if not crop:
        return data
    try:
        x, y, w, h = (float(v) for v in crop)
    except (TypeError, ValueError) as exc:
        raise ValueError(tr("Некорректная область кадрирования")) from exc
    try:
        with Image.open(io.BytesIO(data)) as image:
            image.load()
            fmt = (image.format or "").upper()
            width, height = image.size
            left = max(0, min(width - 1, int(round(x * width))))
            top = max(0, min(height - 1, int(round(y * height))))
            right = max(left + 1, min(width, int(round((x + w) * width))))
            bottom = max(top + 1, min(height, int(round((y + h) * height))))
            if (left, top, right, bottom) == (0, 0, width, height):
                return data
            cropped = image.crop((left, top, right, bottom))
            buffer = io.BytesIO()
            if fmt == "JPEG" and cropped.mode in ("RGB", "L"):
                cropped.save(buffer, format="JPEG", quality=95, subsampling=0)
            else:
                cropped.convert("RGBA" if "A" in cropped.getbands() else "RGB").save(buffer, format="PNG")
            return buffer.getvalue()
    except ValueError:
        raise
    except Exception as exc:
        raise ValueError(tr("Не удалось прочитать изображение")) from exc


def load_picture(image_path: str | os.PathLike[str], crop: "list[float] | None" = None) -> bytes:
    """Read an image file, validate it and return JPEG/PNG bytes for tagging."""
    source = Path(image_path)
    if not source.is_file():
        raise ValueError(tr("Файл изображения не найден"))
    if source.stat().st_size > MAX_COVER_BYTES:
        raise ValueError(tr("Изображение слишком большое (максимум 25 МБ)"))
    return _picture_bytes(crop_image_bytes(source.read_bytes(), crop))[0]


def _picture_bytes(data: bytes) -> tuple[bytes, str, int, int]:
    """``(bytes, mime, width, height)``; anything but JPEG/PNG becomes PNG."""
    try:
        with Image.open(io.BytesIO(data)) as image:
            image.load()
            fmt = (image.format or "").upper()
            width, height = image.size
            if fmt == "JPEG" and image.mode in ("RGB", "L"):
                return data, "image/jpeg", width, height
            if fmt == "PNG":
                return data, "image/png", width, height
            buffer = io.BytesIO()
            image.convert("RGBA" if "A" in image.getbands() else "RGB").save(buffer, format="PNG")
            return buffer.getvalue(), "image/png", width, height
    except Exception as exc:
        raise ValueError(tr("Не удалось прочитать изображение")) from exc


def write_embedded(path: str | os.PathLike[str], data: bytes | None) -> bool:
    """Embed ``data`` as the front cover of ``path``; ``None`` removes covers.

    Returns ``True`` when the file was modified.  Raises :class:`CoverWriteError`
    for an unsupported format or a file that cannot be written.  The caller must
    make sure nothing else keeps the file open for reading (the player's
    decoder is released first).
    """
    try:
        import mutagen
        from mutagen.apev2 import APEv2File, APEValue, BINARY
        from mutagen.asf import ASF, ASFByteArrayAttribute
        from mutagen.flac import FLAC, Picture
        from mutagen.id3 import APIC, ID3
        from mutagen.mp3 import MP3
        from mutagen.mp4 import MP4, MP4Cover
        from mutagen.ogg import OggFileType
    except ImportError as exc:
        raise CoverWriteError(tr("не установлен пакет mutagen (pip install mutagen)")) from exc

    name = os.fspath(path)
    picture = _picture_bytes(data) if data else None
    if Path(name).suffix.lower() in _RAW_STREAMS:
        raise CoverWriteError(tr("формат {fmt} не поддерживает встроенные обложки", fmt=Path(name).suffix))
    try:
        audio = mutagen.File(name)
    except Exception as exc:
        raise CoverWriteError(tr("не удалось открыть файл для записи тегов ({error})", error=exc)) from exc
    if audio is None:
        raise CoverWriteError(tr("формат {fmt} не поддерживает встроенные обложки", fmt=Path(name).suffix or tr("файла")))

    def flac_picture() -> Picture:
        body, mime, width, height = picture  # type: ignore[misc]
        pic = Picture()
        pic.type = 3  # front cover
        pic.mime = mime
        pic.desc = ""
        pic.width, pic.height, pic.depth = width, height, 24
        pic.data = body
        return pic

    changed = True
    try:
        if isinstance(audio, FLAC):
            changed = bool(audio.pictures) or picture is not None
            audio.clear_pictures()
            if picture is not None:
                audio.add_picture(flac_picture())
            if changed:
                audio.save()
        elif isinstance(audio, MP4):
            had = audio.tags is not None and "covr" in audio.tags
            changed = had or picture is not None
            if audio.tags is None and picture is not None:
                audio.add_tags()
            if had:
                del audio["covr"]
            if picture is not None:
                body, mime, _, _ = picture
                fmt = MP4Cover.FORMAT_PNG if mime == "image/png" else MP4Cover.FORMAT_JPEG
                audio["covr"] = [MP4Cover(body, imageformat=fmt)]
            if changed:
                audio.save()
        elif isinstance(audio, OggFileType):
            keys = [k for k in ("metadata_block_picture", "coverart", "coverartmime") if audio.tags is not None and k in audio.tags]
            changed = bool(keys) or picture is not None
            if audio.tags is None and picture is not None:
                audio.add_tags()
            for key in keys:
                del audio[key]
            if picture is not None:
                audio["metadata_block_picture"] = [base64.b64encode(flac_picture().write()).decode("ascii")]
            if changed:
                audio.save()
        elif isinstance(audio, ASF):
            had = audio.tags is not None and "WM/Picture" in audio.tags
            changed = had or picture is not None
            if had:
                del audio.tags["WM/Picture"]
            if picture is not None:
                body, mime, _, _ = picture
                packed = (
                    struct.pack("<bI", 3, len(body))
                    + mime.encode("utf-16-le") + b"\x00\x00"
                    + b"\x00\x00"  # empty description
                    + body
                )
                audio["WM/Picture"] = [ASFByteArrayAttribute(packed)]
            if changed:
                audio.save()
        elif isinstance(audio, APEv2File):
            keys = [k for k in (audio.tags or {}) if str(k).lower().startswith("cover art")]
            changed = bool(keys) or picture is not None
            if audio.tags is None and picture is not None:
                audio.add_tags()
            for key in keys:
                del audio.tags[key]
            if picture is not None:
                body, mime, _, _ = picture
                ext = "png" if mime == "image/png" else "jpg"
                audio["Cover Art (Front)"] = APEValue(f"cover.{ext}".encode() + b"\x00" + body, BINARY)
            if changed:
                audio.save()
        elif isinstance(audio, MP3) or isinstance(getattr(audio, "tags", None), ID3) or _is_id3_container(audio):
            tags = audio.tags
            had = tags is not None and bool(tags.getall("APIC"))
            changed = had or picture is not None
            if tags is None and picture is not None:
                audio.add_tags()
                tags = audio.tags
            if had:
                tags.delall("APIC")
            if picture is not None:
                body, mime, _, _ = picture
                tags.add(APIC(encoding=3, mime=mime, type=3, desc="Cover", data=body))
            if changed:
                if isinstance(audio, MP3):
                    audio.save(v2_version=3)  # ID3v2.3: understood by every player/Explorer
                else:
                    audio.save()
        else:
            raise CoverWriteError(tr("формат {fmt} не поддерживает встроенные обложки", fmt=Path(name).suffix or tr("файла")))
    except CoverWriteError:
        raise
    except PermissionError as exc:
        raise CoverWriteError(tr("файл защищён от записи или занят другой программой")) from exc
    except OSError as exc:
        raise CoverWriteError(tr("ошибка записи ({error})", error=exc.strerror or exc)) from exc
    except Exception as exc:
        raise CoverWriteError(tr("не удалось записать теги ({error})", error=exc)) from exc
    return changed


def _is_id3_container(audio: object) -> bool:
    try:
        from mutagen.aiff import AIFF
        from mutagen.wave import WAVE
    except ImportError:
        return False
    return isinstance(audio, (AIFF, WAVE))


# ---------------------------------------------------------------------------
# Backup of the original embedded picture (so "restore original" can undo)
# ---------------------------------------------------------------------------


def _backup_files(track_path: str) -> list[Path]:
    return sorted(_store().glob(_key(track_path) + "_orig.*"))


def has_backup(track_path: str) -> bool:
    try:
        return bool(_backup_files(track_path))
    except OSError:
        return False


def _make_backup(track_path: str) -> bool:
    """Remember the file's original embedded picture.  ``True`` if created now."""
    if has_backup(track_path):
        return False
    data = None
    try:
        data = _embedded_bytes(track_path)
    except Exception:
        log.debug("Embedded cover backup read failed", exc_info=True)
    base = _store() / (_key(track_path) + "_orig")
    if data:
        base.with_suffix(_guess_ext(data)).write_bytes(data)
    else:
        base.with_suffix(".none").write_bytes(b"")
    return True


def _read_backup(track_path: str) -> tuple[bool, bytes | None]:
    files = _backup_files(track_path)
    if not files:
        return False, None
    file = files[0]
    return True, (None if file.suffix == ".none" else file.read_bytes())


def _drop_backup(track_path: str) -> None:
    for file in _backup_files(track_path):
        try:
            file.unlink()
        except OSError:
            pass


# ---------------------------------------------------------------------------
# Operations used by the controller (run with the decoder's file handle released)
# ---------------------------------------------------------------------------


def apply_set(track_path: str, image_path: str, crop: "list[float] | None" = None) -> CoverResult:
    """Use ``image_path`` as the cover, written into the audio file if possible.

    ``crop`` (x, y, w, h as fractions) is applied to the in-memory copy that is
    embedded or cached; the picked image file itself is never modified.
    """
    data = load_picture(image_path, crop)
    created = False
    try:
        created = _make_backup(track_path)
        write_embedded(track_path, data)
    except CoverWriteError as exc:
        if created:
            _drop_backup(track_path)
        set_custom(track_path, image_path, crop)
        remember(image_path, crop)
        return CoverResult("player", str(exc))
    remember(image_path, crop)
    try:
        readable = _embedded_bytes(track_path) is not None
    except Exception:
        readable = False
    if not readable:  # written, but the player cannot read it back
        set_custom(track_path, image_path, crop)
        return CoverResult("player", tr("обложка из этого файла не читается"))
    reset(track_path)  # the file's own cover is used from now on
    return CoverResult("file")


def apply_remove(track_path: str) -> CoverResult:
    """Remove the cover: from the audio file if possible, always hide folder art."""
    created = False
    result = CoverResult("file")
    try:
        created = _make_backup(track_path)
        write_embedded(track_path, None)
    except CoverWriteError as exc:
        if created:
            _drop_backup(track_path)
        result = CoverResult("player", str(exc))
    remove(track_path)  # marker: also keeps a cover.jpg next to the file hidden
    return result


def apply_reset(track_path: str) -> CoverResult:
    """Restore the original picture (into the file when a backup exists)."""
    result = CoverResult("player")
    exists, data = _read_backup(track_path)
    if exists:
        try:
            write_embedded(track_path, data)
        except CoverWriteError as exc:
            result = CoverResult("player", str(exc))  # backup stays for a retry
        else:
            _drop_backup(track_path)
            result = CoverResult("file")
    reset(track_path)
    return result

