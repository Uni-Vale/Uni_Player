"""Диагностика запуска без прав администратора.

    python scripts/doctor.py          # только отчёт
    python scripts/doctor.py --fix    # удалить устаревшие lock/ipc-файлы

Запускайте от ОБЫЧНОГО пользователя (не от администратора).
"""
from __future__ import annotations

import ctypes
import json
import os
import socket
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from uni_audio import paths  # noqa: E402
from uni_audio.log_setup import lock_info  # noqa: E402


def _decode_win_output(data: bytes) -> str:
    if not data:
        return ""
    encodings: list[str] = ["cp866"]
    try:
        oem_cp = ctypes.windll.kernel32.GetOEMCP()
        if oem_cp:
            cp_name = f"cp{oem_cp}"
            if cp_name not in encodings:
                encodings.insert(0, cp_name)
    except Exception:
        pass
    for enc in encodings:
        try:
            return data.decode(enc)
        except UnicodeDecodeError:
            continue
    return data.decode(encodings[0], errors="replace")


def _run_win_cmd(args: list[str]) -> str:
    proc = subprocess.run(args, capture_output=True)
    return _decode_win_output(proc.stdout)


def is_admin() -> bool:
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return hasattr(os, "geteuid") and os.geteuid() == 0


def writable(path: Path) -> str:
    try:
        path.mkdir(parents=True, exist_ok=True)
        probe = path / ".doctor-probe"
        probe.write_bytes(b"x")
        probe.unlink()
        return "OK"
    except OSError as exc:
        return f"НЕТ ДОСТУПА ({exc})"


def pid_alive(pid: int) -> str:
    if os.name != "nt":
        try:
            os.kill(pid, 0)
            return "жив"
        except ProcessLookupError:
            return "нет такого процесса"
        except PermissionError:
            return "жив (другой пользователь)"
    handle = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)
    if handle:
        ctypes.windll.kernel32.CloseHandle(handle)
        return "жив"
    return "жив, но доступ запрещён (запущен от администратора?)" if ctypes.get_last_error() == 5 or ctypes.windll.kernel32.GetLastError() == 5 else "нет такого процесса"


def tail(path: Path, n: int = 15) -> str:
    try:
        return "\n".join(path.read_text(encoding="utf-8", errors="replace").splitlines()[-n:])
    except OSError as exc:
        return f"(нет: {exc})"


def main() -> int:
    fix = "--fix" in sys.argv
    print(f"Администратор: {'ДА' if is_admin() else 'нет'}  (для проверки запускайте от обычного пользователя)")
    print(f"Python: {sys.executable}")
    import getpass

    print(f"Пользователь: {getpass.getuser()}  (USERPROFILE={os.environ.get('USERPROFILE', '')})")
    if os.name == "nt":
        _ = _run_win_cmd(["whoami", "/groups"])
        from uni_audio.security import LOW_INTEGRITY_HELP, integrity_level

        level = integrity_level()
        print(f"Уровень целостности процесса: {level}")
        if level == "low":
            print("!!! ПРИЧИНА ПРОБЛЕМ НАЙДЕНА !!!\n" + LOW_INTEGRITY_HELP)
        root = Path(__file__).resolve().parents[1]
        for target in (Path(sys.executable), root):
            out = _run_win_cmd(["icacls", str(target)])
            labels = [ln.strip() for ln in out.splitlines() if "обязательн" in ln.lower() or "mandatory" in ln.lower()]
            print(f"Метка целостности {target}: {labels or 'нет (обычная)'}")
            if labels and ("Низк" in " ".join(labels) or "Low" in " ".join(labels)):
                print("   ^ файл/папка помечены как НИЗКИЙ уровень: процессы из них запускаются в песочнице.")
                print(f'   Исправление (cmd от администратора, плеер закрыт): icacls "{root}" /setintegritylevel (OI)(CI)M /T /C')
        if "WindowsApps" in sys.executable or "PythonSoftwareFoundation" in sys.executable:
            print("ВНИМАНИЕ: Python из Microsoft Store — запись файлов может виртуализироваться. Лучше python.org.")
    print("\n== Папки ==")
    for name in ("config_dir", "state_dir", "cache_dir", "log_dir"):
        p = getattr(paths, name)()
        print(f"{name:10} {p}  -> {writable(p)}")
    print(f"TEMP       {tempfile.gettempdir()} -> {writable(Path(tempfile.gettempdir()))}")
    from uni_audio.ui.fs_browser import probe_folder

    print("\n== Пошаговая проверка записи (создание/запись/переименование/удаление) ==")
    for label, folder in (
        ("Рабочий стол", Path.home() / "Desktop"),
        ("Музыка", Path.home() / "Music"),
        ("Документы", Path.home() / "Documents"),
        ("Папка программы", Path(__file__).resolve().parents[1]),
    ):
        steps = probe_folder(str(folder))
        text = ", ".join(f"{n}: {'ok' if ok else 'ОШИБКА ' + err}" for n, ok, err in steps)
        print(f"{label:16} {folder}\n   {text}")
    if os.name == "nt":
        for folder in (Path.home() / "Desktop", Path.home() / "Music"):
            print(f"\nicacls {folder}")
            print(_run_win_cmd(["icacls", str(folder)]).strip())

    for label, folder in (("Рабочий стол", Path.home() / "Desktop"), ("Музыка", Path.home() / "Music")):
        print(f"{label:10} {folder} -> {writable(folder)}")

    print("\n== Lock-файлы ==")
    from PySide6.QtCore import QLockFile

    for label, lp in (("backend", paths.backend_lock_path()), ("ui", paths.ui_lock_path())):
        print(f"{label}: {lp}  существует={lp.exists()}")
        lock = QLockFile(str(lp))
        ok, pid, host, app = lock_info(lock)
        if ok:
            print(f"   держит pid={pid} app={app} host={host}: {pid_alive(pid)}")
        if lock.tryLock(0):
            print("   можно взять: OK")
            lock.unlock()
        else:
            print(f"   взять НЕЛЬЗЯ, ошибка={lock.error().name}")
            if fix and not ok:
                try:
                    lp.unlink()
                    print("   удалён (--fix)")
                except OSError as exc:
                    print(f"   не удалось удалить: {exc}")

    print("\n== IPC ==")
    ipc = paths.ipc_path()
    print(f"файл: {ipc} существует={ipc.exists()}")
    if ipc.exists():
        try:
            data = json.loads(ipc.read_text(encoding="utf-8"))
            print(f"содержимое: {data}")
            port = data.get("port")
            host = data.get("host", "127.0.0.1")
            if port:
                with socket.socket() as s:
                    s.settimeout(1)
                    r = s.connect_ex((host, int(port)))
                    print(f"порт {host}:{port}: {'открыт (backend слушает)' if r == 0 else 'закрыт'}")
        except Exception as exc:
            print(f"не удалось прочитать: {exc}")
        if fix:
            try:
                ipc.unlink()
                print("   удалён (--fix)")
            except OSError as exc:
                print(f"   не удалось удалить: {exc}")

    if os.name == "nt":
        print("\n== Процессы python ==")
        out = _run_win_cmd(["tasklist", "/FI", "IMAGENAME eq python*", "/FO", "CSV"])
        print(out.strip())
        print("\n== Права на папку состояния ==")
        print(_run_win_cmd(["icacls", str(paths.state_dir())]).strip())

    print("\n== Логи (хвост) ==")
    for name in ("backend.log", "ui.log"):
        p = paths.log_dir() / name
        print(f"--- {p}\n{tail(p)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())