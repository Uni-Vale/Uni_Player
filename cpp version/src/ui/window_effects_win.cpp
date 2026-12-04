// Windows: DWM attributes (no backdrop), native minimize/restore animation for the frameless window.
#include "window_effects.h"

#include <QAbstractNativeEventFilter>
#include <QByteArray>
#include <QCoreApplication>
#include <QDebug>
#include <QVariant>
#include <QMargins>
#include <QtQuick/QQuickWindow>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace uni::ui {
namespace detail {

namespace {
constexpr int kGwlStyle = -16;
constexpr int kGwlExStyle = -20;
constexpr LONG_PTR kWsCaption = 0x00C00000;
constexpr LONG_PTR kWsSysmenu = 0x00080000;
constexpr LONG_PTR kWsMinimizebox = 0x00020000;
constexpr UINT kSwpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED;

using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
using DwmIsCompositionEnabledFn = HRESULT(WINAPI*)(BOOL*);

BlurResult inApp(const QString& msg) { return {false, QStringLiteral("in-app"), msg}; }

LONG_PTR getLong(HWND h, int idx) {
#ifdef _WIN64
    return GetWindowLongPtrW(h, idx);
#else
    return GetWindowLongW(h, idx);
#endif
}
LONG_PTR setLong(HWND h, int idx, LONG_PTR v) {
#ifdef _WIN64
    return SetWindowLongPtrW(h, idx, v);
#else
    return SetWindowLongW(h, idx, LONG(v));
#endif
}

bool applyNativeFrameStyle(HWND hwnd) {
    const LONG_PTR style = getLong(hwnd, kGwlStyle);
    const LONG_PTR wanted = style | kWsCaption | kWsSysmenu | kWsMinimizebox;
    if (wanted == style) return false;
    setLong(hwnd, kGwlStyle, wanted);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, kSwpFlags);
    return true;
}

// Client area == whole window: the caption added for DWM's sake is never visible.
class NcCalcSizeFilter : public QAbstractNativeEventFilter {
public:
    explicit NcCalcSizeFilter(HWND target) : target_(target) {}
    bool nativeEventFilter(const QByteArray& eventType, void* message, qintptr* result) override {
        if (eventType != "windows_generic_MSG" || !message) return false;
        const MSG* msg = static_cast<const MSG*>(message);
        if (msg->message == WM_NCCALCSIZE && msg->wParam && msg->hwnd == target_) {
            *result = 0;
            return true;
        }
        return false;
    }
private:
    HWND target_;
};
NcCalcSizeFilter* g_filter = nullptr;  // keeps the filter alive
}  // namespace

BlurResult applyPlatformBlur(QQuickWindow* window) {
    if (!window) return inApp(QStringLiteral("Не удалось получить HWND окна; используется внутренний blur."));
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (!hwnd) return inApp(QStringLiteral("HWND окна недоступен; используется внутренний blur."));
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    auto setAttr = dwm ? reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwm, "DwmSetWindowAttribute")) : nullptr;
    if (!setAttr) return inApp(QStringLiteral("Внутренний blur (системный не используется)."));
    auto set = [&](DWORD attr, unsigned value) { setAttr(hwnd, attr, &value, sizeof(value)); };  // optional; errors ignored
    set(20, 1);           // DWMWA_USE_IMMERSIVE_DARK_MODE
    set(33, 1);           // DWMWA_WINDOW_CORNER_PREFERENCE = DWMWCP_DONOTROUND (rounding comes from QML alpha)
    set(34, 0xFFFFFFFEu); // DWMWA_BORDER_COLOR = DWMWA_COLOR_NONE
    return inApp(QStringLiteral("Внутренний blur (системный не используется)."));
}

void logPlatformDiagnostics(QQuickWindow* window) {
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    const quint32 style = quint32(getLong(hwnd, kGwlStyle));
    const quint32 exstyle = quint32(getLong(hwnd, kGwlExStyle));
    BOOL enabled = FALSE;
    if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
        if (auto fn = reinterpret_cast<DwmIsCompositionEnabledFn>(GetProcAddress(dwm, "DwmIsCompositionEnabled"))) fn(&enabled);
    }
    QString build = QStringLiteral("?");
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(nt, "RtlGetVersion"))) {
            OSVERSIONINFOW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (fn(&vi) == 0) build = QString::number(vi.dwBuildNumber);
        }
    }
    const QString nativeFrame = qEnvironmentVariableIsSet("UNI_AUDIO_NATIVE_FRAME")
                                    ? QString::fromLocal8Bit(qgetenv("UNI_AUDIO_NATIVE_FRAME")) : QStringLiteral("1");
    qInfo().noquote() << QStringLiteral("Window (Windows build %1): style=0x%2 exstyle=0x%3 dwm_composition=%4 native_frame=%5")
                             .arg(build)
                             .arg(style, 8, 16, QLatin1Char('0'))
                             .arg(exstyle, 8, 16, QLatin1Char('0'))
                             .arg(QLatin1String(enabled ? "True" : "False"), nativeFrame);
}

bool enableFrameAnimations(QQuickWindow* window, QObject* app) {
    const QString flag = QString::fromLocal8Bit(qgetenv("UNI_AUDIO_NATIVE_FRAME")).trimmed().toLower();
    if (qEnvironmentVariableIsSet("UNI_AUDIO_NATIVE_FRAME") && (flag == "0" || flag == "false" || flag == "no")) return false;
    auto* core = qobject_cast<QCoreApplication*>(app);
    if (!window || !core) return false;
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (!hwnd) return false;

    if (g_filter) core->removeNativeEventFilter(g_filter);
    delete g_filter;
    g_filter = new NcCalcSizeFilter(hwnd);
    core->installNativeEventFilter(g_filter);
    applyNativeFrameStyle(hwnd);

    // Qt derives frame margins from the window style (now with a caption); report an empty visible frame.
    RECT rect{0, 0, 0, 0};
    const DWORD style = DWORD(getLong(hwnd, kGwlStyle));
    const DWORD exstyle = DWORD(getLong(hwnd, kGwlExStyle));
    AdjustWindowRectEx(&rect, style, FALSE, exstyle);
    window->setProperty("_q_windowsCustomMargins",
                        QVariant::fromValue(QMargins(rect.left, rect.top, -rect.right, -rect.bottom)));

    // Qt may rebuild the native window (flag changes, hide/show); keep the style bits in place.
    QObject::connect(window, &QWindow::visibleChanged, window, [window](bool) {
        if (HWND h = reinterpret_cast<HWND>(window->winId())) applyNativeFrameStyle(h);
    });
    qInfo() << "Native Windows minimize/restore animation enabled";
    return true;
}

}  // namespace detail
}  // namespace uni::ui
