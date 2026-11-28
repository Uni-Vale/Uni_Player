"""Windows Explorer integration for UNI Audio.

    python scripts/shell_integration.py install     # right-click entry + "Open with"
    python scripts/shell_integration.py uninstall
    python scripts/shell_integration.py unblock     # remove "downloaded from the Internet" marks
    python scripts/shell_integration.py status      # show what is registered

Everything is written under ``HKEY_CURRENT_USER`` (no administrator rights, the
default player is not changed).  Run it with the same Python/venv that has the
project's dependencies installed - that interpreter is what the menu entry
starts.  On Windows 11 the entry is under "Show more options" (Shift+F10).

The command starts ``ui.py`` with the clicked file.  If a UNI Audio window is
already open it receives the file instead of a new window being created.
"""

from __future__ import annotations

import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

VERB = "UniAudio.Open"
LABEL = "Открыть в UNI Audio"
PROG_ID = "UniAudio.AudioFile"
APP_EXE_KEY = "uni_audio.exe"  # "Open with" only lists Applications\<name>.exe keys


def _interpreter() -> str:
    exe = Path(sys.executable)
    pythonw = exe.with_name("pythonw.exe")
    chosen = str(pythonw if pythonw.exists() else exe)
    if "\\WindowsApps\\" in chosen:
        raise SystemExit(
            "Python from the Microsoft Store cannot be started from a registry command.\n"
            "Use a normal Python install or a venv (python -m venv .venv) and run this script from it."
        )
    return chosen


def _command() -> str:
    return f'"{_interpreter()}" "{ROOT / "ui.py"}" "%1"'


def _extensions() -> list[str]:
    from uni_audio.constants import SUPPORTED_AUDIO_EXTENSIONS

    return sorted(SUPPORTED_AUDIO_EXTENSIONS)


def _notify_shell() -> None:
    try:
        import ctypes

        ctypes.windll.shell32.SHChangeNotify(0x08000000, 0, None, None)  # SHCNE_ASSOCCHANGED
    except Exception:
        pass


def install() -> None:
    import winreg

    base = r"Software\Classes"
    command = _command()
    icon = f'"{_interpreter()}",0'

    def put(path: str, value: str = "", name: str | None = None) -> None:
        with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, path, 0, winreg.KEY_WRITE) as key:
            winreg.SetValueEx(key, name, 0, winreg.REG_SZ, value)

    # ProgID used by "Open with" (the modern, reliable way to be listed).
    put(rf"{base}\{PROG_ID}", "UNI Audio")
    put(rf"{base}\{PROG_ID}\DefaultIcon", icon)
    put(rf"{base}\{PROG_ID}\shell\open", "Открыть в UNI Audio")
    put(rf"{base}\{PROG_ID}\shell\open\command", command)

    # Applications\<name>.exe - the other source for the "Open with" list.
    app = rf"{base}\Applications\{APP_EXE_KEY}"
    put(app, "UNI Audio", "FriendlyAppName")
    put(rf"{app}\shell\open\command", command)

    for ext in _extensions():
        # Direct entry in the right-click menu.
        shell = rf"{base}\SystemFileAssociations\{ext}\shell\{VERB}"
        put(shell, LABEL)
        put(shell, icon, "Icon")
        put(rf"{shell}\command", command)
        # "Open with" list.
        with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, rf"{base}\{ext}\OpenWithProgids", 0, winreg.KEY_WRITE) as key:
            winreg.SetValueEx(key, PROG_ID, 0, winreg.REG_NONE, b"")
        put(rf"{app}\SupportedTypes", "", ext)

    _notify_shell()
    print(f"Installed for {len(_extensions())} extensions.")
    print(f"Command: {command}")
    print("Right-click an audio file -> (Windows 11: Show more options) -> 'Открыть в UNI Audio'.")


def uninstall() -> None:
    import winreg

    base = r"Software\Classes"

    def delete_tree(path: str) -> None:
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, path, 0, winreg.KEY_ALL_ACCESS) as key:
                while True:
                    try:
                        child = winreg.EnumKey(key, 0)
                    except OSError:
                        break
                    delete_tree(rf"{path}\{child}")
            winreg.DeleteKey(winreg.HKEY_CURRENT_USER, path)
        except FileNotFoundError:
            pass

    for ext in _extensions():
        delete_tree(rf"{base}\SystemFileAssociations\{ext}\shell\{VERB}")
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, rf"{base}\{ext}\OpenWithProgids", 0, winreg.KEY_SET_VALUE) as key:
                winreg.DeleteValue(key, PROG_ID)
        except OSError:
            pass
    delete_tree(rf"{base}\Applications\{APP_EXE_KEY}")
    delete_tree(rf"{base}\Applications\UniAudio.Player")  # older versions of this script
    delete_tree(rf"{base}\{PROG_ID}")
    _notify_shell()
    print("Removed.")


def status() -> None:
    import winreg

    base = r"Software\Classes"
    for ext in (".mp3", ".flac", ".wav"):
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, rf"{base}\SystemFileAssociations\{ext}\shell\{VERB}\command") as key:
                print(ext, "->", winreg.QueryValue(key, None))
        except OSError:
            print(ext, "-> not registered")
    exe = _command_target()
    print("interpreter exists:", Path(exe).exists(), exe)


def _command_target() -> str:
    exe = Path(sys.executable)
    pythonw = exe.with_name("pythonw.exe")
    return str(pythonw if pythonw.exists() else exe)


def unblock() -> None:
    """Delete the Zone.Identifier stream ("Mark of the Web") from project files.

    Files extracted from a downloaded archive carry it, which makes Windows show
    "The Internet security settings blocked opening these files".
    """
    cleared = 0
    for path in ROOT.rglob("*"):
        if not path.is_file():
            continue
        try:
            os.remove(str(path) + ":Zone.Identifier")
            cleared += 1
        except OSError:
            continue
    print(f"Unblocked {cleared} file(s) under {ROOT}")


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if not sys.platform.startswith("win"):
        print("This helper is for Windows. On Linux add a .desktop file with MimeType=audio/*; Exec=... %F")
        return 1
    actions = {"install": install, "uninstall": uninstall, "unblock": unblock, "status": status}
    if not args or args[0] not in actions:
        print(__doc__)
        return 2
    actions[args[0]]()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
