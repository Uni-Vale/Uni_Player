#pragma once
// Qt graphics bootstrap with OS-only display-GPU discovery (port of ui/graphics.py).
// GPU identification uses User32 display enumeration (Windows) or DRM sysfs (Linux);
// no Vulkan/DXGI/D3D/OpenGL is initialised here. Qt's RHI backend is configured via env.
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QtQuick/QSGRendererInterface>
#include <optional>
#include <utility>

class QQuickWindow;

namespace uni::ui {

struct VulkanDevice {
    int index = 0;
    QString name;
    int vendorId = 0;
    int deviceId = 0;
    QString deviceType;                         // "other"|"integrated"|"discrete"|"virtual"|"cpu"
    std::optional<std::pair<qint64, qint64>> luid;  // (low, high)
};

struct GraphicsSelection {
    QString requested;
    QString backend;      // "vulkan"|"d3d11"|"d3d12"|"opengl"|"software"
    QString apiName;      // "Direct3D 11", "OpenGL", ...
    int vulkanIndex = -1; // -1 = none
    QList<VulkanDevice> vulkanDevices;
    QStringList notes;
    QStringList chain;    // priority-ordered candidates (best first)
    int attempt = 0;      // index in `chain` that is in use

    bool isFallback() const { return attempt > 0; }  // lower-priority candidate in use
    bool isVulkan() const { return backend == QLatin1String("vulkan"); }
};

struct ChainResult {
    QStringList chain;
    QStringList notes;
};

// Windows: (adapter description, PnP device id) of the primary display; nullopt elsewhere / on failure.
std::optional<QPair<QString, QString>> windowsPrimaryGpu();
// Linux: (vendor, device) PCI ids of the primary connected DRM connector; nullopt elsewhere / on failure.
std::optional<QPair<int, int>> linuxPrimaryGpuIds();
// True when the PnP id contains VEN_10DE (NVIDIA): D3D11 loses window alpha there.
bool windowsDisplayPrefersOpengl(const QString& deviceId);
// platform: "win32" / "nt" for Windows, anything else (e.g. "linux") otherwise.
ChainResult buildChain(const QString& preference, const QString& platform, const QString& displayDeviceId = QString());

// Must run before QGuiApplication is created. `attempt` (>0) overrides/raises the
// value read from env UNI_AUDIO_GFX_ATTEMPT (relaunch fallback).
GraphicsSelection configureGraphics(const QString& preference = QStringLiteral("auto"), int attempt = 0);
// Calls QQuickWindow::setGraphicsApi with the matching enum (Software: skipped, QT_QUICK_BACKEND).
QSGRendererInterface::GraphicsApi applyToQt(const GraphicsSelection& selection);
void logRuntimeGraphics(QQuickWindow* window);

}  // namespace uni::ui
