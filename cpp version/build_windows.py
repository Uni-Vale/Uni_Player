#!/usr/bin/env python3
"""UNI Audio - Windows build driver (MSVC + Qt 6).

Replaces build_windows.ps1 with a self-contained Python script (standard library only, no pip
installs).  It

  1. checks the toolchain (Visual Studio C++ workload, Windows SDK, CMake, generator, tar, Qt,
     disk space, network when downloads are needed) and explains what is missing,
  2. prepares third-party dependencies in --deps-dir (cached between runs):
        FFmpeg 7.1      prebuilt shared build, DLLs are copied next to the executables
        PortAudio 19.7  built from source (static, WASAPI/WDMKS/MME)
        TagLib 2.0.2    built from source (static) + utfcpp
  3. configures and builds uni_audio_backend / uni_audio_ui (optionally uni_tests),
  4. deploys the Qt runtime with windeployqt into --dist-dir,
  5. labels the produced folder with *medium* integrity so a normal (non-elevated) user can write
     next to it, and reports if a stale admin-owned %LOCALAPPDATA%\\UNI Audio would block starts.

Usage:
    python build_windows.py --qt-dir C:\\Qt\\6.8.2\\msvc2022_64
    python build_windows.py --check-only
    python build_windows.py --tests --clean
"""

from __future__ import annotations

import argparse
import ctypes
import locale
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

# ------------------------------------------------------------------------------------------------
# Constants
# ------------------------------------------------------------------------------------------------
ROOT = Path(__file__).resolve().parent

FFMPEG_URL = "https://github.com/GyanD/codexffmpeg/releases/download/7.1/ffmpeg-7.1-full_build-shared.7z"
FFMPEG_ARCHIVE = "ffmpeg-7.1-full_build-shared.7z"
PORTAUDIO_URL = "https://codeload.github.com/PortAudio/portaudio/tar.gz/refs/tags/v19.7.0"
PORTAUDIO_ARCHIVE = "portaudio-19.7.0.tar.gz"
PORTAUDIO_DIR = "portaudio-19.7.0"
TAGLIB_URL = "https://codeload.github.com/taglib/taglib/tar.gz/refs/tags/v2.0.2"
TAGLIB_ARCHIVE = "taglib-2.0.2.tar.gz"
TAGLIB_DIR = "taglib-2.0.2"
UTFCPP_URL = "https://codeload.github.com/nemtrif/utfcpp/tar.gz/refs/tags/v4.0.6"
UTFCPP_ARCHIVE = "utfcpp-4.0.6.tar.gz"
UTFCPP_DIR = "utfcpp-4.0.6"

QT_REPO = "https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_{d}/qt6_{d}/"
QT_MODULES = ("qtbase", "qtsvg", "qtdeclarative", "qttools", "qttranslations")
QT_ADDONS = ("qt5compat", "qtshadertools", "qtimageformats")

MIN_FREE_GB = 6.0
ANSI = sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


# ------------------------------------------------------------------------------------------------
# Console helpers
# ------------------------------------------------------------------------------------------------
def _c(text: str, code: str) -> str:
    return f"\033[{code}m{text}\033[0m" if ANSI else text


def step(no: int, text: str) -> None:
    print(f"\n{_c(f'== {no}. {text}', '1;36')}")


def info(text: str) -> None:
    print(f"   {text}")


def ok(text: str) -> None:
    print(f"   {_c('OK', '1;32')}  {text}")


def warn(text: str) -> None:
    print(f"   {_c('WARN', '1;33')}  {text}")


class BuildError(RuntimeError):
    pass


def fail(text: str, hint: str | None = None) -> None:
    print(f"\n{_c('ERROR:', '1;31')} {text}")
    if hint:
        print(f"       {hint}")
    raise SystemExit(1)


def configure_streams() -> None:
    """Make Russian MSVC/CMake output printable on a cp866 console."""
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[union-attr]
        except Exception:
            pass


# ------------------------------------------------------------------------------------------------
# Subprocess helpers
# ------------------------------------------------------------------------------------------------
CONSOLE_ENCODING = locale.getpreferredencoding(False) or "utf-8"


