"""Backend controller: the single source of truth for playback state.

All state mutation happens on the backend's Qt/main thread.  IPC threads only
enqueue commands; the publisher thread only reads immutable snapshots.  That
keeps the complex queue/auto-advance/repeat logic race-free and easy to follow.

The controller also owns a small directory scanner thread pool so dropping a
large folder never blocks IPC or the tray.
"""

from __future__ import annotations

import logging
import os
import queue
import random
import threading
import time
from concurrent.futures import Future, ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from .audio_engine import AudioEngine
from .constants import DEFAULT_FADE_MS, MAX_QUEUE_ITEMS, SUPPORTED_MEDIA_EXTENSIONS
from .events import EngineEvent
from . import covers, exporter
from .library import FolderChange, FolderWatcher, ScannedTrack, group_label, path_key, sort_key, walk_folder
from . import tags as tags_mod
from .metadata import TrackInfo, read_track_info
from .i18n import normalize as _norm_lang, set_language, tr
from .protocol import backend_identity
from .styles import effective_app
from .settings import SettingsStore
from .stream_server import StreamHub

log = logging.getLogger(__name__)


@dataclass(slots=True)
class QueueItem:
    path: str
    title: str = ""
    artist: str = ""
    duration: float = 0.0
    root: str = ""      # watched folder this track came from ("" = dropped file)
    rel_dir: str = ""   # its folder relative to ``root`` ("" = directly in root)
    missing: bool = False

    @property
    def group(self) -> str:
        return group_label(self.rel_dir)

    def to_dict(self, index: int, active: int) -> dict[str, Any]:
        # Queue rows are display-only.  Keep them compact: a 5000-track
        # library with long tags must still fit into one IPC state frame.
        title = (self.title or Path(self.path).stem)[:120]
        artist = self.artist[:80]
        return {
            "index": index,
            "title": title,
            "artist": artist,
            "duration": round(self.duration, 2),
            "active": index == active,
            "group": self.group[:80],
            "missing": self.missing,
        }


@dataclass(slots=True)
class CommandResult:
    cmd: str
    ok: bool
    request_id: str | None = None
    message: str | None = None


@dataclass(slots=True)
class _PendingScan:
    future: Future
    token: int
    roots: list[str]


