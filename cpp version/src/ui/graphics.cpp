#include "graphics.h"

#include <QByteArray>
#include <QDebug>
#include <QtQuick/QQuickWindow>
#include <algorithm>

namespace uni::ui {

namespace {
constexpr const char* kBackendEnv = "QSG_RHI_BACKEND";
constexpr const char* kDeviceEnv = "QT_VK_PHYSICAL_DEVICE_INDEX";
constexpr const char* kAttemptEnv = "UNI_AUDIO_GFX_ATTEMPT";

#ifdef Q_OS_WIN
constexpr bool kIsWindows = true;
#else
constexpr bool kIsWindows = false;
#endif

QString hex4(int v) { return QStringLiteral("0x%1").arg(v, 4, 16, QLatin1Char('0')); }
}  // namespace

bool windowsDisplayPrefersOpengl(const QString& deviceId) {
    return deviceId.toUpper().contains(QLatin1String("VEN_10DE"));
}

ChainResult buildChain(const QString& preference, const QString& platform, const QString& displayDeviceId) {
    ChainResult r;
    auto add = [&](const QString& api, const QString& why = QString()) {
        if (!r.chain.contains(api)) {
            r.chain.push_back(api);
            if (!why.isEmpty()) r.notes.push_back(why);
        }
    };
    const bool windows = platform == QLatin1String("win32") || platform == QLatin1String("nt");
    if (preference != QLatin1String("auto"))
        add(preference, preference + QStringLiteral(" requested with --gfx"));
    if (preference == QLatin1String("software")) return r;
    if (windows && windowsDisplayPrefersOpengl(displayDeviceId))
        add(QStringLiteral("opengl"),
            QStringLiteral("NVIDIA display adapter prefers OpenGL: Direct3D 11 renders the translucent window opaque there"));
    add(windows ? QStringLiteral("d3d11") : QStringLiteral("opengl"), QStringLiteral("platform default"));
    if (windows) {
        for (const char* api : {"opengl", "d3d12", "vulkan"}) add(QLatin1String(api));
    } else {
        add(QStringLiteral("vulkan"));
    }
    add(QStringLiteral("software"));
    return r;
}

GraphicsSelection configureGraphics(const QString& preferenceIn, int attemptIn) {
    QString preference = preferenceIn.trimmed().toLower();
    if (preference.isEmpty()) preference = QStringLiteral("auto");
    static const QStringList allApis = {"auto", "vulkan", "d3d11", "d3d12", "opengl", "software"};
    if (!allApis.contains(preference)) preference = QStringLiteral("auto");

    QStringList notes;
#ifdef Q_OS_LINUX
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        if (!qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")) {
            qputenv("QT_QPA_PLATFORM", "wayland;xcb");
            notes << QStringLiteral("Qt platform: wayland;xcb (Wayland preferred with X11 fallback)");
        } else if (!qEnvironmentVariableIsEmpty("DISPLAY")) {
            qputenv("QT_QPA_PLATFORM", "xcb");
            notes << QStringLiteral("Qt platform: xcb");
        }
    }
#endif
    // The UI is designed against the Basic style; pin it.
    qputenv("QT_QUICK_CONTROLS_STYLE", "Basic");

    // GPU discovery is OS-only: no rendering API is loaded to identify the adapter.
    QString displayId;
    if (kIsWindows) {
        auto primary = windowsPrimaryGpu();
        if (primary) {
            displayId = primary->second;
            notes << QStringLiteral("Primary display adapter (User32): %1 [%2]").arg(primary->first, primary->second);
        } else {
            notes << QStringLiteral("Windows did not report a primary display adapter");
        }
    } else {
#ifdef Q_OS_LINUX
        auto ids = linuxPrimaryGpuIds();
        if (ids)
            notes << QStringLiteral("Primary DRM GPU (sysfs heuristic): vendor %1, device %2")
                         .arg(hex4(ids->first), hex4(ids->second));
        else
            notes << QStringLiteral("Could not determine primary DRM GPU from sysfs");
#endif
    }