def run(cmd: list[str], cwd: Path | None = None, capture: bool = True, check: bool = True,
        quiet: bool = False) -> subprocess.CompletedProcess:
    if not quiet:
        info("$ " + " ".join(str(c) for c in cmd))
    try:
        proc = subprocess.run(
            [str(c) for c in cmd],
            cwd=str(cwd) if cwd else None,
            capture_output=capture,
            text=True,
            encoding=CONSOLE_ENCODING,
            errors="replace",
        )
    except FileNotFoundError as exc:
        raise BuildError(f"cannot run {cmd[0]}: {exc}") from exc
    if check and proc.returncode != 0:
        tail = ((proc.stdout or "") + (proc.stderr or "")).strip().splitlines()[-25:]
        raise BuildError(f"command failed ({proc.returncode}): {' '.join(str(c) for c in cmd)}\n" +
                         "\n".join(tail))
    if not quiet and capture and proc.stdout:
        for line in proc.stdout.strip().splitlines()[-10:]:
            print(f"      {line}")
    return proc


def run_stream(cmd: list[str], cwd: Path | None = None) -> None:
    """Run a long build command and stream its output."""
    info("$ " + " ".join(str(c) for c in cmd))
    proc = subprocess.Popen([str(c) for c in cmd], cwd=str(cwd) if cwd else None,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, encoding=CONSOLE_ENCODING, errors="replace")
    assert proc.stdout is not None
    for line in proc.stdout:
        print("      " + line.rstrip())
    code = proc.wait()
    if code != 0:
        raise BuildError(f"command failed ({code}): {' '.join(str(c) for c in cmd)}")


# ------------------------------------------------------------------------------------------------
# Tool discovery / checks
# ------------------------------------------------------------------------------------------------
def find_vswhere() -> Path:
    candidates = [
        Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) /
        "Microsoft Visual Studio" / "Installer" / "vswhere.exe",
        Path(os.environ.get("ProgramFiles", r"C:\Program Files")) /
        "Microsoft Visual Studio" / "Installer" / "vswhere.exe",
    ]
    for c in candidates:
        if c.is_file():
            return c
    fail("vswhere.exe not found.",
         "Install Visual Studio 2022 (or newer) with the 'Desktop development with C++' workload.")


def visual_studio() -> tuple[Path, str]:
    vswhere = find_vswhere()
    common = [str(vswhere), "-latest", "-products", "*"]
    proc = run(common + ["-property", "installationPath"], quiet=True)
    path = proc.stdout.strip()
    version = run(common + ["-property", "installationVersion"], quiet=True).stdout.strip()
    if not path:
        fail("No Visual Studio installation found.",
             "Install VS 2022+ with 'Desktop development with C++'.")
    vs = Path(path)
    msvc = sorted((vs / "VC" / "Tools" / "MSVC").glob("*"), reverse=True)
    if not msvc or not any((m / "bin" / "Hostx64" / "x64" / "cl.exe").is_file() for m in msvc):
        fail(f"MSVC C++ tools are missing in {vs}.",
             "Add the 'MSVC v143+ C++ x64/x86 build tools' component to Visual Studio.")
    return vs, version


def find_cmake(vs: Path) -> Path:
    on_path = shutil.which("cmake")
    if on_path:
        return Path(on_path)
    bundled = vs / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "CMake" / "bin" / "cmake.exe"
    if bundled.is_file():
        return bundled
    for candidate in (Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "CMake" / "bin" / "cmake.exe",):
        if candidate.is_file():
            return candidate
    fail("cmake.exe not found.",
         "Install CMake 3.21+ or add the 'C++ CMake tools for Windows' component to Visual Studio.")


def cmake_version(cmake: Path) -> tuple[int, int, int]:
    out = run([cmake, "--version"], quiet=True).stdout
    m = re.search(r"cmake version (\d+)\.(\d+)\.(\d+)", out)
    if not m:
        fail(f"cannot parse '{cmake} --version'")
    version = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
    if version < (3, 21, 0):
        fail(f"CMake {'.'.join(map(str, version))} is too old, 3.21+ is required.")
    return version


def detect_generator(cmake: Path, vs_version: str) -> str:
    help_text = run([cmake, "--help"], quiet=True).stdout
    major = 0
    m = re.match(r"(\d+)\.", vs_version or "")
    if m:
        major = int(m.group(1))
    if major >= 18 and "Visual Studio 18 2026" in help_text:
        return "Visual Studio 18 2026"
    if "Visual Studio 17 2022" in help_text:
        return "Visual Studio 17 2022"
    fail("This CMake has no Visual Studio 2022/2026 generator.",
         "Update Visual Studio's CMake component or install a newer CMake.")


