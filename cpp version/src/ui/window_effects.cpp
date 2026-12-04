#include "window_effects.h"

#include <QColor>
#include <QDebug>
#include <QPainterPath>
#include <QPolygon>
#include <QRectF>
#include <QtQuick/QQuickWindow>
#include <algorithm>

namespace uni::ui {

namespace detail {
// Implemented in window_effects_win.cpp / window_effects_linux.cpp.
BlurResult applyPlatformBlur(QQuickWindow* window);
void logPlatformDiagnostics(QQuickWindow* window);
bool enableFrameAnimations(QQuickWindow* window, QObject* app);
}  // namespace detail

namespace {
[[maybe_unused]] bool envFlag(const char* name) {
    const QString v = QString::fromLocal8Bit(qgetenv(name)).trimmed().toLower();
    return v == "1" || v == "true" || v == "yes" || v == "on";
}
bool envIn(const char* name, std::initializer_list<const char*> vals) {
    const QString v = QString::fromLocal8Bit(qgetenv(name)).trimmed();
    for (const char* x : vals) if (v == QLatin1String(x)) return true;
    return false;
}
}  // namespace

QRegion roundedRegion(double width, double height, double radius) {
    width = std::max(1.0, width);
    height = std::max(1.0, height);
    const double effective = std::max(0.0, std::min(radius, std::min(width, height) / 2.0));
    QPainterPath path;
    path.addRoundedRect(QRectF(0.0, 0.0, width, height), effective, effective);
    return QRegion(path.toFillPolygon().toPolygon());
}

bool applyWindowRounding(QQuickWindow* window, double radius) {
    if (!window) return false;
    if (envIn("UNI_AUDIO_NO_WINDOW_MASK", {"1", "true", "yes"})) return false;
#ifdef Q_OS_WIN
    if (!envFlag("UNI_AUDIO_WINDOW_MASK")) {
        // The QML glass is already rounded and anti-aliased; a SetWindowRgn mask only adds
        // aliased edges, so make sure no stale region is left on the window.
        window->setMask(QRegion());
        return false;
    }
#endif
    const int w = window->width(), h = window->height();
    if (w <= 0 || h <= 0) return false;
    window->setMask(roundedRegion(w, h, radius));
    qDebug().noquote() << QStringLiteral("Native window mask set to %1x%2 radius %3").arg(w).arg(h).arg(radius, 0, 'f', 1);
    return true;
}

void prepareWindow(QQuickWindow* window) {
    if (!window) return;
    window->setFlags(Qt::Window | Qt::FramelessWindowHint);
    window->setColor(QColor(0, 0, 0, 0));
    QSurfaceFormat fmt = window->format();
    fmt.setAlphaBufferSize(8);
    window->setFormat(fmt);
    window->setTitle(QStringLiteral("UNI Audio"));
}

BlurResult applyNativeBlur(QQuickWindow* window) {
    if (envIn("UNI_AUDIO_NO_NATIVE_BLUR", {"1", "true", "yes"}))
        return {false, QStringLiteral("in-app"),
                QStringLiteral("Нативный blur отключён диагностической переменной.")};
    return detail::applyPlatformBlur(window);
}

void logWindowDiagnostics(QQuickWindow* window) {
    if (!window) return;
    const QSurfaceFormat fmt = window->format();
    qInfo().noquote() << QStringLiteral("Window: alphaBuffer=%1 hasAlpha=%2 color=%3 flags=%4")
                             .arg(fmt.alphaBufferSize())
                             .arg(fmt.hasAlpha() ? "True" : "False")
                             .arg(window->color().name(QColor::HexArgb))
                             .arg(int(window->flags()));
    detail::logPlatformDiagnostics(window);
}

void setWindowOpacity(QQuickWindow* window, double opacity) {
    if (!window) return;
    window->setOpacity(std::max(0.2, std::min(1.0, opacity)));
}

bool enableNativeFrameAnimations(QQuickWindow* window, QObject* app) {
    return detail::enableFrameAnimations(window, app);
}

}  // namespace uni::ui
