"""Logging setup shared by the backend and the UI.

Both processes write a rotating UTF-8 log plus stderr.  This is especially
important for the backend, which normally runs without a console, and for the
UI graphics bootstrap where driver problems must remain diagnosable.
"""

from __future__ import annotations

import logging
import sys
from logging.handlers import RotatingFileHandler
from pathlib import Path


def setup_logging(name: str, log_path: Path, verbose: bool = False) -> logging.Logger:
    logger = logging.getLogger()
    logger.setLevel(logging.DEBUG if verbose else logging.INFO)

    # Avoid duplicate handlers when a module is reloaded in tests.
    for handler in list(logger.handlers):
        if getattr(handler, "_uni_audio_handler", False):
            logger.removeHandler(handler)
            handler.close()

    fmt = logging.Formatter(
        "%(asctime)s %(levelname)-8s [%(threadName)s] %(name)s: %(message)s",
        datefmt="%Y-%m-%d %H:%M:%S",
    )

    try:
        file_handler = RotatingFileHandler(
            log_path, maxBytes=2 * 1024 * 1024, backupCount=3, encoding="utf-8"
        )
        file_handler.setFormatter(fmt)
        file_handler._uni_audio_handler = True  # type: ignore[attr-defined]
        logger.addHandler(file_handler)
    except OSError:
        # Logging must never prevent the player from starting (e.g. read-only
        # home directory).
        pass

    # pythonw.exe (used for detached autostart on Windows) has no stderr.
    # Attaching a StreamHandler(None) would make every log call fail noisily.
    if sys.stderr is not None:
        # A legacy console code page (cp1251/cp866) cannot always represent
        # every character of a file name; never let that break logging.
        try:
            sys.stderr.reconfigure(errors="replace")  # type: ignore[union-attr]
        except Exception:
            pass
        stderr = logging.StreamHandler(sys.stderr)
        stderr.setFormatter(fmt)
        stderr._uni_audio_handler = True  # type: ignore[attr-defined]
        logger.addHandler(stderr)

    logging.captureWarnings(True)
    return logging.getLogger(name)


def describe_lock_failure(lock, path) -> str:
    """Explain *why* a QLockFile could not be taken (it is not always a second instance)."""
    from PySide6.QtCore import QLockFile

    error = lock.error()
    if error == QLockFile.LockError.PermissionError:
        return (
            f"Нет прав на создание {path}. Обычно папка создана при запуске от имени администратора. "
            "Запустите scripts/doctor.py для диагностики."
        )
    if error == QLockFile.LockError.UnknownError:
        return f"Не удалось создать {path} (неизвестная ошибка файловой системы)"
    try:
        ok, pid, host, app = lock_info(lock)
    except Exception:
        ok, pid, host, app = False, 0, "", ""
    if ok:
        return f"{path} занят процессом pid={pid} ({app}) на {host}; возможно, он запущен от администратора"
    return f"{path} занят другим экземпляром"


def lock_info(lock):
    """Normalize PySide6's getLockInfo() across versions -> (ok, pid, host, app)."""
    try:
        res = lock.getLockInfo()
    except Exception:
        return False, 0, "", ""
    if isinstance(res, tuple):
        if len(res) == 4:
            return tuple(res)
        if len(res) == 3:
            return bool(res[0]), res[0], res[1], res[2]
    return False, 0, "", ""
