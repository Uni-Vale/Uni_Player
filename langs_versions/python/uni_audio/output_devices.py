"""System default-output discovery and PortAudio device selection.

PortAudio caches its device list and default endpoints at initialization time.
That is fine for a normal application, but a media player must follow the
system mixer when the user plugs in headphones or switches the default output.
This module provides two things:

* :class:`DefaultOutputMonitor` polls the *real* system default endpoint:
  Windows Core Audio (IMMDeviceEnumerator) on Windows and PipeWire/PulseAudio
  (``pactl``/``wpctl``) on Linux.  The result is a friendly name plus a stable
  identifier, not a PortAudio index (indices change when a device appears or
  disappears).
* :func:`query_output_devices` / :func:`select_candidates` translate that hint
  into an ordered list of PortAudio devices.  The preferred system device comes
  first; the old PortAudio default and the remaining outputs are fallbacks, so
  a Bluetooth headset disappearing cannot leave the player stuck on an invalid
  index.

``refresh_portaudio`` is used by the device watcher only after the output
stream has been closed; it makes PortAudio rebuild its device list so a
reconnected device gets a fresh index.
"""

from __future__ import annotations

import ctypes
import logging
import os
import shutil
import subprocess
import sys
import threading
from dataclasses import dataclass, replace
from typing import Any, Iterable

import sounddevice as sd

log = logging.getLogger(__name__)

_REFRESH_LOCK = threading.Lock()


@dataclass(frozen=True, slots=True)
class DefaultOutput:
    """The current system default output endpoint."""

    name: str
    identifier: str = ""
    source: str = ""

    @property
    def key(self) -> str:
        value = self.identifier or self.name
        return " ".join(value.casefold().split())


@dataclass(frozen=True, slots=True)
class OutputDeviceInfo:
    index: int
    name: str
    hostapi: str
    max_output_channels: int
    default_samplerate: float
    endpoint_id: str = ""
    default_key: str = ""

    @property
    def signature(self) -> tuple[Any, ...]:
        # The index is intentionally excluded: PortAudio renumbers devices
        # when bluetooth/HDMI endpoints appear, while hostapi+name+rate stays
        # stable for the same physical endpoint.  The endpoint id disambiguates
        # two identically named USB DACs.
        return (self.hostapi, self.name, round(float(self.default_samplerate), 3))


def normalize_name(value: str) -> str:
    """Case/punctuation-insensitive comparison key for device names."""
    return "".join(ch for ch in str(value).casefold() if ch.isalnum())


def _name_matches(device: OutputDeviceInfo, hint: DefaultOutput) -> int:
    """Return a match quality (lower is better) or -1 for no match."""
    device_name = normalize_name(device.name)
    if not device_name:
        return -1
    strong = -1
    weak = -1
    for raw in (hint.name, hint.identifier):
        needle = normalize_name(raw)
        if not needle:
            continue
        if device_name == needle:
            strong = 0
        elif needle and (needle in device_name or device_name in needle):
            weak = 1 if weak < 0 else weak
    return strong if strong >= 0 else weak


def _hostapi_rank(name: str) -> int:
    lowered = str(name).casefold()
    if os.name == "nt":
        order = ("wasapi", "wdm-ks", "directsound", "mme")
    else:
        order = ("pipewire", "pulse", "pipewire-pulse", "alsa", "jack", "oss")
    for position, candidate in enumerate(order):
        if candidate in lowered:
            return position
    return len(order) + 1


def match_hint(devices: Iterable[OutputDeviceInfo], hint: DefaultOutput | None) -> OutputDeviceInfo | None:
    """Return the best PortAudio device for a system default hint."""
    if hint is None:
        return None
    best: tuple[int, int, int, OutputDeviceInfo] | None = None
    for device in devices:
        quality = _name_matches(device, hint)
        if quality < 0:
            continue
        # Prefer an exact name match, then the preferred host API, then the
        # lowest index (PortAudio lists the active endpoints first).
        key = (quality, _hostapi_rank(device.hostapi), device.index, device)
        if best is None or key[:3] < best[:3]:
            best = key
    return best[3] if best is not None else None


