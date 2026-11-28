"""Windows shell identity: AppUserModelID and the Start-menu shortcut.

Windows labels a process by its AppUserModelID.  Without a shortcut that
carries the same ID (plus a name and an icon), the media flyout of the taskbar
says "Unknown application" and the taskbar shows python's icon.  This module
creates that shortcut once, in the *current user's* Start menu - no admin
rights, easy to remove (delete "UNI Audio.lnk" from the Start menu folder).
Everything is a no-op on other platforms and failures only reach the log.
"""

from __future__ import annotations

import base64
import logging
import os
import subprocess
import sys
import threading
from pathlib import Path

log = logging.getLogger(__name__)

APP_USER_MODEL_ID = "UniAudio.Player"
SHORTCUT_NAME = "UNI Audio.lnk"
_SIGNATURE_VERSION = "2"

_PS_TEMPLATE = r"""
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class UniAumid {
  [StructLayout(LayoutKind.Sequential, Pack = 4)]
  public struct PROPERTYKEY { public Guid fmtid; public uint pid; }
  [StructLayout(LayoutKind.Explicit)]
  public struct PROPVARIANT { [FieldOffset(0)] public ushort vt; [FieldOffset(8)] public IntPtr ptr; }
  [ComImport, Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
  public interface IPropertyStore {
    uint GetCount(out uint c);
    uint GetAt(uint i, out PROPERTYKEY k);
    uint GetValue(ref PROPERTYKEY k, out PROPVARIANT v);
    uint SetValue(ref PROPERTYKEY k, ref PROPVARIANT v);
    uint Commit();
  }
  [DllImport("shell32.dll", CharSet = CharSet.Unicode, PreserveSig = false)]
  static extern void SHGetPropertyStoreFromParsingName(string path, IntPtr bc, int flags, ref Guid iid, out IPropertyStore store);
  public static void Set(string path, string id) {
    Guid iid = new Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99");
    IPropertyStore store;
    SHGetPropertyStoreFromParsingName(path, IntPtr.Zero, 2, ref iid, out store);
    PROPERTYKEY key = new PROPERTYKEY();
    key.fmtid = new Guid("9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3");
    key.pid = 5;
    PROPVARIANT v = new PROPVARIANT();
    v.vt = 31;
    v.ptr = Marshal.StringToCoTaskMemUni(id);
    store.SetValue(ref key, ref v);
    store.Commit();
    Marshal.FreeCoTaskMem(v.ptr);
  }
}
"@
$lnk = '__LNK__'
$shell = New-Object -ComObject WScript.Shell
$sc = $shell.CreateShortcut($lnk)
$sc.TargetPath = '__TARGET__'
$sc.Arguments = '__ARGS__'
$sc.WorkingDirectory = '__CWD__'
$sc.IconLocation = '__ICON__,0'
$sc.Description = 'UNI Audio'
$sc.Save()
[UniAumid]::Set($lnk, '__AUMID__')
"""


def _q(value: str) -> str:
    return value.replace("'", "''")


def set_process_app_id() -> None:
    """Make this process use the shared AppUserModelID (taskbar grouping/icon)."""
    if os.name != "nt":
        return
    try:
        import ctypes

        ctypes.WinDLL("shell32").SetCurrentProcessExplicitAppUserModelID(ctypes.c_wchar_p(APP_USER_MODEL_ID))
    except Exception:
        log.debug("SetCurrentProcessExplicitAppUserModelID failed", exc_info=True)


def _start_menu_dir() -> Path | None:
    appdata = os.environ.get("APPDATA")
    if not appdata:
        return None
    return Path(appdata) / "Microsoft" / "Windows" / "Start Menu" / "Programs"


def _launcher() -> tuple[str, str, str]:
    root = Path(__file__).resolve().parent.parent
    exe = Path(sys.executable)
    pythonw = exe.with_name("pythonw.exe")
    target = pythonw if pythonw.exists() else exe
    return str(target), f'"{root / "ui.py"}"', str(root)


def ensure_shortcut() -> bool:
    """Create or refresh the Start-menu shortcut (blocking; run in a thread)."""
    if os.name != "nt":
        return False
    try:
        from .icons import app_icon_ico_path
        from .paths import cache_dir

        folder = _start_menu_dir()
        if folder is None:
            return False
        icon = app_icon_ico_path()
        if not icon.exists():
            return False
        target, args, cwd = _launcher()
        lnk = folder / SHORTCUT_NAME
        signature = "|".join((_SIGNATURE_VERSION, target, args, str(icon)))
        marker = cache_dir() / "shortcut.sig"
        if lnk.exists() and marker.exists() and marker.read_text(encoding="utf-8") == signature:
            return True
        folder.mkdir(parents=True, exist_ok=True)
        script = (
            _PS_TEMPLATE.replace("__LNK__", _q(str(lnk)))
            .replace("__TARGET__", _q(target))
            .replace("__ARGS__", _q(args))
            .replace("__CWD__", _q(cwd))
            .replace("__ICON__", _q(str(icon)))
            .replace("__AUMID__", APP_USER_MODEL_ID)
        )
        encoded = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
        result = subprocess.run(
            ["powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-EncodedCommand", encoded],
            capture_output=True,
            text=True,
            timeout=40,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        if result.returncode != 0:
            log.warning("Start-menu shortcut was not created: %s", (result.stderr or result.stdout).strip()[:400])
            return False
        marker.write_text(signature, encoding="utf-8")
        log.info("Start-menu shortcut ready: %s", lnk)
        return True
    except Exception:
        log.warning("Start-menu shortcut failed", exc_info=True)
        return False


def ensure_shortcut_async() -> None:
    if os.name == "nt":
        threading.Thread(target=ensure_shortcut, name="winshell-shortcut", daemon=True).start()
