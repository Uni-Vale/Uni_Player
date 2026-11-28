"""File-system helper behind the in-app file browser (``BrowserDialog.qml``).

The native Windows dialog refuses locations such as the Desktop for some
accounts and cannot be themed.  This tiny QObject lists folders itself, so the
player can show thumbnails and report *why* a folder is not usable.
"""
from __future__ import annotations

from ..i18n import tr

import os
import string
import tempfile
from pathlib import Path
from typing import Any

from PySide6.QtCore import QObject, QStandardPaths, QUrl, Slot

IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif"}
AUDIO_EXTS = {
    ".wav", ".flac", ".mp3", ".ogg", ".opus", ".m4a", ".aac", ".wma", ".aiff", ".aif",
    ".ape", ".mp4", ".mkv", ".webm", ".mov",
}
MAX_ENTRIES = 4000
_SL = QStandardPaths.StandardLocation


def _norm(path: str) -> str:
    return os.path.normpath(path) if path else ""


def _url(path: str) -> str:
    return QUrl.fromLocalFile(path).toString()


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


class FileBrowser(QObject):
    """Slots return plain dicts/lists, so QML needs no custom model."""

    @Slot(result="QVariantList")
    def places(self) -> list[dict[str, str]]:
        items: list[dict[str, str]] = []
        seen: set[str] = set()

        def add(name: str, path: str | None, icon: str) -> None:
            if path and os.path.isdir(path) and _norm(path).lower() not in seen:
                seen.add(_norm(path).lower())
                items.append({"name": name, "path": _norm(path), "icon": icon})

        std = QStandardPaths.writableLocation
        add(tr("Музыка"), std(_SL.MusicLocation), "music")
        add(tr("Загрузки"), std(_SL.DownloadLocation), "download")
        add(tr("Рабочий стол"), std(_SL.DesktopLocation), "folder")
        add(tr("Документы"), std(_SL.DocumentsLocation), "folder")
        add(tr("Изображения"), std(_SL.PicturesLocation), "image")
        add(tr("Видео"), std(_SL.MoviesLocation), "folder")
        add(tr("Домашняя папка"), str(Path.home()), "folder")
        if os.name == "nt":
            for letter in string.ascii_uppercase:
                add(tr("Диск {letter}:", letter=letter), f"{letter}:\\", "drive")
        else:
            add(tr("Корень"), "/", "drive")
        return items

    @Slot(str, result=str)
    def parentOf(self, path: str) -> str:
        path = _norm(path)
        parent = os.path.dirname(path.rstrip("\\/")) if path else ""
        return parent if parent and parent != path else ""

    @Slot(str, result=str)
    def startFolder(self, preferred: str) -> str:
        for candidate in (preferred, QStandardPaths.writableLocation(_SL.MusicLocation), str(Path.home())):
            if candidate and os.path.isdir(candidate):
                return _norm(candidate)
        return _norm(tempfile.gettempdir())

    @Slot(str, str, bool, result="QVariantMap")
    def list(self, path: str, kind: str, dirs_only: bool) -> dict[str, Any]:
        """``kind``: ``audio``, ``image`` or ``all`` (files are filtered, folders always shown)."""
        path = _norm(path)
        result: dict[str, Any] = {"path": path, "parent": self.parentOf(path), "entries": [], "error": "", "truncated": False}
        exts = AUDIO_EXTS if kind == "audio" else IMAGE_EXTS if kind == "image" else None
        folders: list[dict[str, Any]] = []
        files: list[dict[str, Any]] = []
        try:
            with os.scandir(path) as it:
                for entry in it:
                    if len(folders) + len(files) >= MAX_ENTRIES:
                        result["truncated"] = True
                        break
                    try:
                        name = entry.name
                        if name.startswith(".") and os.name != "nt":
                            continue
                        is_dir = entry.is_dir()
                        if is_dir:
                            folders.append({"name": name, "path": entry.path, "dir": True, "image": False, "size": 0})
                            continue
                        if dirs_only:
                            continue
                        ext = os.path.splitext(name)[1].lower()
                        if exts is not None and ext not in exts:
                            continue
                        files.append({
                            "name": name, "path": entry.path, "dir": False,
                            "image": ext in IMAGE_EXTS, "size": entry.stat().st_size,
                            "url": _url(entry.path),
                        })
                    except OSError:
                        continue
        except PermissionError:
            result["error"] = tr("Нет доступа к этой папке")
        except FileNotFoundError:
            result["error"] = tr("Папка не найдена")
        except OSError as exc:
            result["error"] = tr("Не удалось прочитать папку: {error}", error=exc.strerror or exc)
        key = lambda e: e["name"].lower()
        result["entries"] = sorted(folders, key=key) + sorted(files, key=key)
        return result

    @Slot(str, result=str)
    def checkWritable(self, folder: str) -> str:
        """Empty string if a file can be created in ``folder``; else a Russian reason.

        Only *creating and writing* a file is required (the exporter does exactly
        that).  Failing to delete the probe is not an error here.
        """
        folder = _norm(folder)
        if not folder or not os.path.isdir(folder):
            return tr("Папка не существует")
        stages = probe_folder(folder)
        failed = next((st for st in stages if st[0] in ("создание", "запись") and not st[1]), None)
        if failed is None:
            return ""
        from ..security import LOW_INTEGRITY_HELP, is_low_integrity

        if is_low_integrity():
            return LOW_INTEGRITY_HELP
        return tr("Нельзя создать файл в этой папке: {reason}", reason=failed[2])

    @Slot(str, result=bool)
    def exists(self, path: str) -> bool:
        return os.path.exists(_norm(path))

    @Slot(str, str, result=str)
    def join(self, folder: str, name: str) -> str:
        name = "".join("_" if ch in '<>:"/\\|?*' or ord(ch) < 32 else ch for ch in name).strip(" .")
        return os.path.join(_norm(folder), name) if name else ""

    @Slot(str, result=str)
    def toUrl(self, path: str) -> str:
        return _url(_norm(path))

    @Slot(str, result=str)
    def fromUrl(self, url: str) -> str:
        if url.startswith("file:"):
            return _norm(QUrl(url).toLocalFile())
        return _norm(url)

    @Slot(str, result=str)
    def dirname(self, path: str) -> str:
        return os.path.dirname(_norm(path))

    @Slot(str, result=str)
    def basename(self, path: str) -> str:
        return os.path.basename(_norm(path))