def query_output_devices() -> list[OutputDeviceInfo]:
    """Return all PortAudio devices that can play audio."""
    try:
        devices = sd.query_devices()
        hostapis = sd.query_hostapis()
    except Exception:
        log.debug("PortAudio device query failed", exc_info=True)
        return []
    result: list[OutputDeviceInfo] = []
    for raw in devices:
        try:
            channels = int(raw.get("max_output_channels", 0))
            index = int(raw.get("index", len(result)))
        except (TypeError, ValueError):
            continue
        if channels <= 0:
            continue
        try:
            hostapi = str(hostapis[int(raw.get("hostapi", 0))]["name"])
        except Exception:
            hostapi = str(raw.get("hostapi", ""))
        try:
            rate = float(raw.get("default_samplerate", 0) or 0)
        except (TypeError, ValueError):
            rate = 0.0
        result.append(
            OutputDeviceInfo(
                index=index,
                name=str(raw.get("name", f"Device {index}")),
                hostapi=hostapi,
                max_output_channels=channels,
                default_samplerate=rate,
            )
        )
    return result


def _portaudio_default_index() -> int | None:
    try:
        default = sd.query_devices(kind="output")
        return int(default["index"])
    except Exception:
        try:
            return int(sd.default.device[1])
        except Exception:
            return None


def select_candidates(
    devices: list[OutputDeviceInfo],
    hint: DefaultOutput | None = None,
    *,
    portaudio_default_index: int | None = None,
    override: str | None = None,
) -> list[OutputDeviceInfo]:
    """Return output devices ordered from most to least desirable.

    The environment override (``UNI_AUDIO_DEVICE``) wins, then the system
    default hint, then PortAudio's own default, then all remaining outputs.
    Synthetic ``devices`` lists make this function easy to unit test.
    """
    if not devices:
        return []

    override = (override if override is not None else os.environ.get("UNI_AUDIO_DEVICE", "")).strip()
    if override:
        if override.lstrip("-").isdigit():
            wanted_index = int(override)
            matches = [device for device in devices if device.index == wanted_index]
        else:
            needle = override.casefold()
            matches = [device for device in devices if needle in device.name.casefold()]
        if not matches:
            log.warning("UNI_AUDIO_DEVICE=%r did not match an output device", override)
        return matches

    ordered: list[OutputDeviceInfo] = []
    seen: set[int] = set()

    def add(device: OutputDeviceInfo | None, default_key: str = "", endpoint_id: str = "") -> None:
        if device is None or device.index in seen:
            return
        seen.add(device.index)
        ordered.append(
            replace(
                device,
                default_key=default_key,
                endpoint_id=endpoint_id or device.endpoint_id,
            )
        )

    hinted = match_hint(devices, hint)
    add(
        hinted,
        hint.key if hint is not None else "",
        hint.identifier if hint is not None else "",
    )

    if portaudio_default_index is not None:
        for device in devices:
            if device.index == portaudio_default_index:
                add(device, hint.key if hint is not None else "")
                break

    remaining = sorted(
        (device for device in devices if device.index not in seen),
        key=lambda device: (_hostapi_rank(device.hostapi), device.name.casefold(), device.index),
    )
    for device in remaining:
        add(device)
    return ordered


def _portaudio_hint() -> DefaultOutput | None:
    try:
        device = sd.query_devices(kind="output")
    except Exception:
        return None
    try:
        return DefaultOutput(name=str(device.get("name", "")), source="portaudio")
    except Exception:
        return None


# ---------------------------------------------------------------------------
# Windows Core Audio (COM) default endpoint
# ---------------------------------------------------------------------------

