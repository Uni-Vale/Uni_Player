"""Portable application data locations.

We avoid adding ``platformdirs`` as a dependency.  The locations below follow
the conventions of each target platform:

* Windows: ``%APPDATA%\\UNI Audio`` and ``%LOCALAPPDATA%\\UNI Audio\\cache``
* Linux:   ``$XDG_CONFIG_HOME/uni-audio`` and ``$XDG_CACHE_HOME/uni-audio``

The ``UNI_AUDIO_CONFIG_DIR``, ``UNI_AUDIO_STATE_DIR`` and
``UNI_AUDIO_CACHE_DIR`` environment variables override the defaults, which is
useful for portable installs, tests and sandboxed environments.  If a directory
cannot be created we fall back to the temporary directory instead of preventing
the player from starting.
"""

from __future__ import annotations

import os
import tempfile
from pathlib import Path

from .constants import APP_NAME, APP_ID


def _windows_appdata() -> Path:
    return Path(os.environ.get("APPDATA", Path.home() / "AppData" / "Roaming"))


def _windows_localappdata() -> Path:
    return Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData" / "Local"))


def _writable(path: Path) -> bool:
    """True when files can really be created in ``path`` (not just mkdir)."""
    try:
        path.mkdir(parents=True, exist_ok=True)
        probe = path / f".write-test-{os.getpid()}"
        probe.write_bytes(b"")
        probe.unlink()
        return True
    except OSError:
        return False


def _ensure(path: Path, purpose: str) -> Path:
    """Return ``path`` if usable, otherwise a per-user fallback.

    A folder created by an elevated ("Run as administrator") run can end up
    with permissions the normal run cannot use.  Instead of failing later with
    confusing errors (a lock file that cannot be created, settings that are not
    saved), fall back to a writable location.  The choice is deterministic, so
    the UI and the backend always agree on it.
    """
    if _writable(path):
        return path
    candidates = [
        Path.home() / ".uni_audio" / purpose,
        Path(tempfile.gettempdir()) / APP_ID / purpose,
    ]
    for candidate in candidates:
        if _writable(candidate):
            _warn_fallback(path, candidate)
            return candidate
    return candidates[-1]


_warned: set[str] = set()


def _warn_fallback(original: Path, used: Path) -> None:
    key = f"{original}->{used}"
    if key in _warned:
        return
    _warned.add(key)
    import logging

    from .security import LOW_INTEGRITY_HELP, is_low_integrity

    log = logging.getLogger(__name__)
    log.warning("%s is not writable for this process; using %s instead", original, used)
    if is_low_integrity():
        log.warning(LOW_INTEGRITY_HELP)


def _configured(env_name: str) -> Path | None:
    value = os.environ.get(env_name)
    return Path(value) if value else None


def config_dir() -> Path:
    override = _configured("UNI_AUDIO_CONFIG_DIR")
    if override is not None:
        return _ensure(override, "config")
    if os.name == "nt":
        path = _windows_appdata() / APP_NAME
    else:
        base = Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config"))
        path = base / APP_ID.replace("_", "-")
    return _ensure(path, "config")


def state_dir() -> Path:
    """Writable directory for settings and small state files."""
    override = _configured("UNI_AUDIO_STATE_DIR")
    if override is not None:
        return _ensure(override, "state")
    if os.name == "nt":
        path = _windows_localappdata() / APP_NAME
    else:
        base = Path(os.environ.get("XDG_STATE_HOME", Path.home() / ".local" / "state"))
        path = base / APP_ID.replace("_", "-")
    return _ensure(path, "state")


def cache_dir() -> Path:
    override = _configured("UNI_AUDIO_CACHE_DIR")
    if override is not None:
        return _ensure(override, "cache")
    if os.name == "nt":
        path = _windows_localappdata() / APP_NAME / "Cache"
    else:
        base = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache"))
        path = base / APP_ID.replace("_", "-")
    return _ensure(path, "cache")


def log_dir() -> Path:
    return _ensure(state_dir() / "logs", "state")


def ipc_path() -> Path:
    """Path of the local pynng endpoint / endpoint descriptor.

    On POSIX this is the Unix socket path (``ipc://``).  On Windows it is a
    small JSON discovery file containing the loopback TCP port, because the
    bundled NNG wheel does not provide a working Windows IPC transport.  Both
    are published by :class:`scripts.data_transfer.DataTransfer`.

    ``UNI_AUDIO_IPC`` allows running two isolated instances (useful for tests).
    """
    override = os.environ.get("UNI_AUDIO_IPC")
    if override:
        return Path(override)
    if os.name != "nt":
        runtime = os.environ.get("XDG_RUNTIME_DIR")
        if runtime:
            return Path(runtime) / f"{APP_ID}.ipc"
    if os.name == "nt":
        # Per-user and verified writable; a stale file left in %TEMP% by an
        # elevated run could not be replaced by a normal run.
        return state_dir() / "player.ipc"
    return Path(tempfile.gettempdir()) / f"{APP_ID}_player.ipc"


def ui_config_dir() -> Path:
    """Window settings of the Uni_GUI shell (kept apart from the backend's settings.json)."""
    return _ensure(config_dir() / "window", "window")


def ui_lock_path() -> Path:
    return ui_config_dir() / "ui.lock"


def backend_lock_path() -> Path:
    return state_dir() / "backend.lock"


def settings_path() -> Path:
    return config_dir() / "settings.json"


def backend_log_path() -> Path:
    return log_dir() / "backend.log"


def ui_log_path() -> Path:
    return log_dir() / "ui.log"
