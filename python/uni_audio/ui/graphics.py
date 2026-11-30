"""Qt graphics bootstrap with OS-only display-GPU discovery.

GPU identification uses Windows User32 display enumeration or Linux DRM
sysfs metadata. It does not load or initialize Vulkan, DXGI, Direct3D,
OpenGL, or any other rendering API. Qt's rendering backend is configured
separately and is initialized later by Qt.
"""

from __future__ import annotations

import ctypes
import logging
import os
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

log = logging.getLogger(__name__)

_BACKEND_ENV = "QSG_RHI_BACKEND"
_DEVICE_ENV = "QT_VK_PHYSICAL_DEVICE_INDEX"


# VkPhysicalDeviceType
_VK_DEVICE_TYPE_NAMES = {
    0: "other",
    1: "integrated",
    2: "discrete",
    3: "virtual",
    4: "cpu",
}


@dataclass(slots=True)
class VulkanDevice:
    index: int
    name: str
    vendor_id: int
    device_id: int
    device_type: str
    luid: tuple[int, int] | None = None


@dataclass(slots=True)
class GraphicsSelection:
    requested: str
    backend: str
    api_name: str
    vulkan_index: int | None = None
    vulkan_devices: list[VulkanDevice] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)
    # Priority-ordered candidates (best first) and the index that is in use.
    chain: list[str] = field(default_factory=list)
    attempt: int = 0

    @property
    def is_fallback(self) -> bool:
        """True only when a lower-priority candidate had to be used."""
        return self.attempt > 0

    @property
    def is_vulkan(self) -> bool:
        return self.backend == "vulkan"





# ---------------------------------------------------------------------------
# Windows: primary display adapter via User32 (no DXGI / DirectX)
# ---------------------------------------------------------------------------


class _DISPLAY_DEVICEW(ctypes.Structure):
    _fields_ = [
        ("cb", ctypes.c_uint32),
        ("DeviceName", ctypes.c_wchar * 32),
        ("DeviceString", ctypes.c_wchar * 128),
        ("StateFlags", ctypes.c_uint32),
        ("DeviceID", ctypes.c_wchar * 128),
        ("DeviceKey", ctypes.c_wchar * 128),
    ]


_DISPLAY_DEVICE_PRIMARY_DEVICE = 0x00000004
_DISPLAY_DEVICE_ATTACHED_TO_DESKTOP = 0x00000001


def windows_primary_gpu() -> tuple[str, str] | None:
    """Return (adapter description, PnP device ID) using User32 only.

    EnumDisplayDevices is a Windows display-management API, not a rendering
    API. It does not create a graphics context or initialize DirectX/DXGI,
    Vulkan, or OpenGL.
    """
    if os.name != "nt":
        return None
    try:
        user32 = ctypes.WinDLL("user32", use_last_error=True)
        enum_devices = user32.EnumDisplayDevicesW
        enum_devices.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.POINTER(_DISPLAY_DEVICEW),
            ctypes.c_uint32,
        ]
        enum_devices.restype = ctypes.c_int

        index = 0
        while True:
            device = _DISPLAY_DEVICEW()
            device.cb = ctypes.sizeof(_DISPLAY_DEVICEW)
            if not enum_devices(None, index, ctypes.byref(device), 0):
                break
            flags = device.StateFlags
            if (
                flags & _DISPLAY_DEVICE_PRIMARY_DEVICE
                and flags & _DISPLAY_DEVICE_ATTACHED_TO_DESKTOP
            ):
                return str(device.DeviceString), str(device.DeviceID)
            index += 1
    except Exception:
        log.debug("Could not determine primary display adapter via User32", exc_info=True)
    return None


# ---------------------------------------------------------------------------
# Linux: primary DRM connector's PCI ids
# ---------------------------------------------------------------------------


def linux_primary_gpu_ids() -> tuple[int, int] | None:
    drm = Path("/sys/class/drm")
    if not drm.is_dir():
        return None
    try:
        connectors = []
        for entry in drm.iterdir():
            if not entry.name.startswith("card") or "-" not in entry.name:
                continue
            status_file = entry / "status"
            try:
                if status_file.read_text(encoding="ascii").strip() != "connected":
                    continue
            except OSError:
                continue
            connector = entry.name.split("-", 1)[1]
            connectors.append((entry, connector))
        if not connectors:
            return None

        def priority(item: tuple[Path, str]) -> int:
            connector = item[1].upper()
            for i, prefix in enumerate(("EDP", "LVDS", "DSI", "HDMI", "DP", "DVI", "VGA")):
                if connector.startswith(prefix):
                    return i
            return 99

        connectors.sort(key=priority)
        entry, _connector = connectors[0]
        card_name = entry.name.split("-", 1)[0]
        device = drm / card_name / "device"
        vendor_text = (device / "vendor").read_text(encoding="ascii").strip()
        device_text = (device / "device").read_text(encoding="ascii").strip()
        return int(vendor_text, 16), int(device_text, 16)
    except Exception:
        log.debug("Could not determine primary DRM GPU", exc_info=True)
        return None


