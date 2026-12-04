#pragma once
// Native window effects: transparency and compositor blur (port of ui/window_effects.py).
#include <QRegion>
#include <QString>

class QQuickWindow;
class QObject;

namespace uni::ui {

// Keep in sync with Theme.radiusLarge in QML.
inline constexpr double kWindowCornerRadius = 24.0;

struct BlurResult {
    bool native = false;   // Python: native
    QString mode;          // "in-app" | "kwin-x11"
    QString message;
};

QRegion roundedRegion(double width, double height, double radius = kWindowCornerRadius);
bool applyWindowRounding(QQuickWindow* window, double radius = kWindowCornerRadius);
void prepareWindow(QQuickWindow* window);       // frameless + alpha, before show()
BlurResult applyNativeBlur(QQuickWindow* window);
void logWindowDiagnostics(QQuickWindow* window);
void setWindowOpacity(QQuickWindow* window, double opacity);
// Windows: restores DWM minimize/restore animation; false elsewhere. `app` = QCoreApplication.
bool enableNativeFrameAnimations(QQuickWindow* window, QObject* app);

}  // namespace uni::ui