def check_windows_sdk() -> tuple[Path, str]:
    kits = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Windows Kits" / "10"
    versions = sorted((kits / "Include").glob("10.*")) if (kits / "Include").is_dir() else []
    if not versions:
        fail("Windows SDK not found.",
             "Install the 'Windows 11 SDK' component in Visual Studio.")
    sdk = versions[-1]
    if not (sdk / "um" / "windows.h").is_file():
        fail(f"Windows SDK headers are incomplete in {sdk}.")
    if not (kits / "Lib" / sdk.name / "um" / "x64" / "WindowsApp.lib").is_file():
        fail(f"WindowsApp.lib is missing in SDK {sdk.name}.",
             "Repair the Windows SDK installation (the media-key/SMTC code needs it).")
    if not (sdk / "cppwinrt" / "winrt" / "Windows.Media.Control.h").is_file():
        fail(f"C++/WinRT headers are missing in SDK {sdk.name}.",
             "Install/repair the 'C++/WinRT' component of the Windows SDK.")
    return sdk, sdk.name


def is_elevated() -> bool:
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())  # type: ignore[attr-defined]
    except Exception:
        return False


def integrity_level() -> str:
    """Return low/medium/high/system for the current process ('' when unavailable)."""
    if os.name != "nt":
        return ""
    try:
        advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        TOKEN_QUERY = 0x0008
        TOKEN_INTEGRITY_LEVEL = 25
        kernel32.GetCurrentProcess.restype = ctypes.c_void_p
        advapi32.OpenProcessToken.argtypes = [ctypes.c_void_p, ctypes.c_uint32,
                                              ctypes.POINTER(ctypes.c_void_p)]
        advapi32.OpenProcessToken.restype = ctypes.c_int
        advapi32.GetTokenInformation.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p,
                                                 ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32)]
        advapi32.GetTokenInformation.restype = ctypes.c_int
        token = ctypes.c_void_p()
        if not advapi32.OpenProcessToken(kernel32.GetCurrentProcess(), TOKEN_QUERY,
                                         ctypes.byref(token)):
            return ""
        try:
            size = ctypes.c_uint32(0)
            advapi32.GetTokenInformation(token, TOKEN_INTEGRITY_LEVEL, None, 0, ctypes.byref(size))
            if size.value == 0:
                return ""
            buffer = ctypes.create_string_buffer(size.value)
            if not advapi32.GetTokenInformation(token, TOKEN_INTEGRITY_LEVEL, buffer, size,
                                                ctypes.byref(size)):
                return ""
            # TOKEN_MANDATORY_LABEL = SID_AND_ATTRIBUTES { PSID Sid; DWORD Attributes; }
            sid = ctypes.cast(buffer, ctypes.POINTER(ctypes.c_void_p))[0]
            count = ctypes.cast(sid, ctypes.POINTER(ctypes.c_ubyte))[1]
            advapi32.GetSidSubAuthority.restype = ctypes.POINTER(ctypes.c_uint32)
            advapi32.GetSidSubAuthority.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
            rid = advapi32.GetSidSubAuthority(sid, count - 1).contents.value
            if rid < 0x2000:
                return "low"
            if rid < 0x3000:
                return "medium"
            if rid < 0x4000:
                return "high"
            return "system"
        finally:
            kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
            kernel32.CloseHandle(token)
    except Exception:
        return ""


def free_space_gb(path: Path) -> float:
    usage = shutil.disk_usage(path)
    return usage.free / (1024 ** 3)


def check_network(url: str, timeout: float = 20.0) -> bool:
    try:
        request = urllib.request.Request(url, method="HEAD", headers={"User-Agent": "uni-build"})
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return 200 <= response.status < 400
    except (urllib.error.URLError, OSError, ValueError):
        return False


def check_archive_tool() -> Path:
    tar = shutil.which("tar.exe") or shutil.which("tar")
    if tar:
        return Path(tar)
    seven = shutil.which("7z.exe") or shutil.which("7z")
    if seven:
        return Path(seven)
    fail("Neither tar.exe nor 7z.exe is available to unpack the dependencies.",
         "Windows 10 1803+ ships tar.exe; otherwise install 7-Zip.")


def test_qt_dir(path: Path) -> bool:
    return ((path / "bin" / "windeployqt.exe").is_file()
            and (path / "lib" / "cmake" / "Qt6" / "Qt6Config.cmake").is_file())


