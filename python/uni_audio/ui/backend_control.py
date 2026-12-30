"""Start the backend process from the UI without blocking the GUI.

The UI is a thin control surface, but it is usually the first process a user
launches.  When the backend is not running, the UI starts it in the background
and lets the existing IPC reconnect loop attach.  The backend's ``QLockFile``
keeps this safe when two UI instances race or a backend is already running.

Only the *endpoint published by the backend* is used for the liveness check;
stale files from a crashed process are ignored.  On POSIX the endpoint is a
Unix socket, so a short connect attempt is the best cheap probe.
"""

from __future__ import annotations

from ..i18n import tr

import json
import logging
import os
import sys
from pathlib import Path

from PySide6.QtCore import QProcess

from ..paths import ipc_path

log = logging.getLogger(__name__)

_PROJECT_ROOT = Path(__file__).resolve().parents[2]


def _published_pid() -> int | None:
    try:
        payload = json.loads(ipc_path().read_text(encoding="utf-8"))
    except (OSError, ValueError, json.JSONDecodeError):
        return None
    if not isinstance(payload, dict):
        return None
    try:
        pid = int(payload.get("pid"))
    except (TypeError, ValueError):
        return None
    return pid if pid > 0 else None


def _process_alive(pid: int) -> bool:
    if os.name == "nt":
        try:
            import ctypes
            from ctypes import wintypes

            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
            kernel32.OpenProcess.restype = wintypes.HANDLE
            kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
            kernel32.GetExitCodeProcess.restype = wintypes.BOOL
            kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
            handle = kernel32.OpenProcess(0x1000, False, pid)  # QUERY_LIMITED_INFORMATION
            if not handle:
                # ERROR_ACCESS_DENIED (5): the process exists but belongs to a
                # more privileged / different session (e.g. started elevated).
                return ctypes.get_last_error() == 5
            try:
                code = wintypes.DWORD(0)
                if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
                    return False
                return code.value == 259  # STILL_ACTIVE
            finally:
                kernel32.CloseHandle(handle)
        except Exception:
            return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def backend_running() -> bool:
    """Return True when the backend process/endpoint looks alive.

    Do not connect to the Pair0 endpoint just to probe it: the listener owns a
    single peer slot, and a short-lived probe could displace the real UI.
    """
    if os.name == "nt":
        pid = _published_pid()
        return bool(pid and _process_alive(pid))
    # On POSIX the endpoint is a Unix socket.  Backend.close() unlinks it, so
    # its presence is a reasonable cheap liveness signal.  A stale socket is
    # recovered by the backend itself on the next start.
    return ipc_path().exists()


def python_executable() -> str:
    """Prefer pythonw on Windows so autostart does not flash a console."""
    if os.name == "nt":
        candidate = Path(sys.executable).with_name("pythonw.exe")
        if candidate.exists():
            return str(candidate)
    return sys.executable


def launch_backend(project_root: Path | None = None, args: list[str] | None = None) -> tuple[bool, str | None]:
    """Start ``python -m uni_audio.backend`` detached."""
    root = Path(project_root or _PROJECT_ROOT)
    args = ["-m", "uni_audio.backend", *(args or [])]
    if not root.is_dir():
        return False, tr("Каталог проекта не найден: {path}", path=root)
    try:
        started, _pid = QProcess.startDetached(python_executable(), args, str(root))
    except Exception as exc:
        log.exception("Could not start backend")
        return False, tr("Не удалось запустить backend: {error}", error=exc)
    if not started:
        return False, tr("Не удалось запустить backend")
    log.info("Backend autostart requested (cwd=%s)", root)
    return True, None
