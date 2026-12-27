// App icon rendering (port of icons.py + textures.py + about.py).  QImage/QPainter based,
// requires only QtGui (no QGuiApplication needed for QImage/QPainter on QImage).
#pragma once
#include <QImage>
#include <QJsonObject>
#include <QSet>
#include <QString>

namespace uni::icons {
QImage renderIcon(int size);            // tile + 5 amber bars, same geometry as icons.py
QString appIconPath();                  // PNG in cacheDir (created on demand)
QString appIconIcoPath();               // multi-size .ico in cacheDir (Windows shortcut / SMTC)
}
namespace uni::textures {
QString grainPath();                    // 256x256 tileable grain PNG in cacheDir (file:// usable by QML)
}
namespace uni::about {
extern const QString kAuthor, kTelegramUrl, kGithubUrl, kEmail;
QJsonObject aboutInfo(const QString& iconUrl = {});
QSet<QString> allowedLinks();
}