def qt_version(qt: Path) -> str:
    qmake = qt / "bin" / "qmake.exe"
    if qmake.is_file():
        proc = run([qmake, "-query", "QT_VERSION"], quiet=True, check=False)
        if proc.returncode == 0 and proc.stdout.strip():
            return proc.stdout.strip()
    qconfig = qt / "mkspecs" / "qconfig.pri"
    if qconfig.is_file():
        m = re.search(r"QT_VERSION\s*=\s*([\w.]+)", qconfig.read_text(encoding="utf-8", errors="replace"))
        if m:
            return m.group(1)
    return "unknown"


def find_qt(explicit: Path | None, deps: Path) -> Path:
    if explicit:
        if not test_qt_dir(explicit):
            fail(f"Qt not found in {explicit}.",
                 "Expected bin\\windeployqt.exe and lib\\cmake\\Qt6\\Qt6Config.cmake - pass the "
                 "msvc2022_64 directory of a Qt 6.5+ installation.")
        return explicit.resolve()
    local = deps / "qt"
    if test_qt_dir(local):
        return local.resolve()
    found: list[Path] = []
    for base in (Path("C:/Qt"), Path("D:/Qt"), Path.home() / "Qt"):
        if not base.is_dir():
            continue
        for version_dir in sorted(base.iterdir(), reverse=True):
            if not version_dir.is_dir():
                continue
            for abi in version_dir.glob("msvc*"):
                if test_qt_dir(abi):
                    found.append(abi)
    if found:
        warn(f"--qt-dir not given, using {found[0]}")
        return found[0].resolve()
    fail("Qt 6.5+ (MSVC 2022 x64) not found.",
         "Install Qt with the Qt online installer or pass --qt-dir C:\\Qt\\6.8.2\\msvc2022_64.")


def check_qt_modules(qt: Path) -> None:
    required = {
        "Qt6QuickControls2": qt / "lib" / "cmake" / "Qt6QuickControls2" / "Qt6QuickControls2Config.cmake",
        "Qt6Core5Compat": qt / "lib" / "cmake" / "Qt6Core5Compat" / "Qt6Core5CompatConfig.cmake",
        "QtQuick.Effects": qt / "qml" / "QtQuick" / "Effects" / "qmldir",
        "Qt5Compat.GraphicalEffects": qt / "qml" / "Qt5Compat" / "GraphicalEffects" / "qmldir",
    }
    missing = [name for name, path in required.items() if not path.exists()]
    if missing:
        fail("Qt installation is missing required modules: " + ", ".join(missing),
             "Add 'Qt 5 Compatibility Module', 'Qt Shader Tools' and 'Qt Quick' in the Qt maintenance tool.")


# ------------------------------------------------------------------------------------------------
# Downloads / archives
# ------------------------------------------------------------------------------------------------
def download(url: str, dest: Path) -> Path:
    if dest.is_file() and dest.stat().st_size > 0:
        info(f"cached {dest.name}")
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_suffix(dest.suffix + ".part")
    info(f"downloading {url}")
    start = time.time()
    try:
        request = urllib.request.Request(url, headers={"User-Agent": "uni-build"})
        with urllib.request.urlopen(request, timeout=120) as response, open(part, "wb") as handle:
            total = int(response.headers.get("Content-Length") or 0)
            done = 0
            last_report = 0.0
            while True:
                chunk = response.read(1 << 20)
                if not chunk:
                    break
                handle.write(chunk)
                done += len(chunk)
                now = time.time()
                if now - last_report > 1.0:
                    last_report = now
                    if total:
                        print(f"      {done / 2**20:6.1f} / {total / 2**20:6.1f} MB", end="\r")
                    else:
                        print(f"      {done / 2**20:6.1f} MB", end="\r")
    except (urllib.error.URLError, OSError) as exc:
        part.unlink(missing_ok=True)
        raise BuildError(f"download failed: {url} ({exc})") from exc
    if not part.is_file() or part.stat().st_size == 0:
        part.unlink(missing_ok=True)
        raise BuildError(f"empty download: {url}")
    part.replace(dest)
    print(f"      {dest.name}: {dest.stat().st_size / 2**20:.1f} MB in {time.time() - start:.1f}s")
    return dest


def extract(archive: Path, dest: Path, tar_tool: Path) -> None:
    dest.mkdir(parents=True, exist_ok=True)
    info(f"extracting {archive.name}")
    if tar_tool.name.lower().startswith("tar"):
        proc = run([tar_tool, "-xf", archive, "-C", dest], capture=True, check=False)
        if proc.returncode != 0:
            raise BuildError(f"tar.exe could not extract {archive.name}: {proc.stderr.strip()}")
        return
    proc = run([tar_tool, "x", "-y", f"-o{dest}", archive], capture=True, check=False)
    if proc.returncode != 0:
        raise BuildError(f"7z could not extract {archive.name}: {proc.stderr.strip()}")


