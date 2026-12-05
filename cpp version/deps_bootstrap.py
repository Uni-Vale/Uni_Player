#!/usr/bin/env python3
"""Cross-platform dependency bootstrap for UNI Audio (standard library only).

The build drivers must not depend on a hand-installed Qt.  This module implements the same
repository protocol the official Qt online installer uses:

  * read ``Updates.xml`` from download.qt.io (or a mirror),
  * download only the packages this project needs for the *current* platform
    (Windows ``win64_msvc2022_64``, Linux ``linux_gcc_64``),
  * verify every archive against the published ``<archive>.7z.sha1`` sidecar,
  * extract once into ``<deps>/qt/<version>/<arch>`` and reuse that tree forever after.

Nothing is downloaded when a usable Qt already exists in that cache or on the system, so
``build_windows.py`` keeps using an existing ``C:\\Qt\\...`` installation as before.

It can be used on its own:

    python deps_bootstrap.py --find                 # print a usable Qt or exit 1
    python deps_bootstrap.py --version 6.8.2        # ensure/download Qt into .deps/qt
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import locale
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

# ------------------------------------------------------------------------------------------------
# Configuration
# ------------------------------------------------------------------------------------------------
DEFAULT_QT_VERSION = "6.8.2"
QT_MIN_VERSION = (6, 5)
# Addon packages on top of the base "qt.qt6.<digits>.<arch>" package:
#   qt5compat      - Qt5Compat.GraphicalEffects
#   qtshadertools  - required by qt5compat / QtQuick.Effects tooling
#   qtimageformats - extra image formats (covers, drag & drop previews)
QT_ADDONS = ("qt5compat", "qtshadertools", "qtimageformats")

QT_MIRRORS = (
    "https://download.qt.io",
    "https://mirrors.ocf.berkeley.edu/qt",
    "https://mirrors.tuna.tsinghua.edu.cn/qt",
)

USER_AGENT = "uni-audio-build"
CHUNK = 1 << 20


class BootstrapError(RuntimeError):
    """A dependency could not be found, downloaded or unpacked."""

    def __init__(self, message: str, hint: str | None = None):
        super().__init__(message)
        self.hint = hint


def _info(text: str) -> None:
    print(f"   {text}", flush=True)


def _warn(text: str) -> None:
    print(f"   WARN  {text}", flush=True)


def _mb(value: float) -> str:
    return f"{value / 2 ** 20:.1f} MB"


# ------------------------------------------------------------------------------------------------
# Platform description
# ------------------------------------------------------------------------------------------------
@dataclasses.dataclass(frozen=True)
class QtPlatform:
    key: str            # "windows" / "linux"
    repo: str           # path below online/qtsdkrepository/
    arch: str           # package suffix, e.g. win64_msvc2022_64
    deploy_tool: str    # tool that must exist in bin/ ("" when not applicable)

    @property
    def is_windows(self) -> bool:
        return self.key == "windows"


def current_platform() -> QtPlatform:
    if os.name == "nt":
        return QtPlatform("windows", "windows_x86/desktop", "win64_msvc2022_64", "windeployqt.exe")
    if sys.platform.startswith("linux"):
        if os.uname().machine not in ("x86_64", "amd64"):
            raise BootstrapError(
                f"no Qt online repository mapping for {os.uname().machine}",
                "pass --qt-dir pointing at a Qt 6.5+ installation for this architecture")
        return QtPlatform("linux", "linux_x64/desktop", "linux_gcc_64", "")
    raise BootstrapError(f"unsupported platform: {sys.platform}",
                         "pass --qt-dir pointing at a Qt 6.5+ installation")


def _version_tuple(text: str) -> tuple[int, int, int]:
    numbers = [int(part) for part in re.findall(r"\d+", text)[:3]]
    while len(numbers) < 3:
        numbers.append(0)
    return numbers[0], numbers[1], numbers[2]


def _version_key(name: str) -> tuple:
    numbers = [int(part) for part in re.findall(r"\d+", name)]
    return tuple(numbers) if numbers else (0,)


# ------------------------------------------------------------------------------------------------
# HTTP / downloads
# ------------------------------------------------------------------------------------------------
def _http_open(url: str, offset: int = 0, timeout: float = 120.0):
    headers = {"User-Agent": USER_AGENT}
    if offset:
        headers["Range"] = f"bytes={offset}-"
    return urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=timeout)


def _http_read(url: str, timeout: float = 60.0) -> bytes:
    with _http_open(url, timeout=timeout) as response:
        return response.read()


def sha1_file(path: Path) -> str:
    digest = hashlib.sha1()
    with open(path, "rb") as handle:
        while True:
            chunk = handle.read(CHUNK)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def _show_progress(done: int, total: int, started: float) -> None:
    elapsed = max(time.time() - started, 1e-6)
    speed = done / elapsed / 2 ** 20
    if total:
        percent = 100.0 * done / total
        line = (f"      {percent:5.1f}%  {_mb(done)} / {_mb(total)}  "
                f"({speed:5.1f} MB/s)")
    else:
        line = f"      {_mb(done)}  ({speed:5.1f} MB/s)"
    if sys.stdout.isatty():
        print("\r" + line, end="", flush=True)
    elif total:
        # Keep redirected logs readable: a line at every ~10 %.
        marker = int(100.0 * done / total) // 10
        if marker != _show_progress.last_report:
            _show_progress.last_report = marker
            print(line, flush=True)


_show_progress.last_report = -1  # type: ignore[attr-defined]


def _download_once(url: str, part: Path, timeout: float = 120.0) -> None:
    offset = part.stat().st_size if part.is_file() else 0
    try:
        response = _http_open(url, offset=offset, timeout=timeout)
    except urllib.error.HTTPError as exc:
        if exc.code == 416 and offset:
            part.unlink(missing_ok=True)
            response = _http_open(url, timeout=timeout)
            offset = 0
        else:
            raise
    with response:
        status = getattr(response, "status", 200)
        if offset and status != 206:
            offset = 0  # the server ignored Range: restart from the beginning
        total = int(response.headers.get("Content-Length") or 0)
        if status == 206:
            total += offset
        _show_progress.last_report = -1
        started = time.time()
        done = offset
        last = started
        with open(part, "ab" if offset else "wb") as handle:
            while True:
                chunk = response.read(CHUNK)
                if not chunk:
                    break
                handle.write(chunk)
                done += len(chunk)
                if time.time() - last >= 0.5:
                    last = time.time()
                    _show_progress(done, total, started)
    if sys.stdout.isatty():
        print()
    else:
        print(f"      {_mb(part.stat().st_size)} downloaded", flush=True)


def download(urls, dest: Path, sha1: str | None = None, label: str = "") -> Path:
    """Download the first reachable URL into *dest*, resuming and verifying when possible."""
    if isinstance(urls, (str, Path)):
        urls = [str(urls)]
    dest = Path(dest)
    if dest.is_file() and dest.stat().st_size > 0:
        if sha1 is None or sha1_file(dest) == sha1:
            _info(f"cached {dest.name}")
            return dest
        _warn(f"{dest.name}: cached file does not match its SHA-1, re-downloading")
        dest.unlink()
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_name(dest.name + ".part")
    last_error: object = None
    for url in urls:
        for attempt in range(1, 4):
            try:
                _info(f"downloading {url}")
                _download_once(url, part)
                if sha1 is not None:
                    actual = sha1_file(part)
                    if actual != sha1:
                        part.unlink(missing_ok=True)
                        raise BootstrapError(
                            f"SHA-1 mismatch for {dest.name}: expected {sha1}, got {actual}")
                os.replace(part, dest)
                return dest
            except (urllib.error.URLError, OSError, BootstrapError, ValueError) as exc:
                last_error = exc
                _warn(f"attempt {attempt}/3 failed: {exc}")
                time.sleep(min(2 * attempt, 5))
    part.unlink(missing_ok=True)
    raise BootstrapError(f"could not download {label or dest.name}",
                         f"last error: {last_error}; check the network/proxy or pass --no-download")


def _fetch_sha1(urls) -> str | None:
    """Read a ``<archive>.sha1`` sidecar (40 hex characters); best effort."""
    for url in urls:
        try:
            text = _http_read(url, timeout=30).decode("ascii", "replace")
        except (urllib.error.URLError, OSError, ValueError):
            continue
        match = re.search(r"\b([0-9a-fA-F]{40})\b", text)
        if match:
            return match.group(1).lower()
    return None


# ------------------------------------------------------------------------------------------------
# Archives
# ------------------------------------------------------------------------------------------------
def seven_zip() -> str | None:
    for name in ("7z", "7za", "7zr", "7z.exe", "7za.exe", "7zr.exe"):
        found = shutil.which(name)
        if found:
            return found
    for base in (os.environ.get("ProgramFiles"), os.environ.get("ProgramFiles(x86)")):
        if not base:
            continue
        candidate = Path(base) / "7-Zip" / "7z.exe"
        if candidate.is_file():
            return str(candidate)
    return None


def _run_quiet(command: list) -> subprocess.CompletedProcess:
    encoding = locale.getpreferredencoding(False) or "utf-8"
    return subprocess.run([str(item) for item in command], capture_output=True, text=True,
                          encoding=encoding, errors="replace")


def extract_archive(archive: Path, dest: Path) -> None:
    """Extract .7z/.tar.* with whichever tool is available (bsdtar can read 7z on Windows)."""
    archive, dest = Path(archive), Path(dest)
    dest.mkdir(parents=True, exist_ok=True)
    tar = shutil.which("tar")
    seven = seven_zip()
    is_7z = archive.name.lower().endswith(".7z")
    attempts: list[tuple[str, list]] = []
    if is_7z:
        if tar and os.name == "nt":
            attempts.append(("tar.exe (bsdtar)", [tar, "-xf", archive, "-C", dest]))
        if seven:
            attempts.append(("7-Zip", [seven, "x", "-y", f"-o{dest}", archive]))
    else:
        if tar:
            attempts.append(("tar", [tar, "-xf", archive, "-C", dest]))
        if seven:
            attempts.append(("7-Zip", [seven, "x", "-y", f"-o{dest}", archive]))
    if not attempts:
        raise BootstrapError(f"no archive tool to unpack {archive.name}",
                             "Windows ships tar.exe; on Linux install p7zip-full / install 7-Zip")
    errors: list[str] = []
    for tool, command in attempts:
        _info(f"extracting {archive.name} ({tool})")
        result = _run_quiet(command)
        if result.returncode == 0:
            return
        errors.append(f"{tool}: {(result.stderr or result.stdout or '').strip()[-300:]}")
    raise BootstrapError(f"could not extract {archive.name}", "; ".join(errors))


# ------------------------------------------------------------------------------------------------
# Qt repository metadata
# ------------------------------------------------------------------------------------------------
@dataclasses.dataclass(frozen=True)
class QtPackage:
    name: str
    version: str
    archives: tuple
    size: int


def _repo_bases(platform: QtPlatform, version: str, mirror: str | None) -> list[str]:
    digits = version.replace(".", "")
    mirrors = [mirror] if mirror else list(QT_MIRRORS)
    return [f"{root.rstrip('/')}/online/qtsdkrepository/{platform.repo}/"
            f"qt6_{digits}/qt6_{digits}/" for root in mirrors]


def _load_updates(bases: list[str]) -> tuple[dict, str]:
    last: object = None
    for base in bases:
        try:
            data = _http_read(base + "Updates.xml", timeout=60)
        except (urllib.error.URLError, OSError, ValueError) as exc:
            last = exc
            continue
        packages: dict = {}
        try:
            root = ET.fromstring(data)
        except ET.ParseError as exc:
            last = exc
            continue
        for update in root.findall("PackageUpdate"):
            name = (update.findtext("Name") or "").strip()
            if not name:
                continue
            archives = tuple(part.strip() for part in
                             (update.findtext("DownloadableArchives") or "").split(",")
                             if part.strip())
            size = 0
            update_file = update.find("UpdateFile")
            if update_file is not None:
                try:
                    size = int(update_file.get("CompressedSize") or 0)
                except ValueError:
                    size = 0
            packages[name] = QtPackage(name, (update.findtext("Version") or "").strip(),
                                       archives, size)
        return packages, base
    raise BootstrapError("could not download the Qt repository index (Updates.xml)",
                         f"last error: {last}; check the network/proxy")


def package_names(version: str, platform: QtPlatform) -> list[str]:
    digits = version.replace(".", "")
    base = f"qt.qt6.{digits}.{platform.arch}"
    return [base] + [f"qt.qt6.{digits}.addons.{addon}.{platform.arch}" for addon in QT_ADDONS]


def _state_path(target: Path) -> Path:
    return target / ".uni-qt-state.json"


def _load_state(target: Path) -> dict | None:
    try:
        state = json.loads(_state_path(target).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    return state if isinstance(state, dict) else None


def _save_state(target: Path, state: dict) -> None:
    path = _state_path(target)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(state, indent=2), encoding="utf-8")
    os.replace(temporary, path)


def install_qt(version: str, deps_dir: Path, platform: QtPlatform,
               mirror: str | None = None) -> Path:
    """Fetch the Qt packages for *platform* into <deps>/qt/<version>/<arch>."""
    if not re.fullmatch(r"\d+\.\d+\.\d+", version):
        raise BootstrapError(f"invalid Qt version '{version}'", "use a release such as 6.8.2")
    target = Path(deps_dir) / "qt" / version / platform.arch
    bases = _repo_bases(platform, version, mirror)
    packages, base = _load_updates(bases)
    ordered_bases = [base] + [item for item in bases if item != base]

    wanted = package_names(version, platform)
    selected: list[QtPackage] = []
    missing_packages: list[str] = []
    for name in wanted:
        package = packages.get(name)
        if package is None or not package.archives:
            missing_packages.append(name)
        else:
            selected.append(package)
    if missing_packages:
        raise BootstrapError(
            f"Qt {version} for {platform.arch} is incomplete in the repository; missing: "
            + ", ".join(missing_packages),
            "try another --qt-version (e.g. 6.8.2) or pass --qt-dir with an existing Qt")

    total = sum(package.size for package in selected)
    size_text = f"~{total / 2 ** 20:.0f} MB" if total else "archives of unknown size"
    _info(f"Qt {version} ({platform.arch}) is not installed locally; downloading "
          f"{size_text} from {base}")
    _info(f"target: {target}")

    cache = Path(deps_dir) / "dl" / "qt" / version / platform.arch
    cache.mkdir(parents=True, exist_ok=True)
    state = _load_state(target)
    if not state or state.get("version") != version or state.get("arch") != platform.arch:
        state = {"format": 1, "version": version, "arch": platform.arch, "archives": []}
    extracted = set(state.get("archives") or [])

    for package in selected:
        for archive in package.archives:
            if archive in extracted:
                _info(f"already extracted: {archive}")
                continue
            urls = [f"{item}{package.name}/{package.version}{archive}"
                    for item in ordered_bases]
            sha1 = _fetch_sha1([url + ".sha1" for url in urls])
            if sha1 is None:
                _warn(f"no SHA-1 published for {archive}; skipping verification")
            path = download(urls, cache / archive, sha1=sha1, label=archive)
            extract_archive(path, target)
            extracted.add(archive)
            state["archives"] = sorted(extracted)
            _save_state(target, state)

    if not qt_layout_ok(target, platform):
        raise BootstrapError(f"Qt extraction did not produce a usable tree in {target}",
                             "delete that directory and retry")
    problems = qt_missing_modules(target)
    if problems:
        raise BootstrapError(f"downloaded Qt is missing required modules: {', '.join(problems)}",
                             "try --qt-version 6.8.2 or a different --qt-mirror")
    _info(f"Qt {version} installed: {target}")
    return target


# ------------------------------------------------------------------------------------------------
# Qt detection (cache / system)
# ------------------------------------------------------------------------------------------------
def qt_layout_ok(qt: Path, platform: QtPlatform | None = None) -> bool:
    platform = platform or current_platform()
    qt = Path(qt)
    if not (qt / "lib" / "cmake" / "Qt6" / "Qt6Config.cmake").is_file():
        return False
    if platform.deploy_tool and not (qt / "bin" / platform.deploy_tool).is_file():
        return False
    if not platform.is_windows and not ((qt / "bin" / "qmake").exists()
                                        or (qt / "bin" / "qmake6").exists()):
        return False
    return True


def qt_missing_modules(qt: Path) -> list[str]:
    qt = Path(qt)
    required = {
        "Qt6QuickControls2": qt / "lib" / "cmake" / "Qt6QuickControls2" /
                             "Qt6QuickControls2Config.cmake",
        "Qt6Core5Compat": qt / "lib" / "cmake" / "Qt6Core5Compat" /
                          "Qt6Core5CompatConfig.cmake",
        "QtQuick.Effects": qt / "qml" / "QtQuick" / "Effects" / "qmldir",
        "Qt5Compat.GraphicalEffects": qt / "qml" / "Qt5Compat" / "GraphicalEffects" / "qmldir",
    }
    return [name for name, path in required.items() if not path.exists()]


def qt_version_string(qt: Path) -> str:
    qt = Path(qt)
    for executable in ("qmake6", "qmake.exe", "qmake"):
        path = qt / "bin" / executable
        if not path.is_file():
            continue
        result = _run_quiet([path, "-query", "QT_VERSION"])
        if result.returncode == 0 and result.stdout.strip():
            return result.stdout.strip()
    config = qt / "mkspecs" / "qconfig.pri"
    if config.is_file():
        match = re.search(r"QT_VERSION\s*=\s*([\w.]+)",
                          config.read_text(encoding="utf-8", errors="replace"))
        if match:
            return match.group(1)
    return "unknown"


def usable_qt(qt: Path, platform: QtPlatform, min_version=QT_MIN_VERSION) -> tuple[bool, str]:
    if not qt_layout_ok(qt, platform):
        expected = "bin/windeployqt.exe and lib/cmake/Qt6/Qt6Config.cmake" \
            if platform.is_windows else "lib/cmake/Qt6/Qt6Config.cmake"
        return False, f"not a Qt installation ({expected} not found)"
    problems = qt_missing_modules(qt)
    if problems:
        return False, "missing modules: " + ", ".join(problems)
    version = _version_tuple(qt_version_string(qt))
    if version < tuple(min_version):
        return False, f"Qt {'.'.join(map(str, version))} is older than " \
                      f"{'.'.join(map(str, min_version))}"
    return True, ""


def _prepend_unique(items: list[Path], seen: set[str]) -> list[Path]:
    result: list[Path] = []
    for item in items:
        key = str(item).lower() if os.name == "nt" else str(item)
        if key in seen:
            continue
        seen.add(key)
        result.append(item)
    return result


def _prefix_from(path: Path) -> Path | None:
    for parent in [path] + list(path.parents):
        if (parent / "lib" / "cmake" / "Qt6" / "Qt6Config.cmake").is_file():
            return parent
    return None


def _env_qt_candidates() -> list[Path]:
    candidates: list[Path] = []
    for variable in ("QT_DIR", "QT_ROOT", "QTDIR", "Qt6_DIR", "Qt6Core_DIR"):
        value = os.environ.get(variable)
        if not value:
            continue
        prefix = _prefix_from(Path(value))
        if prefix:
            candidates.append(prefix)
    for entry in os.environ.get("CMAKE_PREFIX_PATH", "").split(os.pathsep):
        entry = entry.strip()
        if not entry:
            continue
        prefix = _prefix_from(Path(entry))
        if prefix:
            candidates.append(prefix)
    return candidates


def _qmake_qt_candidates() -> list[Path]:
    candidates: list[Path] = []
    for executable in ("qmake6", "qmake"):
        found = shutil.which(executable)
        if not found:
            continue
        result = _run_quiet([found, "-query", "QT_INSTALL_PREFIX"])
        prefix = result.stdout.strip()
        if result.returncode == 0 and prefix:
            candidates.append(Path(prefix))
    return candidates


def cached_qt_candidates(deps_dir: Path) -> list[Path]:
    root = Path(deps_dir) / "qt"
    if not root.is_dir():
        return []
    candidates: list[Path] = []
    if qt_layout_ok(root):  # layout used by build_windows.ps1 -DownloadQt
        candidates.append(root)
    for version_dir in sorted(root.iterdir(), key=lambda item: _version_key(item.name),
                              reverse=True):
        if not version_dir.is_dir():
            continue
        for abi in sorted(version_dir.iterdir()):
            if abi.is_dir():
                candidates.append(abi)
    return candidates


def system_qt_candidates(platform: QtPlatform | None = None) -> list[Path]:
    platform = platform or current_platform()
    seen: set[str] = set()
    candidates: list[Path] = []
    candidates += _env_qt_candidates()
    candidates += _qmake_qt_candidates()
    if platform.is_windows:
        bases = [Path("C:/Qt"), Path("D:/Qt"), Path.home() / "Qt"]
        for base in bases:
            if not base.is_dir():
                continue
            for version_dir in sorted(base.iterdir(), key=lambda item: _version_key(item.name),
                                      reverse=True):
                if not version_dir.is_dir():
                    continue
                for abi in sorted(version_dir.iterdir()):
                    if abi.is_dir() and abi.name.lower().startswith("msvc"):
                        candidates.append(abi)
    else:
        for base in (Path("/opt/Qt"), Path.home() / "Qt"):
            if not base.is_dir():
                continue
            for version_dir in sorted(base.iterdir(), key=lambda item: _version_key(item.name),
                                      reverse=True):
                if not version_dir.is_dir():
                    continue
                for abi in sorted(version_dir.iterdir()):
                    if abi.is_dir():
                        candidates.append(abi)
        for prefix in (Path("/usr"), Path("/usr/local"), Path("/opt/qt6")):
            candidates.append(prefix)
    return _prepend_unique(candidates, seen)


def find_qt(deps_dir: Path, platform: QtPlatform | None = None,
            min_version=QT_MIN_VERSION) -> Path | None:
    """Return the best usable Qt without downloading anything (cached tree first)."""
    platform = platform or current_platform()
    for candidate in cached_qt_candidates(deps_dir):
        if usable_qt(candidate, platform, min_version)[0]:
            return candidate
    best: Path | None = None
    best_version = (0, 0, 0)
    for candidate in system_qt_candidates(platform):
        ok, reason = usable_qt(candidate, platform, min_version)
        if not ok:
            continue
        version = _version_tuple(qt_version_string(candidate))
        if version > best_version:
            best, best_version = candidate, version
    return best


def ensure_qt(deps_dir: Path, version: str = DEFAULT_QT_VERSION, explicit: Path | None = None,
              allow_download: bool = True, mirror: str | None = None,
              platform: QtPlatform | None = None) -> Path:
    """Locate a usable Qt; download the platform build when none exists yet."""
    platform = platform or current_platform()
    if explicit is not None:
        candidate = Path(explicit).expanduser().resolve()
        ok, reason = usable_qt(candidate, platform)
        if not ok:
            raise BootstrapError(
                f"Qt is not usable in {candidate}: {reason}",
                "pass the msvc2022_64 directory of a Qt 6.5+ installation "
                "(bin\\windeployqt.exe + lib\\cmake\\Qt6\\Qt6Config.cmake)")
        _info(f"using Qt {qt_version_string(candidate)} from {candidate}")
        return candidate

    for candidate in cached_qt_candidates(deps_dir):
        ok, reason = usable_qt(candidate, platform)
        if ok:
            _info(f"cached Qt {qt_version_string(candidate)}: {candidate}")
            return candidate
        if (candidate / "lib" / "cmake" / "Qt6" / "Qt6Config.cmake").is_file():
            _warn(f"ignoring incomplete cached Qt in {candidate}: {reason}")

    best = find_qt(deps_dir, platform)
    if best is not None:
        _info(f"system Qt {qt_version_string(best)}: {best}")
        return best

    if not allow_download:
        raise BootstrapError(
            f"Qt {QT_MIN_VERSION[0]}.{QT_MIN_VERSION[1]}+ not found",
            "install Qt with the Qt online installer, pass --qt-dir, or drop --no-download "
            "so the script fetches Qt into the dependency cache")
    return install_qt(version, deps_dir, platform, mirror)


# ------------------------------------------------------------------------------------------------
# Standalone CLI
# ------------------------------------------------------------------------------------------------
def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Find or download a Qt 6 installation for the current platform.")
    parser.add_argument("--version", default=DEFAULT_QT_VERSION,
                        help="Qt version to download (default: %(default)s)")
    parser.add_argument("--deps-dir", type=Path, default=Path(".deps"),
                        help="dependency cache directory (default: %(default)s)")
    parser.add_argument("--mirror", default=None,
                        help="Qt repository mirror base URL (default: download.qt.io + fallbacks)")
    parser.add_argument("--no-download", action="store_true",
                        help="only search the cache/system, never download")
    parser.add_argument("--find", action="store_true",
                        help="print a usable Qt path and exit (no download)")
    args = parser.parse_args(argv)
    try:
        if args.find:
            found = find_qt(args.deps_dir)
            if found:
                print(found)
                return 0
            print("Qt not found", file=sys.stderr)
            return 1
        print(ensure_qt(args.deps_dir, version=args.version,
                        allow_download=not args.no_download, mirror=args.mirror))
        return 0
    except BootstrapError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        if error.hint:
            print(f"       {error.hint}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