    const ChainResult cr = buildChain(preference, kIsWindows ? QStringLiteral("win32") : QStringLiteral("linux"), displayId);
    for (const QString& line : cr.notes) notes << QStringLiteral("Graphics priority: ") + line;
    notes << QStringLiteral("Graphics candidates: ") + cr.chain.join(QStringLiteral(" > "));

    bool ok = false;
    int attempt = QString::fromLatin1(qgetenv(kAttemptEnv)).toInt(&ok);
    if (!ok) attempt = 0;
    attempt = std::max(attempt, attemptIn);
    attempt = std::max(0, std::min(attempt, int(cr.chain.size()) - 1));
    const QString backend = cr.chain.at(attempt);
    if (attempt) notes << QStringLiteral("%1 did not start; falling back to %2").arg(cr.chain.at(attempt - 1), backend);

    // Vulkan device selection would need Vulkan enumeration, intentionally not performed (as Python).
    qunsetenv(kDeviceEnv);

    QString apiName = backend;
    if (backend == "vulkan") apiName = "Vulkan";
    else if (backend == "d3d11") apiName = "Direct3D 11";
    else if (backend == "d3d12") apiName = "Direct3D 12";
    else if (backend == "opengl") apiName = "OpenGL";
    else if (backend == "software") apiName = "Software (raster)";

    if (backend == "software") {
        qputenv("QT_QUICK_BACKEND", "software");
        qunsetenv(kBackendEnv);
    } else {
        qunsetenv("QT_QUICK_BACKEND");
        qputenv(kBackendEnv, backend.toLatin1());
    }

    GraphicsSelection s;
    s.requested = preference;
    s.backend = backend;
    s.apiName = apiName;
    s.vulkanIndex = -1;
    s.notes = notes;
    s.chain = cr.chain;
    s.attempt = attempt;
    qInfo().noquote() << QStringLiteral("Graphics backend: %1 (requested=%2)").arg(apiName, preference);
    for (const QString& n : notes) qInfo().noquote() << "Graphics:" << n;
    return s;
}

QSGRendererInterface::GraphicsApi applyToQt(const GraphicsSelection&) {
    using Api = QSGRendererInterface::GraphicsApi;
    const QByteArray be = qgetenv(kBackendEnv);
    Api chosen = Api::Unknown;
    const QByteArray key = be.isEmpty() ? QByteArray("software") : be;
    if (key == "vulkan") chosen = Api::Vulkan;
    else if (key == "d3d11") chosen = Api::Direct3D11;
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    else if (key == "d3d12") chosen = Api::Direct3D12;
#endif
    else if (key == "opengl") chosen = Api::OpenGL;
    else if (key == "software") chosen = Api::Software;
    if (qgetenv("QT_QUICK_BACKEND").toLower() == "software") chosen = Api::Software;
    // Software rendering is selected with QT_QUICK_BACKEND before QGuiApplication exists.
    if (chosen != Api::Software) QQuickWindow::setGraphicsApi(chosen);
    return chosen;
}

void logRuntimeGraphics(QQuickWindow* window) {
    if (!window) return;
    const auto api = window->rendererInterface() ? window->rendererInterface()->graphicsApi()
                                                 : QSGRendererInterface::Unknown;
    const QString backend = window->sceneGraphBackend();
    qInfo().noquote() << QStringLiteral("Qt scene graph: api=%1 backend=%2").arg(int(api)).arg(backend);
    const bool expectedVulkan = qgetenv(kBackendEnv).toLower() == "vulkan";
    if (expectedVulkan && api != QSGRendererInterface::Vulkan)
        qWarning().noquote() << QStringLiteral(
            "The UI is not rendering through Vulkan (actual=%1 backend=%2). "
            "Set UNI_AUDIO_GFX=vulkan and check the GPU driver logs for details.").arg(int(api)).arg(backend);
}

}  // namespace uni::ui