class BackendController:
    def __init__(self, settings: SettingsStore | None = None) -> None:
        self.settings = settings or SettingsStore()
        saved = self.settings.load()

        self._language = set_language(_norm_lang(saved.get("language")))
        self._lock = threading.RLock()
        self._engine_events: "queue.SimpleQueue[EngineEvent]" = queue.SimpleQueue()
        self._engine = AudioEngine(
            self._engine_events,
            speed=float(saved.get("speed", 1.0)),
            volume=float(saved.get("volume", 0.8)),
            reverb=saved.get("reverb"),
            echo=saved.get("echo"),
            fade_ms=float(saved.get("fade_ms", DEFAULT_FADE_MS)),
        )
        self._queue: list[QueueItem] = []
        self._index = -1
        self._repeat = saved.get("repeat", "off")
        self._shuffle = bool(saved.get("shuffle", False))
        self._volume = float(saved.get("volume", 0.8))
        self._speed = float(saved.get("speed", 1.0))
        self._fade_ms = int(saved.get("fade_ms", DEFAULT_FADE_MS))
        self._reverb = dict(saved.get("reverb") or {})
        self._echo = dict(saved.get("echo") or {})
        # Persisted "where was I" state.
        self._last_dirs: dict[str, str] = dict(saved.get("last_dirs") or {})
        self._sources: list[str] = list(saved.get("queue_sources") or [])
        self._last_track = str(saved.get("last_track") or "")
        self._last_position = float(saved.get("last_position") or 0.0)
        self._restore: dict[str, Any] | None = None
        self._last_position_save = 0.0

        stream = dict(saved.get("stream") or {})
        self._app: dict[str, Any] = dict(saved.get("app") or {})
        self._app_version = 0
        self._stream_enabled = bool(stream.get("enabled", False))
        self._stream = StreamHub(
            port=int(stream.get("port", 8765)),
            volume=float(stream.get("volume", 0.8)),
            allow_lan=bool(stream.get("lan", False)),
            bitrate=int(stream.get("bitrate", 192)),
            on_change=self._touch,
        )
        self._info: TrackInfo | None = None
        self._cover: str | None = None
        self._device: dict[str, Any] | None = None
        self._error: str | None = None
        self._output_lost: str | None = None
        self._apply_engine_app()
        self._scanning = False
        self._version = 0
        self._commands: "queue.SimpleQueue[tuple[str, dict[str, Any], str | None]]" = queue.SimpleQueue()
        self._shutdown_requested = False

        self._scan_token = 0
        self._pending_scan: _PendingScan | None = None
        self._scan_executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix="path-scan")
        self._closed = False

        self._export: dict[str, Any] = {"state": "idle", "progress": 0.0, "path": ""}
        self._export_cancel = threading.Event()
        self._export_thread: threading.Thread | None = None
        self._notice_id = 0
        self._notice = ""
        self._pending_cover: Future | None = None
        self._cover_busy = False

        # Live folder watching (see library.FolderWatcher).
        self._watcher: FolderWatcher | None = None
        self._watch_changes: "queue.SimpleQueue[FolderChange]" = queue.SimpleQueue()
        self._own_paths: set[str] = set()  # files the player itself created

        self._engine.set_speed(self._speed)
        self._engine.set_volume(self._volume)
        self._engine.set_tap(self._stream.push)

    # ------------------------------------------------------------------
    # Lifecycle
    # ------------------------------------------------------------------
    def start(self, *, autoplay: bool = False) -> None:
        self._engine.start()
        if self._stream_enabled and not self._stream.start():
            self._stream_enabled = False
        self._restore_session(autoplay)

    def _restore_session(self, autoplay: bool = False) -> None:
        """Re-open the previous queue on the last track and position (paused unless ``autoplay``)."""
        sources = [p for p in self._sources if os.path.exists(p)]
        if not sources:
            return
        self._restore = {"track": self._last_track, "position": self._last_position, "autoplay": autoplay}
        self._begin_open_paths(sources, remember=False)

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        self._export_cancel.set()
        self._stop_watcher()
        try:
            self._scan_executor.shutdown(wait=False, cancel_futures=True)
        except TypeError:  # Python < 3.9 fallback
            self._scan_executor.shutdown(wait=False)
        self._remember_position()
        self._stream.stop()
        self._engine.close()
        self._save()

    @property
    def app_settings(self) -> tuple[int, dict[str, Any]]:
        """(version, copy) so the backend loop can apply changes cheaply."""
        return self._app_version, dict(self._app)

    @property
    def shutdown_requested(self) -> bool:
        return self._shutdown_requested

    @property
    def version(self) -> int:
        with self._lock:
            return self._version

    # ------------------------------------------------------------------
    # Command ingress/egress
    # ------------------------------------------------------------------
    def enqueue_command(self, cmd: str, data: dict[str, Any], request_id: str | None = None) -> None:
        self._commands.put((cmd, data, request_id))

    def process_commands(self) -> list[CommandResult]:
        results: list[CommandResult] = []
        while True:
            try:
                cmd, data, request_id = self._commands.get_nowait()
            except queue.Empty:
                break
            try:
                self._execute(cmd, data)
                results.append(CommandResult(cmd, True, request_id))
            except Exception as exc:
                log.exception("Command %s failed", cmd)
                message = str(exc) or exc.__class__.__name__
                with self._lock:
                    self._error = message
                    self._touch_locked()
                results.append(CommandResult(cmd, False, request_id, message))
        return results

    def _execute(self, cmd: str, data: dict[str, Any]) -> None:
        if cmd == "play":
            self._engine.play()
            self._touch()
        elif cmd == "pause":
            self._engine.pause()
            self._touch()
        elif cmd == "toggle":
            self.toggle()
        elif cmd == "stop":
            self.stop()
        elif cmd == "seek":
            self._engine.seek(float(data["position"]))
            self._touch()
        elif cmd == "set_speed":
            self._speed = float(data["value"])
            self._engine.set_speed(self._speed)
            self._save()
            self._touch()
        elif cmd == "set_volume":
            self._volume = float(data["value"])
            self._engine.set_volume(self._volume)
            self._save()
            self._touch()
        elif cmd == "set_reverb":
            self._reverb = dict(data)
            self._engine.set_effects(self._reverb, self._echo)
            self._save()
            self._touch()
        elif cmd == "set_echo":
            self._echo = dict(data)
            self._engine.set_effects(self._reverb, self._echo)
            self._save()
            self._touch()
        elif cmd == "set_fade":
            self._fade_ms = int(data["ms"])
            self._engine.set_fade_ms(self._fade_ms)
            self._save()
            self._touch()
        elif cmd == "set_stream":
            self._set_stream(data)
        elif cmd == "set_app":
            self._app.update(data)
            self._app_version += 1
            self._apply_engine_app()
            self._save()
            self._touch()
        elif cmd == "refresh_outputs":
            self._engine._choices_cache = (0.0, [])
            self._touch()
        elif cmd == "set_language":
            self._language = set_language(data["lang"])
            self._save()
            self._touch()
        elif cmd == "set_last_dir":
            if data["path"]:
                self._last_dirs[data["kind"]] = data["path"]
                self._save()
                self._touch()
        elif cmd == "open_paths":
            self._begin_open_paths(list(data["paths"]))
        elif cmd == "play_index":
            self.play_index(int(data["index"]))
        elif cmd == "remove_index":
            self.remove_index(int(data["index"]))
        elif cmd == "clear_queue":
            self.clear_queue()
        elif cmd == "next":
            self.next(auto=False)
        elif cmd == "previous":
            self.previous()
        elif cmd == "set_repeat":
            self._repeat = str(data["mode"])
            self._save()
            self._touch()
        elif cmd == "set_shuffle":
            self._shuffle = bool(data["enabled"])
            self._save()
            self._touch()
        elif cmd == "export_audio":
            self._start_export(str(data["path"]))
        elif cmd == "cancel_export":
            self._export_cancel.set()
        elif cmd == "export_cover":
            self._cover_action(lambda path: covers.export_cover(path, data["path"]), tr("Обложка сохранена"))
        elif cmd == "set_cover":
            self._cover_edit("set", data["path"], data.get("crop"))
        elif cmd == "edit_track":
            self._edit_track(data)
        elif cmd == "remove_cover":
            self._cover_edit("remove")
        elif cmd == "reset_cover":
            self._cover_edit("reset")
        elif cmd == "request_state":
            self._touch()
        elif cmd == "shutdown":
            self._shutdown_requested = True
        else:
            raise ValueError(f"unknown command: {cmd}")

    # ------------------------------------------------------------------
    # Public transport API (also used by the tray)
    # ------------------------------------------------------------------
    def toggle(self) -> None:
        self._engine.toggle()
        self._touch()

    def play(self) -> None:
        self._engine.play()
        self._touch()

    def pause(self) -> None:
        self._engine.pause()
        self._touch()

    def stop(self) -> None:
        """Stop playback and return to the beginning of the current track."""
        self._engine.stop()  # fades out first, then rewinds
        self._touch()

    def next(self, *, auto: bool = False) -> None:
        with self._lock:
            if not self._queue:
                return
            if auto and self._repeat == "one":
                target = self._index
            elif self._shuffle and len(self._queue) > 1:
                candidates = [i for i in range(len(self._queue)) if i != self._index]
                target = random.choice(candidates) if candidates else self._index
            else:
                target = self._index + 1
                if target >= len(self._queue):
                    if auto and self._repeat != "all":
                        # Let the engine remain in the "ended" state.
                        self._touch_locked()
                        return
                    target = 0
            if target < 0:
                target = 0
        self.play_index(target, direction=1, auto=auto)

    def previous(self) -> None:
        with self._lock:
            if not self._queue:
                return
            # Always go to the previous track (no "restart first" step); the
            # seek bar / Stop button still rewind the current one.
            target = self._index - 1
            if target < 0:
                target = len(self._queue) - 1
        self.play_index(target, direction=-1)

    def play_index(
        self, index: int, *, direction: int = 0, auto: bool = False, autoplay: bool = True, start: float = 0.0
    ) -> None:
        """Start the queue item ``index``.

        ``direction`` 0 is an explicit pick (a click): a missing file is
        reported and nothing changes.  ``direction`` +1/-1 is next/previous or
        auto-advance: missing files are skipped in that direction, at most once
        around the queue.
        """
        skipped: list[str] = []
        problem = ""      # shown as a toast when nothing could be started
        item: QueueItem | None = None
        with self._lock:
            if index < 0 or index >= len(self._queue):
                raise ValueError(tr("Нет трека с таким индексом"))
            count = len(self._queue)
            for _ in range(count):
                candidate = self._queue[index]
                if _file_exists(candidate.path):
                    candidate.missing = False
                    item = candidate
                    break
                candidate.missing = True
                name = Path(candidate.path).name
                if direction == 0:
                    problem = tr("Файл не найден: {name}", name=name)
                    break
                skipped.append(name)
                nxt = index + direction
                if not 0 <= nxt < count:
                    if auto and self._repeat != "all":
                        problem = tr("Файл не найден: {name}", name=name)
                        break
                    nxt %= count
                index = nxt
            else:
                problem = tr("Файлы очереди не найдены на диске")
            if item is None:
                self._touch_locked()
            else:
                self._index = index
                self._info = None
                self._cover = None
                self._error = None
                self._touch_locked()
        if item is None:
            if problem:
                self._notify(problem, error=True)
            return
        if skipped:
            shown = skipped[0] if len(skipped) == 1 else tr("{first} и ещё {count}", first=skipped[0], count=len(skipped) - 1)
            self._notify(tr("Пропущен отсутствующий файл: {name}", name=shown))  # a notice survives the track load
        self._engine.load(item.path, autoplay=autoplay, start=start)
        self._last_track = item.path
        self._last_position = start
        if autoplay or start == 0.0:
            self._save()
        log.info("Playing queue item %d/%d: %s", index + 1, len(self._queue), item.path)

    def seek(self, position: float) -> None:
        self._engine.seek(position)
        self._touch()

    def clear_queue(self) -> None:
        self._stop_watcher()
        self._restore = None
        self._sources = []
        self._last_track = ""
        self._last_position = 0.0
        with self._lock:
            self._queue.clear()
            self._index = -1
            self._info = None
            self._cover = None
            self._error = None
            self._touch_locked()
        self._engine.unload()
        self._save()

    def remove_index(self, index: int) -> None:
        with self._lock:
            if index < 0 or index >= len(self._queue):
                return
            removed_current = index == self._index
            self._queue.pop(index)
            if not self._queue:
                self._index = -1
                self._info = None
                self._cover = None
                self._touch_locked()
                should_unload = True
            else:
                if index < self._index:
                    self._index -= 1
                elif index == self._index:
                    self._index = min(index, len(self._queue) - 1)
                should_unload = False
                self._touch_locked()
        if not self._queue:
            self._engine.unload()
        elif removed_current:
            self.play_index(self._index)

    # ------------------------------------------------------------------
    # Asynchronous path scanning
    # ------------------------------------------------------------------
    def _set_stream(self, data: dict[str, Any]) -> None:
        hub = self._stream
        hub.configure(
            port=data.get("port"), allow_lan=data.get("lan"), volume=data.get("volume"), bitrate=data.get("bitrate")
        )
        if "enabled" in data:
            self._stream_enabled = bool(data["enabled"])
            if self._stream_enabled:
                if not hub.start():
                    self._stream_enabled = False
            else:
                hub.stop()
        elif self._stream_enabled and not hub.running:
            # a port/LAN change that failed to rebind
            if not hub.start():
                self._stream_enabled = False
        self._save()
        self._touch()

    def _begin_open_paths(self, raw_paths: list[str], *, remember: bool = True) -> None:
        if remember:
            self._restore = None
            self._sources = list(raw_paths)[:500]
            self._last_track = ""
            self._last_position = 0.0
        with self._lock:
            self._scan_token += 1
            token = self._scan_token
            self._scanning = True
            self._error = None
            self._touch_locked()
        try:
            future = self._scan_executor.submit(_scan_paths, raw_paths)
        except RuntimeError:
            self._scanning = False
            raise
        roots = [p for p in raw_paths if p and _is_dir(p)]
        self._pending_scan = _PendingScan(future=future, token=token, roots=roots)
        log.info("Scanning %d dropped path(s) in background", len(raw_paths))

    def _finish_pending_scan(self) -> None:
        pending = self._pending_scan
        if pending is None or not pending.future.done():
            return
        self._pending_scan = None
        try:
            tracks = pending.future.result()
        except Exception as exc:
            log.exception("Path scan failed")
            self._restore = None
            with self._lock:
                self._scanning = False
                self._error = tr(tr("Не удалось обработать файлы: {error}"), error=exc)
                self._touch_locked()
            return

        with self._lock:
            if pending.token != self._scan_token:
                return
            self._scanning = False
            if not tracks:
                if self._restore is None:
                    self._error = tr(tr("Не найдено поддерживаемых аудиофайлов"))
                self._restore = None
                self._touch_locked()
                return
            self._queue = [
                QueueItem(
                    path=t.path,
                    title=Path(t.path).stem,
                    root=t.root,
                    rel_dir=t.rel_dir,
                )
                for t in tracks[:MAX_QUEUE_ITEMS]
            ]
            self._index = 0
            self._info = None
            self._cover = None
            self._error = None
            self._touch_locked()
        self._start_watcher(pending.roots, tracks)
        restore, self._restore = self._restore, None
        if restore is not None:
            wanted = path_key(restore["track"]) if restore["track"] else ""
            found = next((i for i, it in enumerate(self._queue) if wanted and path_key(it.path) == wanted), None)
            target = found if found is not None else 0
            position = float(restore["position"]) if found is not None else 0.0
            self.play_index(target, direction=1, autoplay=bool(restore.get("autoplay")), start=position)
        else:
            self.play_index(0, direction=1)  # first file that actually exists
        log.info("Queue populated with %d track(s)", len(self._queue))

    # ------------------------------------------------------------------
    # Folder watching
    # ------------------------------------------------------------------
    def _start_watcher(self, roots: list[str], tracks: list[ScannedTrack]) -> None:
        self._stop_watcher()
        if not roots:
            return
        known = [t for t in tracks if t.root]
        watcher = FolderWatcher(
            roots,
            known,
            self._watch_changes,
            is_ignored=lambda key: key in self._own_paths,
        )
        self._watcher = watcher
        watcher.start()
        log.info("Watching %d folder(s) for new/removed files", len(roots))

    def _stop_watcher(self) -> None:
        watcher, self._watcher = self._watcher, None
        if watcher is not None:
            watcher.stop()
        while True:  # drop reports of the watcher we just stopped
            try:
                self._watch_changes.get_nowait()
            except queue.Empty:
                break

    def _apply_folder_changes(self) -> None:
        while True:
            try:
                change = self._watch_changes.get_nowait()
            except queue.Empty:
                return
            watcher = self._watcher
            if watcher is None:
                return
            if change.root in watcher.roots:  # ignore late reports of a replaced watcher
                self._apply_folder_change(change)

    def _apply_folder_change(self, change: FolderChange) -> None:
        added = removed = restored = 0
        unload = False
        with self._lock:
            current = self._queue[self._index] if 0 <= self._index < len(self._queue) else None
            by_key = {path_key(item.path): item for item in self._queue}

            gone = set(change.removed)
            if gone:
                kept: list[QueueItem] = []
                for item in self._queue:
                    if path_key(item.path) in gone and item.root == change.root:
                        removed += 1
                        if item is current:
                            item.missing = True  # still playing from an open handle
                            kept.append(item)
                        continue
                    kept.append(item)
                self._queue = kept

            for track in change.added:
                existing = by_key.get(path_key(track.path))
                if existing is not None:
                    if existing.missing:
                        existing.missing = False
                        restored += 1
                    continue
                if len(self._queue) >= MAX_QUEUE_ITEMS:
                    break
                self._queue.append(
                    QueueItem(path=track.path, title=Path(track.path).stem, root=track.root, rel_dir=track.rel_dir)
                )
                added += 1

            if added or removed:
                self._queue = _sorted_by_root(self._queue)
                if not self._queue:
                    self._index = -1
                    self._info = None
                    self._cover = None
                    unload = True
                elif current is not None:
                    self._index = next((i for i, it in enumerate(self._queue) if it is current), -1)
                    if self._index < 0:
                        self._index = 0
            if added or removed or restored:
                self._touch_locked()
        if unload:
            self._engine.unload()
        parts = []
        if added:
            parts.append(tr("добавлено файлов: {n}", n=added))
        if removed:
            parts.append(tr("убрано отсутствующих: {n}", n=removed))
        if parts:
            self._notify(tr("Папка изменилась — ") + ", ".join(parts))

    # ------------------------------------------------------------------
    # Cover art and audio export
    # ------------------------------------------------------------------
    def _skip_missing_current(self) -> bool:
        """The current track vanished between the check and the load: move on."""
        with self._lock:
            if not 0 <= self._index < len(self._queue):
                return False
            item = self._queue[self._index]
            if _file_exists(item.path):
                return False
            item.missing = True
            self._touch_locked()
        self._notify(tr("Файл не найден: {name}", name=Path(item.path).name), error=True)
        self.next()
        return True

    def _current_path(self) -> str | None:
        with self._lock:
            if self._info is not None:
                return self._info.path
            if 0 <= self._index < len(self._queue):
                return self._queue[self._index].path
        return None

    def _notify(self, text: str, *, error: bool = False) -> None:
        with self._lock:
            if error:
                self._error = text
            else:
                self._notice_id += 1
                self._notice = text
            self._touch_locked()

    def _cover_action(self, action, success: str, *, refresh: bool = False) -> None:
        path = self._current_path()
        if not path:
            self._notify(tr("Сначала выберите трек"), error=True)
            return
        try:
            result = action(path)
        except Exception as exc:
            log.warning("Cover action failed: %s", exc)
            self._notify(str(exc) or tr("Не удалось выполнить действие с обложкой"), error=True)
            return
        if refresh:
            self._refresh_cover(path)
        text = success
        if result is not None and not refresh:
            text = f"{success}: {Path(str(result)).name}"
        self._notify(text)

    def _cover_edit(self, kind: str, image: str | None = None, crop: list[float] | None = None) -> None:
        """Change the cover of the current track *inside the audio file*.

        The file is rewritten (mutagen) on a worker thread.  While that happens
        the decoder's handle on the file is released - playback fades out, the
        file is edited, then the track is reopened at the same position and
        resumes.  Formats/files that cannot be written fall back to a
        player-only override (see ``covers``), and the notice says so.
        """
        path = self._current_path()
        if not path:
            self._notify(tr("Сначала выберите трек"), error=True)
            return
        if self._cover_busy:
            self._notify(tr("Обложка ещё обновляется, подождите секунду"), error=True)
            return
        if kind == "set":
            try:
                covers.load_picture(image or "", crop)
            except ValueError as exc:
                self._notify(str(exc), error=True)
                return
        self._cover_busy = True

        def work() -> None:
            snapshot = None
            outcome: covers.CoverResult | None = None
            failure = ""
            try:
                snapshot = self._engine.release_file()
                if kind == "set":
                    outcome = covers.apply_set(path, image or "", crop)
                elif kind == "remove":
                    outcome = covers.apply_remove(path)
                else:
                    outcome = covers.apply_reset(path)
            except Exception as exc:
                log.exception("Cover edit failed")
                failure = str(exc) or tr("Не удалось изменить обложку")
            finally:
                try:
                    if snapshot is not None:
                        self._engine.restore_file(snapshot)
                except Exception:
                    log.exception("Could not reopen the track after the cover edit")
                self._cover_busy = False
            self._refresh_cover(path)
            if failure:
                self._notify(failure, error=True)
            elif outcome is not None:
                self._notify(_cover_message(kind, outcome))

        threading.Thread(target=work, name="cover-edit", daemon=True).start()

    def track_tags(self) -> dict[str, object]:
        """Editable fields of the current track for the properties dialog."""
        path = self._current_path()
        if not path:
            return {}
        values = tags_mod.read_editable(path)
        values["filename"] = Path(path).stem
        values["ext"] = Path(path).suffix
        return values

    def _edit_track(self, data: dict[str, Any]) -> None:
        """Rename the current file and/or rewrite its title/artist/album tags."""
        path = self._current_path()
        if not path:
            self._notify(tr("Сначала выберите трек"), error=True)
            return
        if self._cover_busy:
            self._notify(tr("Файл сейчас обновляется, подождите секунду"), error=True)
            return
        self._cover_busy = True

        def work() -> None:
            snapshot = None
            new_path = path
            notes: list[str] = []
            failure = ""
            try:
                snapshot = self._engine.release_file()
                wanted = {k: data.get(k) for k in ("title", "artist", "album") if k in data}
                if wanted:
                    try:
                        tags_mod.write_tags(path, **{k: wanted.get(k) for k in ("title", "artist", "album")})
                    except tags_mod.TagWriteError as exc:
                        notes.append(str(exc))
                stem = data.get("filename")
                if stem is not None and stem != Path(path).stem:
                    new_path = tags_mod.rename_file(path, stem)
                    self._own_paths.add(path_key(new_path))
            except Exception as exc:
                log.exception("Track edit failed")
                failure = str(exc) or tr("Не удалось изменить файл")
            finally:
                try:
                    if snapshot is not None:
                        if new_path != path:
                            self._after_rename(path, new_path)
                            self._engine.load(new_path, autoplay=bool(snapshot[2]), start=snapshot[1])
                        else:
                            self._engine.restore_file(snapshot)
                    elif new_path != path:
                        self._after_rename(path, new_path)
                except Exception:
                    log.exception("Could not reopen the track after the edit")
                self._cover_busy = False
            self._refresh_info(new_path)
            if failure:
                self._notify(failure, error=True)
            elif notes:
                self._notify(" ".join(notes), error=True)
            else:
                self._notify(tr("Свойства трека сохранены"))

        threading.Thread(target=work, name="track-edit", daemon=True).start()

    def _after_rename(self, old: str, new: str) -> None:
        with self._lock:
            for item in self._queue:
                if path_key(item.path) == path_key(old):
                    item.path = new
                    item.missing = False
            if self._info is not None and path_key(self._info.path) == path_key(old):
                self._info.path = new
            self._touch_locked()
        self._save()

    def _refresh_info(self, path: str) -> None:
        try:
            info = read_track_info(path)
        except Exception:
            log.debug("Info refresh failed", exc_info=True)
            return
        with self._lock:
            current = self._info
            if current is not None and path_key(current.path) != path_key(path):
                return
            self._info = info
            self._cover = info.cover_data_url
            for item in self._queue:
                if path_key(item.path) == path_key(path):
                    item.title, item.artist = info.title, info.artist
            self._touch_locked()

    def _refresh_cover(self, path: str) -> None:
        try:
            self._pending_cover = self._scan_executor.submit(read_track_info, path)
        except RuntimeError:
            self._pending_cover = None

    def _finish_pending_cover(self) -> None:
        future = self._pending_cover
        if future is None or not future.done():
            return
        self._pending_cover = None
        try:
            info = future.result()
        except Exception:
            log.debug("Cover refresh failed", exc_info=True)
            return
        with self._lock:
            current = self._info
            if current is not None and os.path.normcase(current.path) == os.path.normcase(info.path):
                current.cover_data_url = info.cover_data_url
                current.cover_origin = info.cover_origin
                current.cover_restorable = info.cover_restorable
                self._cover = info.cover_data_url
                self._touch_locked()

    def _start_export(self, destination: str) -> None:
        if self._export.get("state") == "running":
            self._notify(tr("Экспорт уже выполняется"), error=True)
            return
        source = self._current_path()
        if not source:
            self._notify(tr("Сначала выберите трек"), error=True)
            return
        if Path(destination).suffix.lower() not in exporter.EXPORT_FORMATS:
            self._notify(tr("Поддерживаются форматы MP3, FLAC и WAV"), error=True)
            return
        speed = float(self._engine.snapshot_transport()["speed"])
        reverb, echo = dict(self._reverb), dict(self._echo)
        suffix = exporter.suggested_suffix(speed, reverb, echo)
        self._export_cancel.clear()
        self._own_paths.add(path_key(destination))  # the watcher must not queue our own export
        with self._lock:
            self._export = {"state": "running", "progress": 0.0, "path": destination}
            self._touch_locked()

        def on_progress(value: float) -> None:
            self._export = {"state": "running", "progress": round(float(value), 3), "path": destination}

        def work() -> None:
            try:
                result = exporter.export_audio(
                    source,
                    destination,
                    speed=speed,
                    reverb=reverb,
                    echo=echo,
                    title_suffix=suffix,
                    progress=on_progress,
                    cancel=self._export_cancel,
                )
            except exporter.ExportCancelled:
                with self._lock:
                    self._export = {"state": "idle", "progress": 0.0, "path": ""}
                self._notify(tr("Экспорт отменён"))
            except Exception as exc:
                log.exception("Audio export failed")
                with self._lock:
                    self._export = {"state": "idle", "progress": 0.0, "path": ""}
                self._notify(tr("Не удалось сохранить: {error}", error=exc), error=True)
            else:
                with self._lock:
                    self._export = {"state": "idle", "progress": 0.0, "path": ""}
                self._notify(tr("Сохранено: {name}", name=Path(str(result)).name))

        self._export_thread = threading.Thread(target=work, name="audio-export", daemon=True)
        self._export_thread.start()

    # ------------------------------------------------------------------
    # Periodic pump
    # ------------------------------------------------------------------
    def pump(self) -> list[EngineEvent]:
        self._finish_pending_scan()
        self._apply_folder_changes()
        self._finish_pending_cover()
        self._sync_stream_meta()
        events = self._engine.poll()
        for event in events:
            if event.kind == "loaded":
                info = event.data
                with self._lock:
                    self._info = info
                    self._cover = info.cover_data_url
                    if 0 <= self._index < len(self._queue):
                        item = self._queue[self._index]
                        item.title = info.title
                        item.artist = info.artist
                        item.duration = info.duration
                    self._error = None
                    self._touch_locked()
            elif event.kind == "ready":
                with self._lock:
                    self._touch_locked()
            elif event.kind == "ended":
                self.next(auto=True)
            elif event.kind == "error":
                message = str(event.data or tr("Ошибка воспроизведения"))
                if self._skip_missing_current():
                    continue
                with self._lock:
                    if message != self._error:
                        self._error = message
                        self._touch_locked()
                log.warning("Playback error: %s", message)
            elif event.kind == "device":
                with self._lock:
                    device = dict(event.data) if event.data else None
                    changed = device != self._device
                    self._device = device
                    # A successfully reopened output resolves a transient
                    # device error; do not leave a stale error toast behind.
                    if device is not None and self._error:
                        self._error = None
                        changed = True
                    if changed:
                        self._touch_locked()
            elif event.kind == "output_lost":
                with self._lock:
                    lost = str(event.data) if event.data else None
                    if lost != self._output_lost:
                        self._output_lost = lost
                        self._touch_locked()
            elif event.kind == "device_error":
                message = str(event.data)
                with self._lock:
                    # Device watchers retry every couple of seconds.  Only a
                    # *new* error should create a new UI state/toast.
                    if message != self._error:
                        self._error = message
                        self._touch_locked()
        return events

    def _sync_stream_meta(self) -> None:
        hub = self._stream
        info = self._info
        title = ""
        if info is not None:
            title = " - ".join(x for x in (info.artist, info.title) if x)
        elif 0 <= self._index < len(self._queue):
            title = self._queue[self._index].title
        hub.title = title
        status = self._engine.snapshot_transport()["status"]
        hub.playing = status == "playing"
        if hub.playing:
            now = time.monotonic()
            if now - self._last_position_save > 10.0:
                self._last_position_save = now
                self._remember_position()
                self._save()

    # ------------------------------------------------------------------
    # Snapshot API (safe to call from the IPC publisher thread)
    # ------------------------------------------------------------------
    def build_state(self) -> dict[str, Any]:
        transport = self._engine.snapshot_transport()
        with self._lock:
            queue_items = [item.to_dict(i, self._index) for i, item in enumerate(self._queue)]
            track = self._track_dict(transport)
            return {
                "protocol": backend_identity()["protocol"],
                "state_version": self._version,
                "status": transport["status"],
                "position": transport["position"],
                "duration": transport["duration"],
                "buffering": transport["buffering"],
                "speed": transport["speed"],
                "volume": transport["volume"],
                "repeat": self._repeat,
                "shuffle": self._shuffle,
                "fade_ms": self._fade_ms,
                "language": self._language,
                "app": dict(self._app),
                "stream": {**self._stream.snapshot(), "enabled": self._stream_enabled},
                "last_dirs": dict(self._last_dirs),
                "reverb": dict(self._reverb),
                "echo": dict(self._echo),
                "track": track,
                "cover": self._cover,
                "queue": queue_items,
                "queue_index": self._index,
                "device": transport.get("device") or self._device,
                "outputs": self._engine.output_choices(),
                "output_lost": self._output_lost,
                "error": self._error,
                "scanning": self._scanning,
                "export": dict(self._export),
                "notice": {"id": self._notice_id, "text": self._notice},
                "backend": backend_identity(),
            }

    def current_level(self) -> float:
        if not effective_app(self._app).get("cover_pulse", True):
            return 0.0  # nobody animates it: no level traffic, no extra frames
        try:
            return float(self._engine.level)
        except Exception:
            return 0.0

    def raw_level(self) -> float:
        try:
            return float(self._engine.level)
        except Exception:
            return 0.0

    def build_progress(self) -> dict[str, Any]:
        transport = self._engine.snapshot_transport()
        with self._lock:
            return {
                "state_version": self._version,
                "status": transport["status"],
                "position": transport["position"],
                "duration": transport["duration"],
                "buffering": transport["buffering"],
                "buffer_seconds": min(
                    transport.get("buffer_seconds", 0.0),
                    transport.get("buffer_capacity", 0.0),
                ),
                "device_name": (transport.get("device") or {}).get("name") if transport.get("device") else None,
                "underruns": transport.get("underruns", 0),
                "export": dict(self._export),
            }

    def _track_dict(self, transport: dict[str, Any]) -> dict[str, Any] | None:
        info = self._info
        if info is not None:
            data = info.to_dict()
            data.pop("cover", None)
            # The engine snapshot is more current than the tagged duration.
            if transport.get("duration"):
                data["duration"] = transport["duration"]
            data["folder"] = _folder_name(info.path)
            return data
        if 0 <= self._index < len(self._queue):
            item = self._queue[self._index]
            return {
                "path": item.path,
                "title": item.title or Path(item.path).stem,
                "artist": item.artist,
                "album": "",
                "duration": round(item.duration, 3),
                "sample_rate": 0,
                "channels": 0,
                "codec": "",
                "container": Path(item.path).suffix.lstrip("."),
                "bit_rate": 0,
                "folder": _folder_name(item.path),
            }
        return None

    def tray_summary(self) -> tuple[str, str, bool]:
        """Return (title, status, is_playing) for the tray menu."""
        with self._lock:
            info = self._info
            title = info.title if info else ""
            if not title and 0 <= self._index < len(self._queue):
                title = self._queue[self._index].title or Path(self._queue[self._index].path).stem
        transport = self._engine.snapshot_transport()
        return title or tr("Ничего не играет"), transport["status"], transport["status"] == "playing"

    def tray_card(self) -> dict[str, str]:
        """Title, artist and cover (data URL) for the tray menu card."""
        with self._lock:
            info = self._info
            title = info.title if info else ""
            artist = info.artist if info else ""
            if not title and 0 <= self._index < len(self._queue):
                title = self._queue[self._index].title or Path(self._queue[self._index].path).stem
            cover = self._cover or ""
        return {"title": title, "artist": artist or "", "cover": cover}

    # ------------------------------------------------------------------
    # Internals
    # ------------------------------------------------------------------
    def _touch(self) -> None:
        with self._lock:
            self._touch_locked()

    def _touch_locked(self) -> None:
        self._version += 1

    def _remember_position(self) -> None:
        """Keep the playback position of the current track for the next start."""
        if 0 <= self._index < len(self._queue):
            try:
                position = float(self._engine.snapshot_transport().get("position") or 0.0)
            except Exception:
                position = 0.0
            self._last_track = self._queue[self._index].path
            self._last_position = max(0.0, position)

    def _apply_engine_app(self) -> None:
        self._engine.set_tail(bool(self._app.get("fx_tail", False)))
        self._engine.set_fx_carry(bool(self._app.get("fx_carry", False)))
        self._engine.set_fx_smooth(bool(self._app.get("fx_smooth", True)))
        self._engine.set_output_mode(
            bool(self._app.get("output_auto", True)),
            str(self._app.get("output_device", "") or ""),
        )

    def _save(self) -> None:
        self.settings.save(
            {
                "volume": self._volume,
                "speed": self._speed,
                "repeat": self._repeat,
                "shuffle": self._shuffle,
                "fade_ms": self._fade_ms,
                "reverb": self._reverb,
                "echo": self._echo,
                "language": self._language,
                "stream": {
                    "enabled": self._stream_enabled,
                    "volume": self._stream.volume,
                    "port": self._stream.port,
                    "lan": self._stream.allow_lan,
                    "bitrate": self._stream.bitrate,
                },
                "app": dict(self._app),
                "last_dirs": dict(self._last_dirs),
                "queue_sources": list(self._sources)[:500],
                "last_track": self._last_track,
                "last_position": round(self._last_position, 2),
            }
        )