# ------------------------------------------------------------------------------------------------
# Dependencies
# ------------------------------------------------------------------------------------------------
def ensure_ffmpeg(deps: Path, dl: Path, tar_tool: Path) -> None:
    root = deps / "ffmpeg"
    if (root / "include" / "libavcodec" / "avcodec.h").is_file():
        ok(f"FFmpeg: {root}")
        return
    archive = download(FFMPEG_URL, dl / FFMPEG_ARCHIVE)
    tmp = deps / "tmp" / "ffmpeg-extract"
    if tmp.exists():
        shutil.rmtree(tmp, ignore_errors=True)
    extract(archive, tmp, tar_tool)
    tops = [p for p in tmp.iterdir() if p.is_dir()]
    if not tops:
        raise BuildError("unexpected FFmpeg archive layout")
    root.mkdir(parents=True, exist_ok=True)
    for child in tops[0].iterdir():
        target = root / child.name
        if target.exists():
            shutil.rmtree(target, ignore_errors=True) if target.is_dir() else target.unlink()
        shutil.move(str(child), str(target))
    shutil.rmtree(tmp, ignore_errors=True)
    if not (root / "include" / "libavcodec" / "avcodec.h").is_file():
        raise BuildError("FFmpeg extraction did not produce include/libavcodec")
    ok(f"FFmpeg 7.1 shared: {root}")


def ensure_portaudio(deps: Path, dl: Path, src: Path, prefix: Path, build: Path,
                     tar_tool: Path, cmake: Path, generator: str) -> None:
    lib = prefix / "lib" / "portaudio_static.lib"
    if lib.is_file():
        ok(f"PortAudio: {lib}")
        return
    archive = download(PORTAUDIO_URL, dl / PORTAUDIO_ARCHIVE)
    extract(archive, src, tar_tool)
    source = src / PORTAUDIO_DIR
    if not source.is_dir():
        raise BuildError("PortAudio source not extracted")
    # PortAudio still declares cmake_minimum_required(VERSION 2.8); CMake 4 refuses that.
    cmake_lists = source / "CMakeLists.txt"
    text = cmake_lists.read_text(encoding="utf-8", errors="replace")
    patched = re.sub(r"CMAKE_MINIMUM_REQUIRED\(VERSION [\d.]+\)",
                     "CMAKE_MINIMUM_REQUIRED(VERSION 3.5)", text, flags=re.IGNORECASE)
    if patched != text:
        cmake_lists.write_text(patched, encoding="utf-8")
    bdir = build / "deps" / "portaudio"
    run([cmake, "-S", source, "-B", bdir, "-G", generator, "-A", "x64",
         "-DPA_BUILD_SHARED=OFF", "-DPA_BUILD_STATIC=ON", "-DPA_USE_ASIO=OFF",
         "-DPA_DLL_LINK_WITH_STATIC_RUNTIME=OFF"])
    run_stream([cmake, "--build", bdir, "--config", "Release"])
    produced = sorted((bdir / "Release").glob("portaudio_static*.lib"))
    if not produced:
        raise BuildError("PortAudio library was not produced")
    (prefix / "lib").mkdir(parents=True, exist_ok=True)
    (prefix / "include").mkdir(parents=True, exist_ok=True)
    shutil.copy2(produced[0], lib)
    for header in (source / "include").glob("*.h"):
        shutil.copy2(header, prefix / "include" / header.name)
    ok(f"PortAudio static: {produced[0].name}")


def ensure_taglib(deps: Path, dl: Path, src: Path, prefix: Path, build: Path,
                  tar_tool: Path, cmake: Path, generator: str) -> None:
    lib = prefix / "lib" / "tag.lib"
    if lib.is_file():
        ok(f"TagLib: {lib}")
        return
    archive = download(TAGLIB_URL, dl / TAGLIB_ARCHIVE)
    extract(archive, src, tar_tool)
    utf_archive = download(UTFCPP_URL, dl / UTFCPP_ARCHIVE)
    extract(utf_archive, src, tar_tool)
    source = src / TAGLIB_DIR
    utf_source = src / UTFCPP_DIR / "source"
    if not source.is_dir() or not (utf_source / "utf8.h").is_file():
        raise BuildError("TagLib/utfcpp sources not extracted")
    bdir = build / "deps" / "taglib"
    run([cmake, "-S", source, "-B", bdir, "-G", generator, "-A", "x64",
         f"-DCMAKE_INSTALL_PREFIX={prefix}",
         f"-Dutf8cpp_INCLUDE_DIR={utf_source}",
         "-DBUILD_SHARED_LIBS=OFF", "-DTAGLIB_ENABLE_TESTS=OFF",
         "-DTAGLIB_BUILD_EXAMPLES=OFF", "-DBUILD_TESTING=OFF"])
    run_stream([cmake, "--build", bdir, "--config", "Release", "--target", "install"])
    if not lib.is_file():
        raise BuildError("TagLib install did not produce lib\\tag.lib")
    ok(f"TagLib static: {lib}")