# ---------------------------------------------------------------------------
# Public bootstrap
# ---------------------------------------------------------------------------


_NVIDIA_VENDOR_TAG = "VEN_10DE"


def windows_display_prefers_opengl(device_id: str) -> bool:
    """True when the display adapter is an NVIDIA GPU (PnP id ``VEN_10DE``).

    Qt Quick's Direct3D 11 swap chain loses the window's per-pixel alpha on
    such a display adapter (RTX 3050, Windows 11 23H2: opaque window with
    ``hasAlpha=True``), while the OpenGL renderer is translucent.  Where the
    display is driven by an Intel/AMD adapter Direct3D 11 works, so only the
    adapter that owns the display decides.
    """
    return _NVIDIA_VENDOR_TAG in (device_id or "").upper()


def _describe_primary_gpu(notes: list[str]) -> None:
    """Log the OS-reported display GPU without querying a rendering API."""
    if os.name == "nt":
        primary = windows_primary_gpu()
        if primary is not None:
            name, device_id = primary
            notes.append(f"Primary display adapter (User32): {name} [{device_id}]")
        else:
            notes.append("Windows did not report a primary display adapter")
    elif sys.platform.startswith("linux"):
        primary_ids = linux_primary_gpu_ids()
        if primary_ids is not None:
            vendor, device_id = primary_ids
            notes.append(
                f"Primary DRM GPU (sysfs heuristic): vendor {vendor:#06x}, "
                f"device {device_id:#06x}"
            )
        else:
            notes.append("Could not determine primary DRM GPU from sysfs")


_ATTEMPT_ENV = "UNI_AUDIO_GFX_ATTEMPT"
_ALL_APIS = ("auto", "vulkan", "d3d11", "d3d12", "opengl", "software")


def build_chain(preference: str, platform: str, display_device_id: str = "") -> tuple[list[str], list[str]]:
    """Ordered renderer candidates, most preferred first, plus explanatory notes.

    Priority: 1) the API requested with --gfx, 2) the API preferred for this
    GPU configuration, 3) the platform's default, 4) the remaining safe APIs,
    with the software renderer always last.  Duplicates are dropped.
    """
    notes: list[str] = []
    chain: list[str] = []

    def add(api: str, why: str = "") -> None:
        if api not in chain:
            chain.append(api)
            if why:
                notes.append(why)

    windows = platform == "win32" or platform == "nt"
    if preference != "auto":
        add(preference, f"{preference} requested with --gfx")
    if preference == "software":
        return chain, notes
    if windows and windows_display_prefers_opengl(display_device_id):
        add("opengl", "NVIDIA display adapter prefers OpenGL: Direct3D 11 renders the translucent window opaque there")
    add("d3d11" if windows else "opengl", "platform default")
    if windows:
        for api in ("opengl", "d3d12", "vulkan"):
            add(api)
    else:
        for api in ("vulkan",):
            add(api)
    add("software")
    return chain, notes


