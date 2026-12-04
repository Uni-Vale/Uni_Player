// Windows: primary display adapter via User32 EnumDisplayDevicesW (no DXGI/DirectX).
#include "graphics.h"

#include <QDebug>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace uni::ui {

std::optional<QPair<int, int>> linuxPrimaryGpuIds() { return std::nullopt; }

std::optional<QPair<QString, QString>> windowsPrimaryGpu() {
    for (DWORD index = 0;; ++index) {
        DISPLAY_DEVICEW device;
        ZeroMemory(&device, sizeof(device));
        device.cb = sizeof(device);
        if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) break;
        const DWORD flags = device.StateFlags;
        if ((flags & DISPLAY_DEVICE_PRIMARY_DEVICE) && (flags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
            return QPair<QString, QString>(QString::fromWCharArray(device.DeviceString),
                                           QString::fromWCharArray(device.DeviceID));
        }
    }
    return std::nullopt;
}

}  // namespace uni::ui