def ensure_dependencies(args: argparse.Namespace, deps: Path, dl: Path, src: Path, prefix: Path,
                        build: Path, tar_tool: Path, cmake: Path, generator: str) -> None:
    if args.skip_deps:
        missing = []
        if not (deps / "ffmpeg" / "include" / "libavcodec" / "avcodec.h").is_file():
            missing.append("FFmpeg")
        if not (prefix / "lib" / "portaudio_static.lib").is_file():
            missing.append("PortAudio")
        if not (prefix / "lib" / "tag.lib").is_file():
            missing.append("TagLib")
        if missing:
            fail("--skip-deps was given but these dependencies are missing: " + ", ".join(missing))
        ok("dependencies: reuse --deps-dir")
        return
    if not check_network(FFMPEG_URL):
        warn("download server is not reachable (proxy/firewall?) - only cached archives will be used")
    ensure_ffmpeg(deps, dl, tar_tool)
    ensure_portaudio(deps, dl, src, prefix, build, tar_tool, cmake, generator)
    ensure_taglib(deps, dl, src, prefix, build, tar_tool, cmake, generator)


# ------------------------------------------------------------------------------------------------
# Integrity / permissions
# ------------------------------------------------------------------------------------------------
def set_integrity_medium(path: Path) -> bool:
    """Label `path` (recursively) with medium integrity so a normal user can write there."""
    icacls = shutil.which("icacls")
    if not icacls or not path.exists():
        return False
    proc = subprocess.run([icacls, str(path), "/setintegritylevel", "(OI)(CI)M", "/T", "/C", "/Q"],
                          capture_output=True, text=True,
                          encoding=CONSOLE_ENCODING, errors="replace")
    return proc.returncode == 0


def grant_current_user(path: Path) -> None:
    takeown = shutil.which("takeown")
    icacls = shutil.which("icacls")
    user = os.environ.get("USERNAME", "")
    if not takeown or not icacls or not path.exists():
        return
    subprocess.run([takeown, "/F", str(path), "/R", "/D", "Y"], capture_output=True)
    if user:
        subprocess.run([icacls, str(path), "/grant", f"{user}:(OI)(CI)F", "/T", "/C", "/Q"],
                       capture_output=True)


def check_appdata() -> list[str]:
    """Report app data directories that look unusable for the current user."""
    if integrity_level() == "low":
        return []  # a sandboxed/low-integrity process cannot write anywhere in the profile
    problems: list[str] = []
    local = Path(os.environ.get("LOCALAPPDATA", "")) / "UNI Audio"
    roaming = Path(os.environ.get("APPDATA", "")) / "UNI Audio"
    for path in (local, roaming):
        if not path.exists():
            continue
        probe = path / f".build-probe-{os.getpid()}"
        try:
            with open(probe, "wb") as handle:
                handle.write(b"x")
            probe.unlink()
        except OSError:
            problems.append(str(path))
    return problems


def report_appdata(fix: bool) -> None:
    if integrity_level() == "low":
        warn("process runs with low integrity (sandbox): skipping the app data check")
        return
    problems = check_appdata()
    if not problems:
        ok("app data directories are writable")
        return
    for path in problems:
        warn(f"not writable for this user: {path}")
    if not fix:
        warn("the player will fall back to %TEMP% and show a warning; "
             "rerun with --fix-appdata to repair the folders")
        return
    for raw in problems:
        path = Path(raw)
        grant_current_user(path)
        set_integrity_medium(path)
    problems = check_appdata()
    if problems:
        warn("still not writable: " + ", ".join(problems))
        if not is_elevated():
            warn("repairing the app data folders needs one elevated run: "
                 "start the script 'as administrator' with --fix-appdata")
    else:
        ok("app data directories repaired")


