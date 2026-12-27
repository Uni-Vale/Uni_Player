#include "media/media_util.h"

#include <QBuffer>
#include <QFile>
#include <QImageReader>
#include <QStringList>
#include <cerrno>

#include "common/i18n.h"

namespace uni::media {

std::string ffPath(const QString& path) {
#ifdef _WIN32
    const QByteArray u = path.toUtf8();
    return std::string(u.constData(), static_cast<size_t>(u.size()));
#else
    const QByteArray u = QFile::encodeName(path);
    return std::string(u.constData(), static_cast<size_t>(u.size()));
#endif
}

std::filesystem::path fsPath(const QString& path) {
#ifdef _WIN32
    return std::filesystem::path(reinterpret_cast<const wchar_t*>(path.utf16()));
#else
    return std::filesystem::path(ffPath(path));
#endif
}

QString fromFs(const std::filesystem::path& p) {
#ifdef _WIN32
    return QString::fromStdWString(p.wstring());
#else
    return QFile::decodeName(QByteArray(p.native().c_str()));
#endif
}

QString avErrorText(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof buf);
    return QString::fromUtf8(buf);
}

QString baseName(const QString& path) {
    const qsizetype i = qMax(path.lastIndexOf(u'/'), path.lastIndexOf(u'\\'));
    return i < 0 ? path : path.mid(i + 1);
}

QString friendlyOpenError(int averr, const QString& path) {
    using uni::i18n::tr;
    const QString name = baseName(path);
    if (averr == AVERROR(ENOENT))
        return name.isEmpty() ? tr("Файл не найден") : tr("Файл не найден: {name}", {{"name", name}});
    if (averr == AVERROR(EACCES) || averr == AVERROR(EPERM))
        return name.isEmpty() ? tr("Нет доступа к файлу") : tr("Нет доступа к файлу: {name}", {{"name", name}});
    const QString text = avErrorText(averr);
    const QString lower = text.toLower();
    if (lower.contains(u"invalid") || lower.contains(u"decoder"))
        return tr("Файл повреждён или формат не поддерживается");
    return tr("Не удалось открыть файл: {error}", {{"error", text}});
}

int FormatCtx::open(const QString& path) {
    return avformat_open_input(&ctx, ffPath(path).c_str(), nullptr, nullptr);
}

bool isAttachedPic(const AVStream* st) {
    return st && st->codecpar && st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
           (st->disposition & AV_DISPOSITION_ATTACHED_PIC);
}

std::optional<QByteArray> readAttachedPicture(const QString& path) {
    FormatCtx fc;
    if (fc.open(path) < 0) return std::nullopt;
    for (unsigned i = 0; i < fc.ctx->nb_streams; ++i) {
        const AVStream* st = fc.ctx->streams[i];
        if (!isAttachedPic(st)) continue;
        if (st->attached_pic.size > 0 && st->attached_pic.data)
            return QByteArray(reinterpret_cast<const char*>(st->attached_pic.data), st->attached_pic.size);
    }
    return std::nullopt;
}

QImage loadImage(const QByteArray& data, bool autoTransform, QString* format) {
    QBuffer buf;
    buf.setData(data);
    buf.open(QIODevice::ReadOnly);
    QImageReader r(&buf);
    r.setAutoTransform(autoTransform);
    if (format) *format = QString::fromLatin1(r.format()).toLower();
    QImage img = r.read();
    return img;
}

QImage loadImageFile(const QString& path, bool autoTransform) {
    QImageReader r(path);
    r.setAutoTransform(autoTransform);
    return r.read();
}

QString extForFormat(const QString& fmt) {
    const QString f = fmt.toLower();
    if (f == u"jpeg" || f == u"jpg") return QStringLiteral(".jpg");
    if (f == u"png") return QStringLiteral(".png");
    if (f == u"webp") return QStringLiteral(".webp");
    if (f == u"bmp") return QStringLiteral(".bmp");
    if (f == u"gif") return QStringLiteral(".gif");
    return {};
}

QString guessExt(const QByteArray& data) {
    QBuffer buf;
    buf.setData(data);
    buf.open(QIODevice::ReadOnly);
    QImageReader r(&buf);
    const QString e = extForFormat(QString::fromLatin1(r.format()));
    return e.isEmpty() ? QStringLiteral(".jpg") : e;
}

const QStringList& folderCoverNames() {
    static const QStringList n = {"cover.jpg", "cover.jpeg", "cover.png", "folder.jpg", "folder.png", "front.jpg"};
    return n;
}

}  // namespace uni::media
