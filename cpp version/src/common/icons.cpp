#include "common/icons.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QPainter>
#include <QPainterPath>
#include <QSaveFile>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "common/constants.h"
#include "common/paths.h"

namespace uni::icons {

namespace {
constexpr double kTile = 30.0;
constexpr int kBars[] = {10, 17, 13, 19, 8};
constexpr double kBarW = 2.0;
constexpr double kBarGap = 2.0;
const QColor kTileFill(20, 28, 41, 255);   // #141C29
const QColor kTileEdge(255, 255, 255, 43); // #2BFFFFFF
const QColor kAccent(255, 180, 94, 255);   // #FFB45E
const QString kIconName = QStringLiteral("uni_audio_icon_v2");
QMutex g_mutex;
}  // namespace

QImage renderIcon(int size) {
    const int ss = 4;  // supersample for smooth edges
    const int px = size * ss;
    const double unit = px / kTile;
    QImage image(px, px, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    {
        QPainter p(&image);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        // PIL replaces pixels (no blending): emulate with CompositionMode_Source.
        p.setCompositionMode(QPainter::CompositionMode_Source);
        const double pad = unit * 0.5;
        const QRectF outer(pad, pad, px - 2 * pad, px - 2 * pad);
        const double radius = unit * 9;
        const double w = std::max(1, static_cast<int>(unit));
        QPainterPath outerPath;
        outerPath.addRoundedRect(outer, radius, radius);
        p.fillPath(outerPath, kTileFill);
        const QRectF inner = outer.adjusted(w, w, -w, -w);
        QPainterPath ring = outerPath;
        QPainterPath innerPath;
        innerPath.addRoundedRect(inner, std::max(0.0, radius - w), std::max(0.0, radius - w));
        ring = ring.subtracted(innerPath);
        p.fillPath(ring, kTileEdge);

        const int n = static_cast<int>(sizeof(kBars) / sizeof(kBars[0]));
        const double total = n * kBarW + (n - 1) * kBarGap;
        double x = (kTile - total) / 2;
        for (int height : kBars) {
            const double top = (kTile - height) / 2;
            QPainterPath bar;
            bar.addRoundedRect(QRectF(x * unit, top * unit, kBarW * unit, height * unit), unit, unit);
            p.fillPath(bar, kAccent);
            x += kBarW + kBarGap;
        }
    }
    return image.scaled(size, size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation).convertToFormat(QImage::Format_ARGB32);
}

QString appIconPath() {
    QMutexLocker lock(&g_mutex);
    const QString path = paths::cacheDir() + QLatin1Char('/') + kIconName + QStringLiteral(".png");
    QFileInfo fi(path);
    if (fi.exists() && fi.size() > 0) return path;
    QDir().mkpath(fi.absolutePath());
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        renderIcon(256).save(&f, "PNG");
        if (!f.commit()) qWarning("Could not generate application icon");
    } else {
        qWarning("Could not generate application icon");
    }
    return path;
}

QString appIconIcoPath() {
    QMutexLocker lock(&g_mutex);
    const QString path = paths::cacheDir() + QLatin1Char('/') + kIconName + QStringLiteral(".ico");
    QFileInfo fi(path);
    if (fi.exists() && fi.size() > 0) return path;
    QDir().mkpath(fi.absolutePath());

    const QImage base = renderIcon(256);
    const int sizes[] = {16, 24, 32, 48, 64, 128, 256};
    std::vector<QByteArray> pngs;
    for (int s : sizes) {
        const QImage img = s == 256 ? base : base.scaled(s, s, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        QByteArray bytes;
        QBuffer buf(&bytes);
        buf.open(QIODevice::WriteOnly);
        img.save(&buf, "PNG");
        pngs.push_back(bytes);
    }
    QByteArray ico;
    auto u16 = [&](uint16_t v) { ico.append(char(v & 0xff)).append(char(v >> 8)); };
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) ico.append(char((v >> (8 * i)) & 0xff)); };
    const int count = static_cast<int>(pngs.size());
    u16(0); u16(1); u16(static_cast<uint16_t>(count));
    uint32_t offset = 6 + 16 * count;
    for (int i = 0; i < count; ++i) {
        const int s = sizes[i];
        ico.append(char(s >= 256 ? 0 : s)).append(char(s >= 256 ? 0 : s));
        ico.append(char(0)).append(char(0));
        u16(1); u16(32);
        u32(static_cast<uint32_t>(pngs[i].size()));
        u32(offset);
        offset += static_cast<uint32_t>(pngs[i].size());
    }
    for (const auto& b : pngs) ico.append(b);
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(ico);
        if (!f.commit()) qWarning("Could not generate .ico icon");
    } else {
        qWarning("Could not generate .ico icon");
    }
    return path;
}

}  // namespace uni::icons