# ------------------------------------------------------------------------------------------------
# Main flow
# ------------------------------------------------------------------------------------------------
def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Build UNI Audio (uni_audio_backend + uni_audio_ui) for Windows x64 / MSVC.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    parser.add_argument("--qt-dir", type=Path, default=None,
                        help="Qt 6.5+ installation for MSVC 2022 x64 (auto-detected when omitted)")
    parser.add_argument("--deps-dir", type=Path, default=ROOT / ".deps",
                        help="where dependencies are downloaded/built")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build",
                        help="CMake build tree")
    parser.add_argument("--dist-dir", type=Path, default=ROOT / "dist",
                        help="deployment folder with the executables and DLLs")
    parser.add_argument("--config", choices=("Release", "Debug"), default="Release",
                        help="build configuration")
    parser.add_argument("--tests", action="store_true", help="also build and run uni_tests")
    parser.add_argument("--skip-deps", action="store_true", help="do not touch dependencies")
    parser.add_argument("--clean", action="store_true", help="delete the build tree first")
    parser.add_argument("--no-deploy", action="store_true", help="build only, skip dist/")
    parser.add_argument("--no-integrity", action="store_true",
                        help="do not relabel dist/ with medium integrity")
    parser.add_argument("--fix-appdata", action="store_true",
                        help="repair %%LOCALAPPDATA%%\\UNI Audio ownership/integrity if it is not writable")
    parser.add_argument("--check-only", action="store_true", help="run tool checks and exit")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4,
                        help="parallel compile jobs")
    args = parser.parse_args(argv)
    args.qt_dir = args.qt_dir.resolve() if args.qt_dir else None
    args.deps_dir = args.deps_dir.resolve()
    args.build_dir = args.build_dir.resolve()
    args.dist_dir = args.dist_dir.resolve()
    return args


