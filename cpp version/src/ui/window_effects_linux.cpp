// Linux: KWin X11 blur through _KDE_NET_WM_BLUR_BEHIND_REGION (xcb loaded dynamically; no headers/link needed).
#include "window_effects.h"

#include <QDebug>
#include <QGuiApplication>
#include <QtGui/qguiapplication_platform.h>
#include <QtQuick/QQuickWindow>
#include <cstdint>
#include <cstdlib>
#include <dlfcn.h>
#include <vector>

namespace uni::ui {
namespace detail {

namespace {
struct Cookie { unsigned int sequence; };
struct InternReply { uint8_t response_type; uint8_t pad0; uint16_t sequence; uint32_t length; uint32_t atom; };

struct Xcb {
    void* lib = nullptr;
    Cookie (*internAtom)(void*, uint8_t, uint16_t, const char*) = nullptr;
    InternReply* (*internAtomReply)(void*, Cookie, void**) = nullptr;
    Cookie (*changeProperty)(void*, uint8_t, uint32_t, uint32_t, uint32_t, uint8_t, uint32_t, const void*) = nullptr;
    int (*flush)(void*) = nullptr;
    bool load() {
        lib = dlopen("libxcb.so.1", RTLD_LAZY);
        if (!lib) return false;
        internAtom = reinterpret_cast<decltype(internAtom)>(dlsym(lib, "xcb_intern_atom"));
        internAtomReply = reinterpret_cast<decltype(internAtomReply)>(dlsym(lib, "xcb_intern_atom_reply"));
        changeProperty = reinterpret_cast<decltype(changeProperty)>(dlsym(lib, "xcb_change_property"));
        flush = reinterpret_cast<decltype(flush)>(dlsym(lib, "xcb_flush"));
        return internAtom && internAtomReply && changeProperty && flush;
    }
    uint32_t atom(void* c, const char* name) {
        InternReply* r = internAtomReply(c, internAtom(c, 0, uint16_t(std::char_traits<char>::length(name)), name), nullptr);
        if (!r) return 0;
        const uint32_t a = r->atom;
        std::free(r);
        return a;
    }
};

BlurResult inApp(const QString& msg) { return {false, QStringLiteral("in-app"), msg}; }

BlurResult applyKwinX11Blur(QQuickWindow* window) {
    auto* x11 = qGuiApp ? qGuiApp->nativeInterface<QNativeInterface::QX11Application>() : nullptr;
    void* conn = x11 ? x11->connection() : nullptr;
    if (!conn) return inApp(QStringLiteral("X11 display недоступен; внутренний blur."));
    Xcb xcb;
    if (!xcb.load()) {
        qInfo() << "libxcb is not available for the KWin blur request";
        return inApp(QStringLiteral("Не удалось запросить blur у KWin; используется внутренний blur."));
    }
    const uint32_t atom = xcb.atom(conn, "_KDE_NET_WM_BLUR_BEHIND_REGION");
    const uint32_t card = xcb.atom(conn, "CARDINAL");
    if (!atom || !card) return inApp(QStringLiteral("Не удалось запросить blur у KWin; используется внутренний blur."));
    const int width = std::max(1, window->width());
    const int height = std::max(1, window->height());
    // Rounded region (array of x/y/w/h CARDINAL quadruples) so blur does not leak into the corners.
    const QRegion region = roundedRegion(width, height);
    std::vector<uint32_t> values;
    for (const QRect& r : region) {
        values.push_back(uint32_t(std::max(0, r.x())));
        values.push_back(uint32_t(std::max(0, r.y())));
        values.push_back(uint32_t(std::max(1, r.width())));
        values.push_back(uint32_t(std::max(1, r.height())));
    }
    xcb.changeProperty(conn, 0 /*REPLACE*/, uint32_t(window->winId()), atom, card, 32,
                       uint32_t(values.size()), values.data());
    xcb.flush(conn);
    qInfo().noquote() << QStringLiteral("Requested KWin blur region via _KDE_NET_WM_BLUR_BEHIND_REGION (%1 rects)")
                             .arg(values.size() / 4);
    return {true, QStringLiteral("kwin-x11"), QStringLiteral("KWin blur запрошен для X11-окна.")};
}
}  // namespace

BlurResult applyPlatformBlur(QQuickWindow* window) {
    const QString session = QString::fromLocal8Bit(qgetenv("XDG_SESSION_TYPE")).toLower();
    const QString desktop = QString::fromLocal8Bit(qgetenv("XDG_CURRENT_DESKTOP")).toLower();
    if (session == "wayland" || !qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")) {
        qInfo().noquote() << QStringLiteral("Wayland session: client-side blur request is not standardized; "
                                            "using in-app blur (compositor=%1)")
                                 .arg(desktop.isEmpty() ? QStringLiteral("unknown") : desktop);
        return inApp(QStringLiteral("Wayland не предоставляет стандартного запроса blur; используется GPU-blur внутри окна."));
    }
    if (!desktop.contains("kde") && !desktop.contains("plasma")) {
        qInfo().noquote() << QStringLiteral("Compositor '%1' does not expose a supported blur property")
                                 .arg(desktop.isEmpty() ? QStringLiteral("unknown") : desktop);
        return inApp(QStringLiteral("Композитор не поддерживает запрос blur; используется внутренний blur."));
    }
    if (!window || QGuiApplication::platformName() != QLatin1String("xcb"))
        return inApp(QStringLiteral("Не удалось запросить blur у KWin; используется внутренний blur."));
    return applyKwinX11Blur(window);
}

void logPlatformDiagnostics(QQuickWindow*) {}
bool enableFrameAnimations(QQuickWindow*, QObject*) { return false; }

}  // namespace detail
}  // namespace uni::ui