if os.name == "nt":  # pragma: no branch - platform-specific definitions
    _HRESULT = ctypes.c_long
    _CLSCTX_ALL = 23
    _STGM_READ = 0
    _E_RENDER = 0
    _E_CONSOLE = 0
    _VT_LPWSTR = 31
    _COINIT_MULTITHREADED = 0x0
    _COINIT_APARTMENTTHREADED = 0x2
    _RPC_E_CHANGED_MODE = -2147417850

    class _GUID(ctypes.Structure):
        _fields_ = [
            ("Data1", ctypes.c_uint32),
            ("Data2", ctypes.c_uint16),
            ("Data3", ctypes.c_uint16),
            ("Data4", ctypes.c_ubyte * 8),
        ]

        @classmethod
        def from_string(cls, value: str) -> "_GUID":
            import uuid

            parsed = uuid.UUID(value)
            raw = parsed.bytes
            result = cls()
            result.Data1 = parsed.time_low
            result.Data2 = parsed.time_mid
            result.Data3 = parsed.time_hi_version
            for index in range(8):
                result.Data4[index] = raw[8 + index]
            return result

    class _PROPERTYKEY(ctypes.Structure):
        _fields_ = [("fmtid", _GUID), ("pid", ctypes.c_uint32)]

    class _PROPVARIANT(ctypes.Structure):
        _fields_ = [
            ("vt", ctypes.c_ushort),
            ("wReserved1", ctypes.c_ushort),
            ("wReserved2", ctypes.c_ushort),
            ("wReserved3", ctypes.c_ushort),
            ("value", ctypes.c_void_p),
            ("padding", ctypes.c_void_p),
        ]

    _IUnknown_QI = ctypes.WINFUNCTYPE(
        _HRESULT, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)
    )
    _IUnknown_AddRef = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)
    _IUnknown_Release = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)
    _GetDefaultAudioEndpoint = ctypes.WINFUNCTYPE(
        _HRESULT,
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.POINTER(ctypes.c_void_p),
    )
    _OpenPropertyStore = ctypes.WINFUNCTYPE(
        _HRESULT, ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p)
    )
    _GetValue = ctypes.WINFUNCTYPE(
        _HRESULT,
        ctypes.c_void_p,
        ctypes.POINTER(_PROPERTYKEY),
        ctypes.POINTER(_PROPVARIANT),
    )
    _GetId = ctypes.WINFUNCTYPE(_HRESULT, ctypes.c_void_p, ctypes.POINTER(ctypes.c_wchar_p))

    class _IMMDeviceEnumeratorVtbl(ctypes.Structure):
        _fields_ = [
            ("QueryInterface", _IUnknown_QI),
            ("AddRef", _IUnknown_AddRef),
            ("Release", _IUnknown_Release),
            ("EnumAudioEndpoints", ctypes.c_void_p),
            ("GetDefaultAudioEndpoint", _GetDefaultAudioEndpoint),
            ("GetDevice", ctypes.c_void_p),
            ("RegisterEndpointNotificationCallback", ctypes.c_void_p),
            ("UnregisterEndpointNotificationCallback", ctypes.c_void_p),
        ]

    class _IMMDeviceVtbl(ctypes.Structure):
        _fields_ = [
            ("QueryInterface", _IUnknown_QI),
            ("AddRef", _IUnknown_AddRef),
            ("Release", _IUnknown_Release),
            ("Activate", ctypes.c_void_p),
            ("OpenPropertyStore", _OpenPropertyStore),
            ("GetId", _GetId),
            ("GetState", ctypes.c_void_p),
        ]

    class _IPropertyStoreVtbl(ctypes.Structure):
        _fields_ = [
            ("QueryInterface", _IUnknown_QI),
            ("AddRef", _IUnknown_AddRef),
            ("Release", _IUnknown_Release),
            ("GetCount", ctypes.c_void_p),
            ("GetAt", ctypes.c_void_p),
            ("GetValue", _GetValue),
            ("SetValue", ctypes.c_void_p),
            ("Commit", ctypes.c_void_p),
        ]

    class _COMObject(ctypes.Structure):
        _fields_ = [("lpVtbl", ctypes.c_void_p)]

    def _vtable(obj_ptr: ctypes.c_void_p, table_type: Any) -> Any:
        pointer = ctypes.cast(obj_ptr, ctypes.POINTER(_COMObject))
        table = ctypes.cast(pointer.contents.lpVtbl, ctypes.POINTER(table_type))
        return table.contents

    class _WindowsEndpointMonitor:
        _CLSID_MMDeviceEnumerator = _GUID.from_string("BCDE0395-E52F-467C-8E3D-C4579291692E")
        _IID_IMMDeviceEnumerator = _GUID.from_string("A95664D2-9614-4F35-A746-DE8DB63617E6")
        _PKEY_Device_FriendlyName = _PROPERTYKEY(
            _GUID.from_string("a45c254e-df1c-4efd-8020-67d146a850e0"), 14
        )

        def __init__(self) -> None:
            self._ole32 = ctypes.WinDLL("ole32", use_last_error=True)
            self._ole32.CoInitializeEx.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
            self._ole32.CoInitializeEx.restype = _HRESULT
            self._ole32.CoCreateInstance.argtypes = [
                ctypes.POINTER(_GUID),
                ctypes.c_void_p,
                ctypes.c_uint32,
                ctypes.POINTER(_GUID),
                ctypes.POINTER(ctypes.c_void_p),
            ]
            self._ole32.CoCreateInstance.restype = _HRESULT
            self._ole32.PropVariantClear.argtypes = [ctypes.POINTER(_PROPVARIANT)]
            self._ole32.PropVariantClear.restype = _HRESULT
            self._ole32.CoTaskMemFree.argtypes = [ctypes.c_void_p]
            self._ole32.CoTaskMemFree.restype = None

            self._com_initialized = False
            self._enumerator: ctypes.c_void_p | None = None
            result = self._ole32.CoInitializeEx(None, _COINIT_MULTITHREADED)
            if result in (0, 1) or result == _RPC_E_CHANGED_MODE:
                self._com_initialized = result in (0, 1)
            else:
                log.debug("CoInitializeEx failed: %#x", result & 0xFFFFFFFF)

            enumerator = ctypes.c_void_p()
            result = self._ole32.CoCreateInstance(
                ctypes.byref(self._CLSID_MMDeviceEnumerator),
                None,
                _CLSCTX_ALL,
                ctypes.byref(self._IID_IMMDeviceEnumerator),
                ctypes.byref(enumerator),
            )
            if result == 0:
                self._enumerator = enumerator
            else:
                log.debug("Cannot create MMDeviceEnumerator: %#x", result & 0xFFFFFFFF)

        def _read_device(self, device_ptr: ctypes.c_void_p) -> tuple[str, str]:
            table = _vtable(device_ptr, _IMMDeviceVtbl)
            name = ""
            endpoint_id = ""
            store_ptr = ctypes.c_void_p()
            store = None
            if table.OpenPropertyStore(device_ptr, _STGM_READ, ctypes.byref(store_ptr)) == 0:
                try:
                    store = _vtable(store_ptr, _IPropertyStoreVtbl)
                    value = _PROPVARIANT()
                    if (
                        store.GetValue(
                            store_ptr,
                            ctypes.byref(self._PKEY_Device_FriendlyName),
                            ctypes.byref(value),
                        )
                        == 0
                    ):
                        try:
                            if value.vt == _VT_LPWSTR and value.value:
                                name = ctypes.wstring_at(value.value)
                        finally:
                            self._ole32.PropVariantClear(ctypes.byref(value))
                finally:
                    if store is not None:
                        try:
                            store.Release(store_ptr)
                        except Exception:
                            pass
            id_ptr = ctypes.c_wchar_p()
            if table.GetId(device_ptr, ctypes.byref(id_ptr)) == 0 and id_ptr.value:
                endpoint_id = id_ptr.value
                self._ole32.CoTaskMemFree(ctypes.cast(id_ptr, ctypes.c_void_p))
            return name, endpoint_id

        def poll(self) -> DefaultOutput | None:
            if self._enumerator is None:
                return None
            device_ptr = ctypes.c_void_p()
            try:
                table = _vtable(self._enumerator, _IMMDeviceEnumeratorVtbl)
                result = table.GetDefaultAudioEndpoint(
                    self._enumerator, _E_RENDER, _E_CONSOLE, ctypes.byref(device_ptr)
                )
                if result != 0 or not device_ptr.value:
                    return None
                name, endpoint_id = self._read_device(device_ptr)
                if name or endpoint_id:
                    return DefaultOutput(
                        name=name or endpoint_id,
                        identifier=endpoint_id,
                        source="windows-coreaudio",
                    )
                return None
            except Exception:
                log.debug("Windows default endpoint query failed", exc_info=True)
                return None
            finally:
                if device_ptr.value:
                    try:
                        _vtable(device_ptr, _IMMDeviceVtbl).Release(device_ptr)
                    except Exception:
                        pass

        def close(self) -> None:
            if self._enumerator is not None:
                try:
                    _vtable(self._enumerator, _IMMDeviceEnumeratorVtbl).Release(self._enumerator)
                except Exception:
                    pass
                self._enumerator = None
            if self._com_initialized:
                try:
                    self._ole32.CoUninitialize()
                except Exception:
                    pass
                self._com_initialized = False


