"""Windows process integrity level (Low / Medium / High).

A process running at *Low* integrity (a sandbox, a console started from a
sandboxed program, ...) may not write to normal user folders such as Desktop,
Music or AppData even though the account owns them.  Knowing this turns a
confusing "access denied" into a clear explanation.
"""
from __future__ import annotations

import os

LOW_INTEGRITY_HELP = (
    "Программа запущена с НИЗКИМ уровнем целостности (песочница), поэтому Windows не даёт ей "
    "писать в папки профиля. Запустите её двойным щелчком по start_uni_audio.bat в Проводнике "
    "или из обычного окна, открытого через Пуск."
)


def integrity_level() -> str | None:
    """Return ``"low"``, ``"medium"``, ``"high"``, ``"system"`` or ``None`` (unknown / not Windows)."""
    if os.name != "nt":
        return None
    try:
        import ctypes
        from ctypes import wintypes

        advapi = ctypes.WinDLL("advapi32", use_last_error=True)
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.GetCurrentProcess.restype = wintypes.HANDLE
        advapi.OpenProcessToken.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE)]
        advapi.GetTokenInformation.argtypes = [
            wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD)
        ]
        advapi.GetSidSubAuthorityCount.restype = ctypes.POINTER(ctypes.c_ubyte)
        advapi.GetSidSubAuthorityCount.argtypes = [ctypes.c_void_p]
        advapi.GetSidSubAuthority.restype = ctypes.POINTER(wintypes.DWORD)
        advapi.GetSidSubAuthority.argtypes = [ctypes.c_void_p, wintypes.DWORD]

        token = wintypes.HANDLE()
        if not advapi.OpenProcessToken(kernel.GetCurrentProcess(), 0x0008, ctypes.byref(token)):
            return None
        try:
            size = wintypes.DWORD(0)
            advapi.GetTokenInformation(token, 25, None, 0, ctypes.byref(size))  # TokenIntegrityLevel
            buf = ctypes.create_string_buffer(size.value)
            if not advapi.GetTokenInformation(token, 25, buf, size, ctypes.byref(size)):
                return None
            sid = ctypes.c_void_p.from_buffer(buf).value  # TOKEN_MANDATORY_LABEL.Label.Sid
            count = advapi.GetSidSubAuthorityCount(sid).contents.value
            rid = advapi.GetSidSubAuthority(sid, count - 1).contents.value
        finally:
            kernel.CloseHandle(token)
    except Exception:
        return None
    if rid < 0x2000:
        return "low"
    if rid < 0x3000:
        return "medium"
    if rid < 0x4000:
        return "high"
    return "system"


def is_low_integrity() -> bool:
    return integrity_level() == "low"
