#include "media/metadata.h"

#include <QBuffer>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QSet>
#include <cmath>
#include <stdexcept>

#include "common/i18n.h"
#include "common/json_util.h"
#include "media/covers.h"
#include "media/media_util.h"

namespace uni {

namespace {

const QSet<QString>& junkTitles() {
    static const QSet<QString> s = {
        "opus", "vorbis", "aac", "mp3", "flac", "ac3", "eac3", "dts", "pcm", "audio", "video",
        "soundhandler", "sound handler", "videohandler", "video handler", "audiohandler",
        "isom", "mp42", "matroska", "webm", "stereo", "unknown", "untitled", "title"};
    return s;
}

bool isJunkTitle(const QString& value) {
    const QString low = value.trimmed().toLower();
    if (low.isEmpty() || junkTitles().contains(low)) return true;
    return low.contains(u"container") || low.contains(u"handler");
}

QString clip(const QString& value, int limit) {
    const QString v = value.trimmed();
    if (json::codePointLength(v) <= limit) return v;
    return json::truncateCodePoints(v, limit - 1) + QChar(0x2026);
}

void mergeDict(QHash<QString, QString>& merged, const AVDictionary* dict) {
    if (!dict) return;
    const AVDictionaryEntry* e = nullptr;
    while ((e = av_dict_iterate(dict, e))) {
        if (!e->key || !e->value) continue;
        const QString key = QString::fromUtf8(e->key).toLower();
        const QString value = QString::fromUtf8(e->value).trimmed();
        if (!value.isEmpty() && !merged.contains(key)) merged.insert(key, value);
    }
}

QString pickTag(const QHash<QString, QString>& tags, std::initializer_list<const char*> names) {
    for (const char* n : names) {
        const QString v = tags.value(QString::fromLatin1(n));
        if (!v.isEmpty()) return v;
    }
    return {};
}

QString folderCover(const QString& path) {
    const QDir folder = QFileInfo(path).absoluteDir();
    for (const QString& name : media::folderCoverNames()) {
        const QString candidate = folder.filePath(name);
        if (!QFileInfo(candidate).isFile()) continue;
        QImage img = media::loadImageFile(candidate, true);
        if (img.isNull()) continue;
        const QString url = imageToDataUrl(img);
        if (!url.isEmpty()) return url;
    }
    return {};
}

}  // namespace

QJsonObject TrackInfo::toJson() const {
    QJsonObject o;
    o["path"] = path;
    o["title"] = title;
    o["artist"] = artist;
    o["album"] = album;
    o["duration"] = duration != 0.0 ? std::round(duration * 1000.0) / 1000.0 : 0.0;
    o["sample_rate"] = sampleRate;
    o["channels"] = channels;
    o["codec"] = codec;
    o["container"] = container;
    o["bit_rate"] = bitRate;
    o["cover"] = coverDataUrl.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(coverDataUrl);
    o["cover_origin"] = coverOrigin;
    o["cover_restorable"] = coverRestorable;
    return o;
}

QImage roundCover(const QImage& image) {
    QImage src = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const int w = src.width(), h = src.height();
    if (w <= 0 || h <= 0) return src.convertToFormat(QImage::Format_ARGB32);
    int radius = std::max(6, static_cast<int>(std::nearbyint(std::min(w, h) * kCoverRadiusRatio)));
    radius = std::min(radius, std::min(w, h) / 2);
    QPainter p(&src);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setCompositionMode(QPainter::CompositionMode_DestinationIn);
    p.setPen(Qt::NoPen);
    p.setBrush(Qt::white);
    p.drawRoundedRect(QRectF(0, 0, w, h), radius, radius);
    p.end();
    return src.convertToFormat(QImage::Format_ARGB32);
}

QString imageToDataUrl(const QImage& imageIn) {
    if (imageIn.isNull()) return {};
    QImage image = imageIn;
    if (image.width() > kCoverSize || image.height() > kCoverSize)
        image = image.scaled(kCoverSize, kCoverSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    image = roundCover(image);
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    if (!image.save(&buf, "PNG")) {
        qDebug() << "Cover encoding failed";
        return {};
    }
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}

QString placeholderCoverDataUrl() {
    QImage img(32, 32, QImage::Format_RGB32);
    img.fill(QColor(30, 33, 43));
    QImage r = roundCover(img);
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    r.save(&buf, "PNG");
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}

TrackInfo readTrackInfo(const QString& path, bool wantCover) {
    using uni::i18n::tr;
    media::FormatCtx fc;
    int err = fc.open(path);
    if (err < 0) throw std::runtime_error(media::friendlyOpenError(err, path).toStdString());
    avformat_find_stream_info(fc.ctx, nullptr);

    AVStream* audio = nullptr;
    bool isVideoFile = false;
    for (unsigned i = 0; i < fc.ctx->nb_streams; ++i) {
        AVStream* st = fc.ctx->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && !audio) audio = st;
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !media::isAttachedPic(st)) isVideoFile = true;
    }
    if (!audio) throw std::runtime_error(tr("В файле нет аудиодорожки").toStdString());

