"""Folder scanning, queue ordering and live folder watching.

Ordering rule for a scanned folder: files that lie directly in the chosen
folder come first (no group header); then every sub-folder follows in name
order, each one a group labelled with *its own* folder name (never a full
path).  Inside a sub-folder the same rule applies recursively.

The watcher is a plain polling thread (no extra dependency).  It compares the
*set of media files* on disk between two scans, so it reacts only to files that
appear or disappear - rewriting a file's tags/cover or re-encoding it in place
never changes that set.  Files created by the player itself (exports) are
passed in through ``is_ignored`` and never reported.
"""

from __future__ import annotations

import logging
import os
import queue
import threading
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

from .constants import MAX_QUEUE_ITEMS, SUPPORTED_MEDIA_EXTENSIONS

log = logging.getLogger(__name__)

_MAX_DEPTH = 24


@dataclass(slots=True, frozen=True)
class ScannedTrack:
    path: str
    root: str = ""      # normalised folder the file was found in ("" = dropped file)
    rel_dir: str = ""   # folder of the file relative to ``root`` ("" = directly in it)

    @property
    def group(self) -> str:
        return group_label(self.rel_dir)


def path_key(path: str | os.PathLike[str]) -> str:
    return os.path.normcase(os.path.abspath(os.fspath(path)))


def group_label(rel_dir: str) -> str:
    """Display name of a group: the sub-folder's own name, no path."""
    if not rel_dir:
        return ""
    return Path(rel_dir).name or rel_dir


def sort_key(rel_dir: str, name: str) -> tuple:
    """Directly-in-root files first, then sub-folders depth-first, by name."""
    parts = [p for p in Path(rel_dir).parts if p not in ("", ".")] if rel_dir else []
    return tuple((1, p.lower()) for p in parts) + ((0, name.lower()),)


def walk_folder(root: str | os.PathLike[str], limit: int = MAX_QUEUE_ITEMS) -> list[ScannedTrack]:
    """Media files below ``root`` in queue order (see module docstring)."""
    base = Path(root)
    root_key = path_key(base)
    out: list[ScannedTrack] = []

    def visit(directory: Path, rel: str, depth: int) -> None:
        if depth > _MAX_DEPTH or len(out) >= limit:
            return
        try:
            entries = sorted(os.scandir(directory), key=lambda e: e.name.lower())
        except OSError:
            return
        subdirs: list[os.DirEntry] = []
        for entry in entries:
            if entry.name.startswith("."):
                continue
            try:
                if entry.is_dir(follow_symlinks=False):
                    subdirs.append(entry)
                elif (
                    entry.is_file(follow_symlinks=False)
                    and os.path.splitext(entry.name)[1].lower() in SUPPORTED_MEDIA_EXTENSIONS
                ):
                    if len(out) >= limit:
                        return
                    out.append(ScannedTrack(str(Path(entry.path).resolve()), root_key, rel))
            except OSError:
                continue
        for entry in subdirs:
            visit(Path(entry.path), os.path.join(rel, entry.name) if rel else entry.name, depth + 1)

    visit(base, "", 0)
    return out


@dataclass(slots=True)
class FolderChange:
    root: str
    added: list[ScannedTrack] = field(default_factory=list)
    removed: list[str] = field(default_factory=list)  # path keys


class FolderWatcher(threading.Thread):
    """Poll watched folders and report media files that appeared/disappeared."""

    def __init__(
        self,
        roots: list[str],
        initial: list[ScannedTrack],
        changes: "queue.SimpleQueue[FolderChange]",
        *,
        is_ignored: Callable[[str], bool] = lambda key: False,
        interval: float = 2.5,
    ) -> None:
        super().__init__(name="folder-watch", daemon=True)
        self._roots = [path_key(r) for r in roots]
        self._raw_roots = list(roots)
        self._changes = changes
        self._is_ignored = is_ignored
        self._interval = max(0.05, float(interval))
        self._stop_event = threading.Event()
        # key -> ScannedTrack for everything known to exist on disk.
        self._known: dict[str, ScannedTrack] = {path_key(t.path): t for t in initial}
        self._new_seen: dict[str, int] = {}   # key -> size at the previous scan
        self._gone_seen: dict[str, int] = {}  # key -> consecutive scans without it

    @property
    def roots(self) -> list[str]:
        return list(self._roots)

    def stop(self) -> None:
        self._stop_event.set()

    def run(self) -> None:
        while not self._stop_event.wait(self._interval):
            try:
                self.scan_once()
            except Exception:
                log.exception("Folder watch scan failed")

    def scan_once(self) -> None:
        """One comparison round (public so tests can drive it synchronously)."""
        for raw, root_key in zip(self._raw_roots, self._roots):
            if self._stop_event.is_set():
                return
            if not os.path.isdir(raw):
                continue  # unmounted / renamed root: not a mass deletion
            current = {path_key(t.path): t for t in walk_folder(raw)}
            change = FolderChange(root=root_key)

            for key, track in current.items():
                if key in self._known:
                    self._gone_seen.pop(key, None)
                    continue
                if self._is_ignored(key):
                    self._known[key] = track  # our own file: remember, never report
                    continue
                try:
                    size = os.stat(track.path).st_size
                except OSError:
                    continue
                if self._new_seen.get(key) == size:
                    # Same size on two consecutive scans: the copy has finished.
                    self._new_seen.pop(key, None)
                    self._known[key] = track
                    change.added.append(track)
                else:
                    self._new_seen[key] = size
            for key in [k for k in self._new_seen if k not in current and self._belongs(k, root_key)]:
                del self._new_seen[key]

            for key, track in list(self._known.items()):
                if track.root != root_key or key in current:
                    continue
                count = self._gone_seen.get(key, 0) + 1
                if count >= 2 and not os.path.exists(track.path):
                    self._gone_seen.pop(key, None)
                    del self._known[key]
                    change.removed.append(key)
                else:
                    self._gone_seen[key] = count

            if change.added or change.removed:
                self._changes.put(change)

    @staticmethod
    def _belongs(key: str, root_key: str) -> bool:
        return key.startswith(root_key + os.sep) or key == root_key
