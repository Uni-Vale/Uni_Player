"""File dialogs of the player, shown by the Uni_GUI shell.

QML calls these slots (context object ``dialogs``); the picked paths go back to
the bridge.
"""
from __future__ import annotations

import os
from typing import Any

from PySide6.QtCore import Property, QObject, QUrl, Signal, Slot

from ..i18n import tr
from .fs_browser import AUDIO_EXTS, IMAGE_EXTS

EXPORT_TYPES = (("MP3 320 kbps", "mp3"), ("FLAC без потерь", "flac"), ("WAV", "wav"))


class Dialogs(QObject):
    cropRequested = Signal(str)     # a picture was chosen as the cover: show the crop dialog
    aboutRequested = Signal()       # raised by the settings panel, shown by the page

    def __init__(self, app: Any, bridge: Any, *, open_playlist: bool = False) -> None:
        super().__init__()
        self._app, self._bridge = app, bridge
        self._open_playlist = bool(open_playlist)

    openPlaylist = Property(bool, lambda self: self._open_playlist, constant=True)

    @Slot()
    def browseFiles(self) -> None:
        self._app.pick_files(
            self._open, title=tr("Открыть аудио или видео"), confirm=tr("Открыть"),
            types={tr("Аудио и видео"): sorted(AUDIO_EXTS)}, folder=self._bridge.lastDir("queue"))

    @Slot()
    def browseFolder(self) -> None:
        self._app.pick_folder(
            self._open, title=tr("Добавить папку с музыкой"), confirm=tr("Выбрать эту папку"),
            folder=self._bridge.lastDir("queue"))

    @Slot()
    def browseExport(self) -> None:
        suggestion = QUrl(self._bridge.exportSuggestion()).toLocalFile()

        def done(result: Any) -> None:
            if result:
                self._bridge.exportAudio(result.path, os.path.splitext(result.path)[1].lstrip("."))

        self._app.pick_save(
            done, title=tr("Сохранить трек с текущей скоростью и эффектами"), confirm=tr("Сохранить"),
            types={tr(label): [ext] for label, ext in EXPORT_TYPES},
            folder=os.path.dirname(suggestion), name=os.path.basename(suggestion))

    @Slot()
    def browseCoverSave(self) -> None:
        suggestion = QUrl(self._bridge.coverSuggestion()).toLocalFile()

        def done(result: Any) -> None:
            if result:
                self._bridge.exportCover(result.path)

        self._app.pick_save(
            done, title=tr("Сохранить обложку"), confirm=tr("Сохранить"),
            folder=os.path.dirname(suggestion), name=os.path.basename(suggestion))

    @Slot()
    def browseCoverPick(self) -> None:
        def done(result: Any) -> None:
            if result:
                self.cropRequested.emit(result.path)

        self._app.pick_file(
            done, title=tr("Выбрать обложку"), confirm=tr("Выбрать"),
            types={tr("Изображения"): sorted(IMAGE_EXTS)}, folder=self._bridge.lastDir("cover"))

    def _open(self, result: Any) -> None:
        if result:
            self._bridge.openPaths(list(result.paths))