def _cover_message(kind: str, result: "covers.CoverResult") -> str:
    if result.mode == "file":
        return {
            "set": tr("Обложка записана в аудиофайл"),
            "remove": tr("Обложка удалена из аудиофайла"),
            "reset": tr("Исходная обложка восстановлена в файле"),
        }[kind]
    if kind == "reset":
        return tr("Исходная обложка возвращена") + (tr(" (в файле не изменена: {reason})", reason=result.reason) if result.reason else "")
    action = tr("применена") if kind == "set" else tr("скрыта")
    return tr("Файл не изменён ({reason}); обложка {action} только в плеере", reason=result.reason, action=action)


def _file_exists(path: str) -> bool:
    try:
        return os.path.isfile(path)
    except OSError:
        return False


def _is_dir(path: str) -> bool:
    try:
        return os.path.isdir(os.path.expanduser(path))
    except OSError:
        return False


def _folder_name(path: str) -> str:
    """Name of the folder that holds ``path`` (not the full path)."""
    parent = Path(path).parent
    return parent.name or str(parent)


def _sorted_by_root(items: list[QueueItem]) -> list[QueueItem]:
    """Re-sort each watched folder's block in place, keeping block positions.

    Dropped files (no root) and the order of the blocks themselves are left as
    they were; only the files of one scanned folder are put back into the
    "root files first, then sub-folders" order.
    """
    out: list[QueueItem] = []
    i = 0
    while i < len(items):
        root = items[i].root
        j = i
        while j < len(items) and items[j].root == root:
            j += 1
        block = items[i:j]
        if root:
            block.sort(key=lambda it: sort_key(it.rel_dir, Path(it.path).name))
        out.extend(block)
        i = j
    return out


def _scan_paths(raw_paths: list[str]) -> list[ScannedTrack]:
    """Expand files/directories into a deterministic, deduplicated list.

    A folder contributes its own files first (no group), then its sub-folders
    one after another; each file remembers its folder so the UI can show group
    headers.  Explicitly dropped files keep the order they were given.
    """
    found: list[ScannedTrack] = []
    seen: set[str] = set()

    def add(track: ScannedTrack) -> None:
        if len(found) >= MAX_QUEUE_ITEMS:
            return
        key = path_key(track.path)
        if key in seen:
            return
        seen.add(key)
        found.append(track)

    for raw in raw_paths:
        if not raw:
            continue
        path = Path(os.path.expanduser(raw))
        try:
            if path.is_dir():
                for track in walk_folder(path, MAX_QUEUE_ITEMS - len(found)):
                    add(track)
            elif path.is_file():
                # An explicitly dropped file is handed to PyAV even if its
                # extension is unusual; ffmpeg probes the actual container.
                add(ScannedTrack(str(path.resolve())))
        except OSError:
            continue
        if len(found) >= MAX_QUEUE_ITEMS:
            break
    return found
