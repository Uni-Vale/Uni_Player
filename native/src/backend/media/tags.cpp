#include "media/tags.h"

#include <QDebug>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <filesystem>
#include <system_error>
#include <taglib/asffile.h>
#include <taglib/mpegfile.h>
#include <taglib/tag.h>

#include "common/i18n.h"
#include "common/json_util.h"
#include "media/library.h"
#include "media/media_util.h"
#include "media/taglib_util.h"

namespace uni::tags {

using uni::i18n::tr;

namespace {

bool isReserved(const QString& low) {
    static const QSet<QString> r = [] {
        QSet<QString> s = {"con", "prn", "aux", "nul"};
        for (int i = 1; i <= 9; ++i) { s.insert(QStringLiteral("com%1").arg(i)); s.insert(QStringLiteral("lpt%1").arg(i)); }
        return s;
    }();
    return r.contains(low);
}

// mutagen: raw ADTS/AC3/video containers and ASF are "unsupported"; unknown files give None.
bool supportsTags(const QString& path, TagLib::File* file) {
    if (dynamic_cast<TagLib::ASF::File*>(file)) return false;
    static const QSet<QString> raw = {"aac", "adts", "ac3", "eac3", "wma", "asf", "wmv"};
    return !raw.contains(QFileInfo(path).suffix().toLower());
}

QString stripChars(QString s, const QString& chars) {
    qsizetype b = 0, e = s.size();
    while (b < e && chars.contains(s[b])) ++b;
    while (e > b && chars.contains(s[e - 1])) --e;
    return s.mid(b, e - b);
}

}  // namespace

QString sanitizeStem(const QString& name) {
    static const QRegularExpression bad(QStringLiteral("[<>:\"/\\\\|?*\\x{0}-\\x{1f}]"));
    QString stem = QString(name).replace(bad, QStringLiteral("_")).trimmed();
    stem = stripChars(stem, QStringLiteral("."));
    if (isReserved(stem.toLower())) stem = QStringLiteral("_") + stem;
    return json::truncateCodePoints(stem, 180);
}

QJsonObject readEditable(const QString& path) {
    QJsonObject result{{"title", ""}, {"artist", ""}, {"album", ""}, {"tags_supported", false}};
    try {
        TagLib::FileRef ref = media::openRef(path);
        if (ref.isNull() || !ref.file() || !ref.file()->isValid()) return result;
        result["tags_supported"] = supportsTags(path, ref.file());
        if (TagLib::Tag* t = ref.tag()) {
            result["title"] = media::fromTl(t->title());
            result["artist"] = media::fromTl(t->artist());
            result["album"] = media::fromTl(t->album());
        }
    } catch (...) {
    }
    return result;
}

void writeTags(const QString& path, std::optional<QString> title, std::optional<QString> artist,
               std::optional<QString> album) {
    if (!title && !artist && !album) return;
    TagLib::FileRef ref;
    try {
        ref = media::openRef(path);
    } catch (...) {
        throw TagWriteError(tr("Не удалось открыть файл для записи тегов").toStdString());
    }
    if (ref.isNull() || !ref.file() || !ref.file()->isValid() || !supportsTags(path, ref.file()))
        throw TagWriteError(tr("Этот формат не поддерживает теги").toStdString());
    if (!QFileInfo(path).isWritable()) throw TagWriteError(tr("Файл защищён от записи").toStdString());
    try {
        if (auto* mpeg = dynamic_cast<TagLib::MPEG::File*>(ref.file())) mpeg->ID3v2Tag(true);
        TagLib::Tag* t = ref.tag();
        if (!t) throw TagWriteError(tr("Этот формат не поддерживает теги").toStdString());
        if (title) t->setTitle(media::toTl(*title));
        if (artist) t->setArtist(media::toTl(*artist));
        if (album) t->setAlbum(media::toTl(*album));
        if (!ref.save()) throw std::runtime_error("save failed");
    } catch (const TagWriteError&) {
        throw;
    } catch (const std::exception& e) {
        qWarning().noquote() << "Tag write failed for" << path << ":" << e.what();
        throw TagWriteError(
            tr("Не удалось записать теги: {error}", {{"error", QString::fromUtf8(e.what())}}).toStdString());
    }
}

QString renameFile(const QString& path, const QString& newStem) {
    const QString stem = sanitizeStem(newStem);
    if (stem.isEmpty()) throw std::runtime_error(tr("Имя файла не может быть пустым").toStdString());
    const qsizetype sep = qMax(path.lastIndexOf(u'/'), path.lastIndexOf(u'\\'));
    const QString dir = sep < 0 ? QString() : path.left(sep + 1);
    const QString name = sep < 0 ? path : path.mid(sep + 1);
    // Path.suffix: last dot, ignoring leading dots / trailing dot
    QString suffix;
    {
        qsizetype lead = 0;
        while (lead < name.size() && name[lead] == u'.') ++lead;
        const qsizetype dot = name.lastIndexOf(u'.');
        if (dot > lead - 1 && dot >= lead && dot != name.size() - 1 && dot > 0) suffix = name.mid(dot);
    }
    const QString target = dir + stem + suffix;
    if (target == path) return path;
    if (QFileInfo::exists(target) && pathKey(target) != pathKey(path))
        throw std::runtime_error(tr("Файл с таким именем уже существует").toStdString());
    std::error_code ec;
    std::filesystem::rename(media::fsPath(path), media::fsPath(target), ec);
    if (ec) throw std::runtime_error(QString::fromStdString(ec.message()).toStdString());
    return target;
}

}  // namespace uni::tags