def configure_graphics(preference: str = "auto") -> GraphicsSelection:
    """Configure Qt's renderer and return the decision.

    Must run before QGuiApplication/QApplication is created.
    """
    preference = (preference or "auto").strip().lower()
    if preference not in ("auto", "vulkan", "d3d11", "d3d12", "opengl", "software"):
        preference = "auto"

    notes: list[str] = []
    if sys.platform.startswith("linux") and not os.environ.get("QT_QPA_PLATFORM"):
        if os.environ.get("WAYLAND_DISPLAY"):
            # Prefer native Wayland but keep an X11 fallback for compositors
            # that do not expose the required protocols.
            os.environ.setdefault("QT_QPA_PLATFORM", "wayland;xcb")
            notes.append("Qt platform: wayland;xcb (Wayland preferred with X11 fallback)")
        elif os.environ.get("DISPLAY"):
            os.environ.setdefault("QT_QPA_PLATFORM", "xcb")
            notes.append("Qt platform: xcb")
    # The sliders/controllers use custom background and handle delegates, which
    # native platform styles can reject.  The UI is designed against the Basic
    # style, so pin it instead of inheriting a desktop-wide style setting.
    os.environ["QT_QUICK_CONTROLS_STYLE"] = "Basic"


    # GPU discovery is deliberately OS-only. Do not load Vulkan, DXGI,
    # OpenGL, or Direct3D merely to identify the display adapter.
    _describe_primary_gpu(notes)
    devices: list[VulkanDevice] = []
    display_id = ""
    if os.name == "nt":
        primary = windows_primary_gpu()
        if primary is not None:
            display_id = primary[1]
    chain, chain_notes = build_chain(preference, sys.platform, display_id)
    notes.extend(f"Graphics priority: {line}" for line in chain_notes)
    notes.append("Graphics candidates: " + " > ".join(chain))
    try:
        attempt = int(os.environ.get(_ATTEMPT_ENV, "0"))
    except ValueError:
        attempt = 0
    attempt = max(0, min(attempt, len(chain) - 1))
    backend = chain[attempt]
    if attempt:
        notes.append(f"{chain[attempt - 1]} did not start; falling back to {backend}")

    # Selecting a Vulkan physical-device index requires Vulkan enumeration,
    # which is intentionally not performed by this module.
    vulkan_index = None
    os.environ.pop(_DEVICE_ENV, None)

    api_names = {
        "vulkan": "Vulkan",
        "d3d11": "Direct3D 11",
        "d3d12": "Direct3D 12",
        "opengl": "OpenGL",
        "software": "Software (raster)",
    }
    if backend == "software":
        # Qt Quick's software renderer is selected through QT_QUICK_BACKEND,
        # not through the RHI backend variable (RHI has no software backend).
        os.environ["QT_QUICK_BACKEND"] = "software"
        os.environ.pop(_BACKEND_ENV, None)
    else:
        os.environ.pop("QT_QUICK_BACKEND", None)
        os.environ[_BACKEND_ENV] = backend

    selection = GraphicsSelection(
        requested=preference,
        backend=backend,
        api_name=api_names.get(backend, backend),
        vulkan_index=vulkan_index,
        vulkan_devices=devices,
        notes=notes,
        chain=chain,
        attempt=attempt,
    )
    log.info("Graphics backend: %s (requested=%s)", selection.api_name, preference)
    for note in notes:
        log.info("Graphics: %s", note)
    for device in devices:
        log.info(
            "Vulkan device %d: %s [%s] vendor=%#06x device=%#06x",
            device.index,
            device.name,
            device.device_type,
            device.vendor_id,
            device.device_id,
        )
    return selection


def apply_to_qt(graphics_api: Any) -> Any:
    """Call ``QQuickWindow.setGraphicsApi`` with the matching enum.

    Importing PySide6 is deferred to keep :func:`configure_graphics` usable
    before Qt is initialized (and in pure diagnostic scripts).
    """
    from PySide6.QtQuick import QQuickWindow, QSGRendererInterface

    api = QSGRendererInterface.GraphicsApi
    mapping = {
        "vulkan": api.Vulkan,
        "d3d11": api.Direct3D11,
        "d3d12": api.Direct3D12,
        "opengl": api.OpenGL,
        "software": api.Software,
    }
    chosen = mapping.get(os.environ.get(_BACKEND_ENV, "software"), api.Unknown)
    if os.environ.get("QT_QUICK_BACKEND", "").lower() == "software":
        chosen = api.Software
    try:
        if chosen != api.Software:
            # Software rendering is selected with QT_QUICK_BACKEND before the
            # QGuiApplication is created.
            QQuickWindow.setGraphicsApi(chosen)
    except Exception:
        log.exception("QQuickWindow.setGraphicsApi failed")
        return chosen
    return chosen


def log_runtime_graphics(window: Any) -> None:
    try:
        api = window.graphicsApi()
        backend = window.sceneGraphBackend()
        log.info("Qt scene graph: api=%s backend=%s", api, backend)
        from PySide6.QtQuick import QSGRendererInterface

        expected_vulkan = os.environ.get(_BACKEND_ENV, "").lower() == "vulkan"
        actual_vulkan = api == QSGRendererInterface.GraphicsApi.Vulkan
        if expected_vulkan and not actual_vulkan:
            log.warning(
                "The UI is not rendering through Vulkan (actual=%s backend=%s). "
                "Set UNI_AUDIO_GFX=vulkan and check the GPU driver logs for details.",
                api,
                backend,
            )
    except Exception:
        log.debug("Could not inspect runtime graphics API", exc_info=True)