    QHash<QString, QString> tags;
    mergeDict(tags, fc.ctx->metadata);
    mergeDict(tags, audio->metadata);

    double duration = 0.0;
    if (audio->duration != AV_NOPTS_VALUE && audio->time_base.den != 0)
        duration = static_cast<double>(audio->duration) * av_q2d(audio->time_base);
    if (duration <= 0 && fc.ctx->duration > 0 && fc.ctx->duration != AV_NOPTS_VALUE)
        duration = static_cast<double>(fc.ctx->duration) / AV_TIME_BASE;
    duration = std::max(0.0, duration);

    const QFileInfo fi(path);
    QString tagTitle = pickTag(tags, {"title", "tracktitle", "name"});
    if (isVideoFile || isJunkTitle(tagTitle)) tagTitle.clear();

    TrackInfo info;
    info.path = path;
    info.title = clip(tagTitle.isEmpty() ? fi.completeBaseName() : tagTitle, 300);
    // Path.stem: everything before the LAST dot
    if (tagTitle.isEmpty()) info.title = clip(fi.completeBaseName(), 300);
    info.artist = clip(pickTag(tags, {"artist", "album_artist", "performer", "author"}), 160);
    info.album = clip(pickTag(tags, {"album", "recordtitle"}), 160);
    info.duration = duration;
    const char* cn = avcodec_get_name(audio->codecpar->codec_id);
    info.codec = cn ? QString::fromLatin1(cn) : QString();
    info.sampleRate = audio->codecpar->sample_rate;
    info.channels = audio->codecpar->ch_layout.nb_channels;
    int64_t br = audio->codecpar->bit_rate;
    if (!br && fc.ctx->bit_rate) br = fc.ctx->bit_rate;
    info.bitRate = static_cast<int>(br);
    QString cont = fc.ctx->iformat ? QString::fromLatin1(fc.ctx->iformat->name) : QString();
    if (cont.isEmpty()) cont = fi.suffix();
    info.container = cont;

    if (wantCover) {
        QString url, origin;
        const auto ov = covers::getOverride(path);
        if (ov && ov->origin == u"removed") {
            origin = QStringLiteral("removed");
        } else if (ov && !ov->file.isEmpty()) {
            QImage img = media::loadImageFile(ov->file, true);
            if (!img.isNull()) url = imageToDataUrl(img);
            origin = url.isEmpty() ? QString() : QStringLiteral("custom");
        }
        if (url.isEmpty() && origin != u"removed") {
            for (unsigned i = 0; i < fc.ctx->nb_streams && url.isEmpty(); ++i) {
                const AVStream* st = fc.ctx->streams[i];
                if (!media::isAttachedPic(st) || st->attached_pic.size <= 0) continue;
                QImage img = media::loadImage(
                    QByteArray(reinterpret_cast<const char*>(st->attached_pic.data), st->attached_pic.size), true);
                if (!img.isNull()) url = imageToDataUrl(img);
            }
            origin = url.isEmpty() ? QString() : QStringLiteral("embedded");
            if (url.isEmpty()) {
                url = folderCover(path);
                origin = url.isEmpty() ? QString() : QStringLiteral("folder");
            }
        }
        info.coverDataUrl = url;
        info.coverOrigin = origin;
        info.coverRestorable = covers::hasBackup(path);
    }
    return info;
}

}  // namespace uni