# ---------------------------------------------------------------------------
# Linux PipeWire / PulseAudio default sink
# ---------------------------------------------------------------------------


def _run_tool(arguments: list[str], timeout: float = 0.8) -> str:
    try:
        completed = subprocess.run(
            arguments,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            check=False,
            timeout=timeout,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
    except (OSError, subprocess.SubprocessError):
        return ""
    return completed.stdout if completed.returncode == 0 else ""


def _pactl_sink_description(sink: str) -> str:
    text = _run_tool(["pactl", "list", "sinks"], timeout=1.0)
    current: str | None = None
    description = ""
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("Name:"):
            current = stripped.split(":", 1)[1].strip()
        elif stripped.startswith("Description:") and current == sink:
            description = stripped.split(":", 1)[1].strip()
            break
    return description


def _linux_default_sink() -> DefaultOutput | None:
    if shutil.which("pactl"):
        sink = _run_tool(["pactl", "get-default-sink"]).strip()
        if sink:
            return DefaultOutput(
                name=_pactl_sink_description(sink) or sink,
                identifier=sink,
                source="pactl",
            )
    if shutil.which("wpctl"):
        text = _run_tool(["wpctl", "inspect", "@DEFAULT_AUDIO_SINK@"], timeout=1.0)
        name = ""
        identifier = ""
        for line in text.splitlines():
            stripped = line.strip()
            if stripped.startswith("node.description ="):
                name = stripped.split("=", 1)[1].strip().strip('"')
            elif stripped.startswith("node.name ="):
                identifier = stripped.split("=", 1)[1].strip().strip('"')
        if name or identifier:
            return DefaultOutput(
                name=name or identifier,
                identifier=identifier,
                source="pipewire",
            )
    return None


class DefaultOutputMonitor:
    """Poll the system default output without trusting a cached index."""

    def __init__(self) -> None:
        self._impl: Any = None
        self._last: DefaultOutput | None = None
        if os.name == "nt":
            try:
                self._impl = _WindowsEndpointMonitor()
            except Exception:
                log.debug("Core Audio monitor unavailable", exc_info=True)
        elif sys.platform.startswith("linux"):
            self._impl = "linux"

    def poll(self) -> DefaultOutput | None:
        hint: DefaultOutput | None = None
        try:
            if os.name == "nt" and self._impl is not None:
                hint = self._impl.poll()
            elif sys.platform.startswith("linux"):
                hint = _linux_default_sink()
        except Exception:
            log.debug("Default output poll failed", exc_info=True)
        if hint is None:
            hint = _portaudio_hint()
        self._last = hint
        return hint

    @property
    def last(self) -> DefaultOutput | None:
        return self._last

    def close(self) -> None:
        if os.name == "nt" and self._impl is not None:
            try:
                self._impl.close()
            except Exception:
                pass
        self._impl = None


# ---------------------------------------------------------------------------
# PortAudio refresh and convenience API
# ---------------------------------------------------------------------------


def refresh_portaudio() -> bool:
    """Rebuild PortAudio's device list (only safe when no stream is open)."""
    with _REFRESH_LOCK:
        try:
            sd._terminate()  # type: ignore[attr-defined]
        except Exception:
            log.debug("PortAudio terminate failed", exc_info=True)
        try:
            sd._initialize()  # type: ignore[attr-defined]
            return True
        except Exception:
            log.debug("PortAudio initialize failed", exc_info=True)
            return False


def find_output_device() -> OutputDeviceInfo | None:
    """Return the preferred system output for the current moment."""
    monitor = DefaultOutputMonitor()
    try:
        hint = monitor.poll()
    finally:
        monitor.close()
    devices = query_output_devices()
    candidates = select_candidates(
        devices,
        hint,
        portaudio_default_index=_portaudio_default_index(),
    )
    return candidates[0] if candidates else None


def describe_devices(devices: Iterable[OutputDeviceInfo]) -> str:
    return ", ".join(f"{device.index}:{device.name} [{device.hostapi}]" for device in devices)


# Re-exported for tests/backends that used the old helper name.
__all__ = [
    "DefaultOutput",
    "DefaultOutputMonitor",
    "OutputDeviceInfo",
    "describe_devices",
    "find_output_device",
    "match_hint",
    "normalize_name",
    "query_output_devices",
    "refresh_portaudio",
    "select_candidates",
]