def main(argv: list[str]) -> int:
    configure_streams()
    args = parse_args(argv)
    started = time.time()
    print(_c("UNI Audio - Windows build", "1;32"))
    print(f"  repo : {ROOT}")
    print(f"  deps : {args.deps_dir}")
    print(f"  build: {args.build_dir} ({args.config})")
    print(f"  dist : {args.dist_dir}")
    print(f"  python: {sys.version.split()[0]}")

    if is_elevated():
        warn("running elevated: files created by this build will be owned by Administrators.")
        warn("run the script as the normal user, or pass --fix-appdata / relabel dist afterwards.")
    level = integrity_level()
    if level:
        info(f"process integrity: {level}")
    if level == "low":
        warn("a low-integrity (sandboxed) process cannot write to the profile; run the script "
             "from a normal terminal/user session.")
    if free_space_gb(ROOT) < MIN_FREE_GB:
        fail(f"not enough free disk space on {ROOT.anchor} "
             f"({free_space_gb(ROOT):.1f} GB free, {MIN_FREE_GB:.1f} GB required).")

    # ---- 1. toolchain -------------------------------------------------------------------------
    step(1, "Checking the toolchain")
    vs, vs_version = visual_studio()
    ok(f"Visual Studio: {vs} ({vs_version})")
    sdk, sdk_version = check_windows_sdk()
    ok(f"Windows SDK: {sdk_version}")
    cmake = find_cmake(vs)
    ok(f"CMake: {cmake} ({'.'.join(map(str, cmake_version(cmake)))})")
    generator = detect_generator(cmake, vs_version)
    ok(f"Generator: {generator}")
    tar_tool = check_archive_tool()
    ok(f"Archive tool: {tar_tool.name}")

    # ---- 2. Qt --------------------------------------------------------------------------------
    step(2, "Locating Qt")
    qt = find_qt(args.qt_dir, args.deps_dir)
    check_qt_modules(qt)
    ok(f"Qt {qt_version(qt)}: {qt}")

    if args.check_only:
        report_appdata(args.fix_appdata)
        print(_c("\nAll checks passed.", "1;32"))
        return 0

    # ---- 3. dependencies ----------------------------------------------------------------------
    step(3, "Preparing dependencies")
    dl, src, prefix = args.deps_dir / "dl", args.deps_dir / "src", args.deps_dir / "prefix"
    for path in (args.deps_dir, dl, src, prefix):
        path.mkdir(parents=True, exist_ok=True)
    ensure_dependencies(args, args.deps_dir, dl, src, prefix, args.build_dir, tar_tool, cmake, generator)

    # ---- 4. configure -------------------------------------------------------------------------
    step(4, "Configuring")
    if args.clean and args.build_dir.exists():
        info(f"removing {args.build_dir}")
        shutil.rmtree(args.build_dir, ignore_errors=True)
    cfg = [cmake, "-S", ROOT, "-B", args.build_dir, "-G", generator, "-A", "x64",
           f"-DCMAKE_PREFIX_PATH={qt}",
           f"-DUNI_DEPS_DIR={args.deps_dir}",
           f"-DUNI_BUILD_TESTS={'ON' if args.tests else 'OFF'}",
           f"-DCMAKE_BUILD_TYPE={args.config}"]
    run(cfg)

    # ---- 5. build -----------------------------------------------------------------------------
    step(5, f"Building ({args.config})")
    targets = ["uni_audio_backend", "uni_audio_ui"] + (["uni_tests"] if args.tests else [])
    for target in targets:
        run_stream([cmake, "--build", args.build_dir, "--config", args.config,
                    "--target", target, "--parallel", str(args.jobs)])

    backend = next(iter((args.build_dir / "src" / "backend").rglob(f"{args.config}/uni_audio_backend.exe")), None)
    ui = next(iter((args.build_dir / "src" / "ui").rglob(f"{args.config}/uni_audio_ui.exe")), None)
    if not backend or not ui:
        fail("built executables were not found under " + str(args.build_dir))
    ok(f"backend: {backend}")
    ok(f"ui     : {ui}")

    # ---- 6. deploy ----------------------------------------------------------------------------
    if not args.no_deploy:
        step(6, f"Deploying to {args.dist_dir}")
        if args.dist_dir.exists():
            shutil.rmtree(args.dist_dir)
        args.dist_dir.mkdir(parents=True)
        shutil.copy2(backend, args.dist_dir / "uni_audio_backend.exe")
        shutil.copy2(ui, args.dist_dir / "uni_audio_ui.exe")

        windeployqt = qt / "bin" / "windeployqt.exe"
        run_stream([windeployqt, "--release", "--no-translations", "--compiler-runtime",
                    "--qmldir", ROOT / "qml", "--dir", args.dist_dir,
                    args.dist_dir / "uni_audio_ui.exe"])
        run_stream([windeployqt, "--release", "--no-translations", "--compiler-runtime",
                    "--dir", args.dist_dir, args.dist_dir / "uni_audio_backend.exe"])

        for dll in (args.deps_dir / "ffmpeg" / "bin").glob("*.dll"):
            shutil.copy2(dll, args.dist_dir / dll.name)
        for doc in ("README.md", "PORTING_NOTES.md"):
            source = ROOT / doc
            if source.is_file():
                shutil.copy2(source, args.dist_dir / doc)
        count = len(list(args.dist_dir.glob("*.dll")))
        ok(f"deployed: {len(list(args.dist_dir.iterdir()))} entries, {count} DLLs")

        if not args.no_integrity:
            if set_integrity_medium(args.dist_dir):
                ok("dist integrity label: medium")
            else:
                warn("could not set the dist integrity label (icacls failed) - "
                     "run icacls <dist> /setintegritylevel (OI)(CI)M /T")

    # ---- 7. tests -----------------------------------------------------------------------------
    if args.tests:
        step(7, "Running unit tests")
        test_exe = next(iter((args.build_dir / "tests").rglob(f"{args.config}/uni_tests.exe")), None)
        if not test_exe:
            fail("uni_tests.exe was not found")
        env = dict(os.environ)
        env["PATH"] = f"{qt / 'bin'};{args.deps_dir / 'ffmpeg' / 'bin'};" + env.get("PATH", "")
        proc = subprocess.run([str(test_exe)], capture_output=True, text=True,
                              encoding=CONSOLE_ENCODING, errors="replace", env=env)
        tail = (proc.stdout or "").strip().splitlines()[-3:]
        for line in tail:
            print("      " + line)
        if proc.returncode != 0:
            fail(f"unit tests failed (exit {proc.returncode})")
        ok("tests passed")

    # ---- 8. diagnostics -----------------------------------------------------------------------
    step(8, "Post-build checks")
    report_appdata(args.fix_appdata)

    print()
    print(_c("Build finished", "1;32") + f" in {time.time() - started:.1f}s")
    if not args.no_deploy:
        print(f"Run: {args.dist_dir / 'uni_audio_ui.exe'}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except BuildError as error:
        print(f"\n{_c('ERROR:', '1;31')} {error}")
        sys.exit(1)
    except KeyboardInterrupt:
        print("\ninterrupted")
        sys.exit(130)
