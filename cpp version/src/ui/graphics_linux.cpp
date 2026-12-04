// Linux: primary DRM connector's PCI ids from sysfs.
#include "graphics.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <algorithm>

namespace uni::ui {

std::optional<QPair<QString, QString>> windowsPrimaryGpu() { return std::nullopt; }

static QString readAscii(const QString& path, bool* ok) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) { *ok = false; return {}; }
    *ok = true;
    return QString::fromLatin1(f.readAll()).trimmed();
}

std::optional<QPair<int, int>> linuxPrimaryGpuIds() {
    const QString drm = QStringLiteral("/sys/class/drm");
    QDir dir(drm);
    if (!dir.exists()) return std::nullopt;
    struct Item { QString entry; QString connector; };
    QList<Item> connectors;
    const QStringList names = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& name : names) {
        if (!name.startsWith(QLatin1String("card")) || !name.contains(QLatin1Char('-'))) continue;
        bool ok = false;
        const QString status = readAscii(drm + '/' + name + "/status", &ok);
        if (!ok || status != QLatin1String("connected")) continue;
        connectors.push_back({name, name.section(QLatin1Char('-'), 1)});
    }
    if (connectors.isEmpty()) return std::nullopt;
    static const char* prefixes[] = {"EDP", "LVDS", "DSI", "HDMI", "DP", "DVI", "VGA"};
    auto priority = [](const Item& it) {
        const QString c = it.connector.toUpper();
        for (int i = 0; i < 7; ++i)
            if (c.startsWith(QLatin1String(prefixes[i]))) return i;
        return 99;
    };
    std::stable_sort(connectors.begin(), connectors.end(),
                     [&](const Item& a, const Item& b) { return priority(a) < priority(b); });
    const QString card = connectors.first().entry.section(QLatin1Char('-'), 0, 0);
    const QString device = drm + '/' + card + "/device";
    bool ok1 = false, ok2 = false;
    const QString vendorText = readAscii(device + "/vendor", &ok1);
    const QString deviceText = readAscii(device + "/device", &ok2);
    if (!ok1 || !ok2) {
        qDebug() << "Could not determine primary DRM GPU";
        return std::nullopt;
    }
    bool a = false, b = false;
    const int vendor = vendorText.toInt(&a, 16);
    const int devId = deviceText.toInt(&b, 16);
    if (!a || !b) return std::nullopt;
    return QPair<int, int>(vendor, devId);
}

}  // namespace uni::ui