namespace uni::textures {

QString grainPath() {
    const QString path = paths::cacheDir() + QStringLiteral("/aerogel_grain_v1.png");
    QFileInfo fi(path);
    if (fi.exists() && fi.size() > 0) return path;

    constexpr int n = 256;
    // Deterministic noise: splitmix64 + Box-Muller (independent of std::distribution implementations).
    uint64_t state = 20240607ULL;
    auto next = [&state]() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    };
    auto uniform = [&]() { return ((next() >> 11) + 0.5) / 9007199254740992.0; };  // (0,1)
    std::vector<float> noise(n * n);
    for (int i = 0; i < n * n; i += 2) {
        const double r = std::sqrt(-2.0 * std::log(uniform()));
        const double t = 6.283185307179586 * uniform();
        noise[i] = static_cast<float>(r * std::cos(t));
        noise[i + 1] = static_cast<float>(r * std::sin(t));
    }
    // circular 3x3 blur
    std::vector<float> blurred(n * n);
    double sum = 0, sum2 = 0;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float acc = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) acc += noise[((y + dy + n) % n) * n + ((x + dx + n) % n)];
            acc /= 9.0f;
            blurred[y * n + x] = acc;
            sum += acc;
            sum2 += double(acc) * acc;
        }
    const double mean = sum / (n * n);
    const double sd = std::sqrt(std::max(0.0, sum2 / (n * n) - mean * mean));
    const double inv = 1.0 / std::max(1e-6, sd);
    QImage img(n, n, QImage::Format_RGBA8888);
    for (int y = 0; y < n; ++y) {
        uchar* line = img.scanLine(y);
        for (int x = 0; x < n; ++x) {
            const double b = blurred[y * n + x] * inv;
            const uchar v = b > 0 ? 255 : 0;
            const uchar a = static_cast<uchar>(std::clamp(std::fabs(b) * 46.0, 0.0, 255.0));
            line[x * 4 + 0] = v;
            line[x * 4 + 1] = v;
            line[x * 4 + 2] = v;
            line[x * 4 + 3] = a;
        }
    }
    QDir().mkpath(fi.absolutePath());
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        img.save(&f, "PNG");
        if (!f.commit()) qWarning("Could not generate grain texture");
    } else {
        qWarning("Could not generate grain texture");
    }
    return path;
}

}  // namespace uni::textures

namespace uni::about {

const QString kAuthor = QStringLiteral("Uni Vale");
const QString kTelegramUrl = QStringLiteral("https://t.me/UniVale");
const QString kGithubUrl = QStringLiteral("https://github.com/Uni-Vale/Uni_Player");
const QString kEmail = QStringLiteral("univaleoff@gmail.com");

QJsonObject aboutInfo(const QString& iconUrl) {
    return {{"name", kAppName}, {"version", kAppVersion}, {"author", kAuthor}, {"telegram", kTelegramUrl},
            {"github", kGithubUrl}, {"email", kEmail}, {"icon", iconUrl}};
}

QSet<QString> allowedLinks() {
    QSet<QString> s;
    for (const QString& u : {kTelegramUrl, kGithubUrl})
        if (u.startsWith(QStringLiteral("https://"))) s.insert(u);
    return s;
}

}  // namespace uni::about
