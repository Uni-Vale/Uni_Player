#include "media/covers.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cmath>
#include <taglib/apefile.h>
#include <taglib/apetag.h>
#include <taglib/asffile.h>
#include <taglib/asfpicture.h>
#include <taglib/asftag.h>
#include <taglib/aifffile.h>
#include <taglib/attachedpictureframe.h>
#include <taglib/flacfile.h>
#include <taglib/flacpicture.h>
#include <taglib/id3v2tag.h>
#include <taglib/mp4coverart.h>
#include <taglib/mp4file.h>
#include <taglib/mp4item.h>
#include <taglib/mp4tag.h>
#include <taglib/mpcfile.h>
#include <taglib/mpegfile.h>
#include <taglib/oggfile.h>
#include <taglib/trueaudiofile.h>
#include <taglib/wavfile.h>
#include <taglib/wavpackfile.h>
#include <taglib/xiphcomment.h>

#include "common/i18n.h"
#include "common/paths.h"
#include "media/library.h"
#include "media/media_util.h"
#include "media/taglib_util.h"

namespace uni::covers {

using uni::i18n::tr;

namespace {

constexpr qint64 kMaxCoverBytes = 25LL * 1024 * 1024;

[[noreturn]] void fail(const QString& msg) { throw std::runtime_error(msg.toStdString()); }

QString storeDir() {
    const QString p = QDir(paths::configDir()).filePath(QStringLiteral("covers"));
    QDir().mkpath(p);
    return p;
}

QString keyOf(const QString& trackPath) {
    // sha1(normcase(abspath)) as hex
    QString n = QDir::toNativeSeparators(QDir::cleanPath(QFileInfo(trackPath).absoluteFilePath()));
#ifdef _WIN32
    n = n.toLower();
#endif
    return QString::fromLatin1(QCryptographicHash::hash(n.toUtf8(), QCryptographicHash::Sha1).toHex());
}

QStringList globFiles(const QString& pattern) {
    QStringList out;
    const QDir d(storeDir());
    for (const QString& n : d.entryList({pattern}, QDir::Files | QDir::Hidden, QDir::Name)) out << d.filePath(n);
    out.sort();
    return out;
}

QStringList customFiles(const QString& track) { return globFiles(keyOf(track) + QStringLiteral(".*")); }
QString markerPath(const QString& track) { return QDir(storeDir()).filePath(keyOf(track) + QStringLiteral(".none")); }
QString suffixOf(const QString& file) {   // Path.suffix with dot
    const QString s = QFileInfo(file).suffix();
    return s.isEmpty() ? QString() : QStringLiteral(".") + s;
}

void clearCustom(const QString& track) {
    for (const QString& f : customFiles(track)) QFile::remove(f);
}

bool writeFile(const QString& path, const QByteArray& data) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    const bool ok = f.write(data) == data.size();
    f.close();
    return ok;
}

QByteArray readFile(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return f.readAll();
}

// ---- image helpers ------------------------------------------------------------------------------------------

struct Picture { QByteArray bytes; QString mime; int width = 0, height = 0; };

QByteArray encodePng(const QImage& img) {
    QByteArray out;
    QBuffer b(&out);
    b.open(QIODevice::WriteOnly);
    img.save(&b, "PNG");
    return out;
}

// anything but JPEG/PNG becomes PNG
Picture pictureBytes(const QByteArray& data) {
    QString fmt;
    const QImage img = media::loadImage(data, false, &fmt);
    if (img.isNull()) fail(tr("Не удалось прочитать изображение"));
    Picture p;
    p.width = img.width();
    p.height = img.height();
    if (fmt == u"jpeg" || fmt == u"jpg") {
        p.bytes = data;
        p.mime = QStringLiteral("image/jpeg");
    } else if (fmt == u"png") {
        p.bytes = data;
        p.mime = QStringLiteral("image/png");
    } else {
        p.bytes = encodePng(img);
        p.mime = QStringLiteral("image/png");
    }
    return p;
}

// ---- backup of the original embedded picture ---------------------------------------------------------------

QStringList backupFiles(const QString& track) { return globFiles(keyOf(track) + QStringLiteral("_orig.*")); }

bool makeBackup(const QString& track) {
    if (hasBackup(track)) return false;
    std::optional<QByteArray> data;
    try { data = media::readAttachedPicture(track); } catch (...) {}
    const QString base = QDir(storeDir()).filePath(keyOf(track) + QStringLiteral("_orig"));
    if (data && !data->isEmpty()) writeFile(base + media::guessExt(*data), *data);
    else writeFile(base + QStringLiteral(".none"), {});
    return true;
}

std::pair<bool, QByteArray> readBackup(const QString& track, bool* isNone) {
    const QStringList files = backupFiles(track);
    if (files.isEmpty()) return {false, {}};
    *isNone = suffixOf(files[0]) == u".none";
    return {true, *isNone ? QByteArray() : readFile(files[0])};
}

void dropBackup(const QString& track) {
    for (const QString& f : backupFiles(track)) QFile::remove(f);
}

// ---- TagLib writers ------------------------------------------------------------------------------------------

TagLib::ByteVector toBv(const QByteArray& b) { return TagLib::ByteVector(b.constData(), static_cast<unsigned int>(b.size())); }

TagLib::FLAC::Picture* makeFlacPicture(const Picture& p) {
    auto* pic = new TagLib::FLAC::Picture;
    pic->setType(TagLib::FLAC::Picture::FrontCover);
    pic->setMimeType(media::toTl(p.mime));
    pic->setDescription(TagLib::String());
    pic->setWidth(p.width);
    pic->setHeight(p.height);
    pic->setColorDepth(24);
    pic->setData(toBv(p.bytes));
    return pic;
}

QString fmtName(const QString& path) {
    const QString s = suffixOf(path);
    return s.isEmpty() ? tr("файла") : s;
}

bool setId3Cover(TagLib::ID3v2::Tag* tag, const std::optional<Picture>& pic) {
    if (!tag) return false;
    const bool had = !tag->frameList("APIC").isEmpty();
    const bool changed = had || pic.has_value();
    if (had) tag->removeFrames("APIC");
    if (pic) {
        auto* f = new TagLib::ID3v2::AttachedPictureFrame;
        f->setTextEncoding(TagLib::String::Latin1);
        f->setMimeType(media::toTl(pic->mime));
        f->setType(TagLib::ID3v2::AttachedPictureFrame::FrontCover);
        f->setDescription(TagLib::String("Cover"));
        f->setPicture(toBv(pic->bytes));
        tag->addFrame(f);
    }
    return changed;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// overrides
// ---------------------------------------------------------------------------------------------------------------

std::vector<HistoryEntry> history() {
    std::vector<HistoryEntry> out;
    const QJsonArray items = QJsonDocument::fromJson(readFile(QDir(storeDir()).filePath(QStringLiteral("history.json")))).array();
    for (const QJsonValue& v : items) {
        const QJsonObject o = v.toObject();
        HistoryEntry e{o.value("path").toString(), {}};
        for (const QJsonValue& c : o.value("crop").toArray()) e.crop.push_back(c.toDouble());
        if (!e.path.isEmpty()) out.push_back(std::move(e));
    }
    return out;
}

void remember(const QString& imagePath, const std::vector<double>& crop) {
    const QString path = QDir::toNativeSeparators(QFileInfo(imagePath).absoluteFilePath());
    std::vector<HistoryEntry> items{{path, crop}};
    for (HistoryEntry& e : history())
        if (!(e.path == path && e.crop == crop) && items.size() < 60) items.push_back(std::move(e));
    QJsonArray arr;
    for (const HistoryEntry& e : items) {
        QJsonArray c;
        for (double v : e.crop) c.append(v);
        arr.append(QJsonObject{{"path", e.path}, {"crop", e.crop.empty() ? QJsonValue() : QJsonValue(c)}});
    }
    if (!writeFile(QDir(storeDir()).filePath(QStringLiteral("history.json")), QJsonDocument(arr).toJson()))
        qWarning() << "Cover history could not be saved";
}

std::optional<Override> getOverride(const QString& trackPath) {
    try {
        for (const QString& f : customFiles(trackPath))
            if (suffixOf(f) != u".none") return Override{QStringLiteral("custom"), f};
        if (QFileInfo::exists(markerPath(trackPath))) return Override{QStringLiteral("removed"), QString()};
    } catch (...) {
        qDebug() << "Cover override lookup failed";
    }
    return std::nullopt;
}

QByteArray cropImageBytes(const QByteArray& data, const std::vector<double>& crop) {
    if (crop.empty()) return data;
    if (crop.size() != 4) fail(tr("Некорректная область кадрирования"));
    for (double v : crop)
        if (!std::isfinite(v)) fail(tr("Некорректная область кадрирования"));
    const double x = crop[0], y = crop[1], w = crop[2], h = crop[3];
    QString fmt;
    const QImage image = media::loadImage(data, false, &fmt);
    if (image.isNull()) fail(tr("Не удалось прочитать изображение"));
    const int width = image.width(), height = image.height();
    auto rnd = [](double v) { return static_cast<int>(std::nearbyint(v)); };
    const int left = std::max(0, std::min(width - 1, rnd(x * width)));
    const int top = std::max(0, std::min(height - 1, rnd(y * height)));
    const int right = std::max(left + 1, std::min(width, rnd((x + w) * width)));
    const int bottom = std::max(top + 1, std::min(height, rnd((y + h) * height)));
    if (left == 0 && top == 0 && right == width && bottom == height) return data;
    const QImage cropped = image.copy(left, top, right - left, bottom - top);
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    if ((fmt == u"jpeg" || fmt == u"jpg") && !cropped.hasAlphaChannel()) {
        QImageWriter wr(&buf, "JPEG");
        wr.setQuality(95);
        if (!wr.write(cropped)) fail(tr("Не удалось прочитать изображение"));
    } else {
        if (!cropped.save(&buf, "PNG")) fail(tr("Не удалось прочитать изображение"));
    }
    return out;
}

void setCustom(const QString& trackPath, const QString& imagePath, const std::vector<double>& crop) {
    const QFileInfo src(imagePath);
    if (!src.isFile()) fail(tr("Файл изображения не найден"));
    if (src.size() > kMaxCoverBytes) fail(tr("Изображение слишком большое (максимум 25 МБ)"));
    QByteArray data = cropImageBytes(readFile(imagePath), crop);
    QString fmt;
    const QImage img = media::loadImage(data, false, &fmt);
    if (img.isNull()) fail(tr("Не удалось прочитать изображение"));
    QString ext = media::extForFormat(fmt);
    if (ext.isEmpty()) {   // unusual format: normalise to PNG
        data = encodePng(img.convertToFormat(QImage::Format_ARGB32));
        ext = QStringLiteral(".png");
    }
    clearCustom(trackPath);
    QFile::remove(markerPath(trackPath));
    const QString target = QDir(storeDir()).filePath(keyOf(trackPath) + ext);
    // an old picture left behind, or a failed write, must not be reported as success
    if (!writeFile(target, data) || customFiles(trackPath) != QStringList{target})
        fail(tr("Не удалось сохранить обложку в папке плеера: {path}", {{"path", target}}));
}

void remove(const QString& trackPath) {
    clearCustom(trackPath);
    writeFile(markerPath(trackPath), {});
}

void reset(const QString& trackPath) {
    clearCustom(trackPath);
    QFile::remove(markerPath(trackPath));
}

std::optional<std::pair<QByteArray, QString>> originalCover(const QString& trackPath) {
    if (const auto ov = getOverride(trackPath)) {
        if (ov->origin == u"removed" || ov->file.isEmpty()) return std::nullopt;
        return std::make_pair(readFile(ov->file), suffixOf(ov->file));
    }
    std::optional<QByteArray> data;
    try { data = media::readAttachedPicture(trackPath); } catch (...) { qDebug() << "Embedded cover read failed"; }
    if (data && !data->isEmpty()) return std::make_pair(*data, media::guessExt(*data));
    const QDir folder = QFileInfo(trackPath).absoluteDir();
    for (const QString& name : media::folderCoverNames()) {
        const QString cand = folder.filePath(name);
        if (QFileInfo(cand).isFile()) {
            const QByteArray b = readFile(cand);
            QString ext = suffixOf(cand).toLower();
            if (ext.isEmpty()) ext = QStringLiteral(".jpg");
            return std::make_pair(b, ext);
        }
    }
    return std::nullopt;
}

QString exportCover(const QString& trackPath, const QString& destination) {
    const auto found = originalCover(trackPath);
    if (!found) fail(tr("У трека нет обложки"));
    QString dest = destination;
    static const QStringList okExt = {".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif"};
    if (!okExt.contains(suffixOf(destination).toLower())) dest += found->second;
    if (pathKey(dest) == pathKey(trackPath)) fail(tr("Нельзя перезаписать исходный файл"));
    if (!writeFile(dest, found->first)) fail(tr("Не удалось записать теги: {error}", {{"error", QStringLiteral("write")}}));
    return dest;
}

QByteArray loadPicture(const QString& imagePath, const std::vector<double>& crop) {
    const QFileInfo src(imagePath);
    if (!src.isFile()) fail(tr("Файл изображения не найден"));
    if (src.size() > kMaxCoverBytes) fail(tr("Изображение слишком большое (максимум 25 МБ)"));
    return pictureBytes(cropImageBytes(readFile(imagePath), crop)).bytes;
}

// ---------------------------------------------------------------------------------------------------------------
// writing into the audio file
// ---------------------------------------------------------------------------------------------------------------

bool writeEmbedded(const QString& path, const QByteArray& data) {
    std::optional<Picture> picture;
    if (!data.isEmpty()) picture = pictureBytes(data);

    auto unsupported = [&]() {
        return CoverWriteError(tr("формат {fmt} не поддерживает встроенные обложки", {{"fmt", fmtName(path)}}).toStdString());
    };
    static const QStringList raw = {"aac", "adts", "ac3", "eac3"};
    if (raw.contains(QFileInfo(path).suffix().toLower())) throw unsupported();

    TagLib::FileRef ref;
    try {
        ref = media::openRef(path, false);
    } catch (const std::exception& e) {
        throw CoverWriteError(
            tr("не удалось открыть файл для записи тегов ({error})", {{"error", QString::fromUtf8(e.what())}}).toStdString());
    }
    TagLib::File* file = ref.isNull() ? nullptr : ref.file();
    if (!file || !file->isValid()) throw unsupported();
    if (!QFileInfo(path).isWritable())
        throw CoverWriteError(tr("файл защищён от записи или занят другой программой").toStdString());

    auto saveFailed = [&]() {
        return CoverWriteError(tr("файл защищён от записи или занят другой программой").toStdString());
    };

    try {
        bool changed = true;
        if (auto* flac = dynamic_cast<TagLib::FLAC::File*>(file)) {
            changed = !flac->pictureList().isEmpty() || picture.has_value();
            flac->removePictures();
            if (picture) flac->addPicture(makeFlacPicture(*picture));
            if (changed && !flac->save()) throw saveFailed();
        } else if (auto* mp4 = dynamic_cast<TagLib::MP4::File*>(file)) {
            TagLib::MP4::Tag* tag = mp4->tag();
            const bool had = tag && tag->contains("covr");
            changed = had || picture.has_value();
            if (tag) {
                if (had) tag->removeItem("covr");
                if (picture) {
                    const auto fmt = picture->mime == u"image/png" ? TagLib::MP4::CoverArt::PNG : TagLib::MP4::CoverArt::JPEG;
                    TagLib::MP4::CoverArtList list;
                    list.append(TagLib::MP4::CoverArt(fmt, toBv(picture->bytes)));
                    tag->setItem("covr", TagLib::MP4::Item(list));
                }
            }
            if (changed && !mp4->save()) throw saveFailed();
        } else if (dynamic_cast<TagLib::Ogg::File*>(file)) {
            auto* xc = dynamic_cast<TagLib::Ogg::XiphComment*>(ref.tag());
            if (!xc) throw unsupported();
            bool had = !xc->pictureList().isEmpty();
            for (const char* k : {"METADATA_BLOCK_PICTURE", "COVERART", "COVERARTMIME"})
                if (xc->contains(k)) had = true;
            changed = had || picture.has_value();
            xc->removeAllPictures();
            xc->removeFields("COVERART");
            xc->removeFields("COVERARTMIME");
            if (picture) xc->addPicture(makeFlacPicture(*picture));
            if (changed && !file->save()) throw saveFailed();
        } else if (auto* asf = dynamic_cast<TagLib::ASF::File*>(file)) {
            TagLib::ASF::Tag* tag = asf->tag();
            const bool had = tag && tag->attributeListMap().contains("WM/Picture");
            changed = had || picture.has_value();
            if (tag) {
                if (had) tag->removeItem("WM/Picture");
                if (picture) {
                    TagLib::ASF::Picture p;
                    p.setType(TagLib::ASF::Picture::FrontCover);
                    p.setMimeType(media::toTl(picture->mime));
                    p.setDescription(TagLib::String());
                    p.setPicture(toBv(picture->bytes));
                    tag->setAttribute("WM/Picture", TagLib::ASF::Attribute(p));
                }
            }
            if (changed && !asf->save()) throw saveFailed();
        } else if (dynamic_cast<TagLib::APE::File*>(file) || dynamic_cast<TagLib::WavPack::File*>(file) ||
                   dynamic_cast<TagLib::MPC::File*>(file)) {
            TagLib::APE::Tag* tag = nullptr;
            if (auto* f = dynamic_cast<TagLib::APE::File*>(file)) tag = f->APETag(picture.has_value());
            else if (auto* f2 = dynamic_cast<TagLib::WavPack::File*>(file)) tag = f2->APETag(picture.has_value());
            else if (auto* f3 = dynamic_cast<TagLib::MPC::File*>(file)) tag = f3->APETag(picture.has_value());
            std::vector<TagLib::String> keys;
            if (tag)
                for (auto it = tag->itemListMap().begin(); it != tag->itemListMap().end(); ++it)
                    if (it->first.upper().startsWith("COVER ART")) keys.push_back(it->first);
            changed = !keys.empty() || picture.has_value();
            if (tag) {
                for (const auto& k : keys) tag->removeItem(k);
                if (picture) {
                    const QByteArray head = picture->mime == u"image/png" ? QByteArray("cover.png") : QByteArray("cover.jpg");
                    tag->setData("Cover Art (Front)", toBv(head + QByteArray(1, '\0') + picture->bytes));
                }
            }
            if (changed && !file->save()) throw saveFailed();
        } else if (auto* mpeg = dynamic_cast<TagLib::MPEG::File*>(file)) {
            TagLib::ID3v2::Tag* tag = mpeg->ID3v2Tag(picture.has_value());
            changed = tag ? setId3Cover(tag, picture) : false;
            // ID3v2.3: understood by every player/Explorer; other tag kinds stay untouched
            if (changed && !mpeg->save(TagLib::MPEG::File::ID3v2, TagLib::File::StripNone, TagLib::ID3v2::v3))
                throw saveFailed();
        } else if (auto* wav = dynamic_cast<TagLib::RIFF::WAV::File*>(file)) {
            changed = setId3Cover(wav->ID3v2Tag(), picture);
            if (changed && !wav->save()) throw saveFailed();
        } else if (auto* aiff = dynamic_cast<TagLib::RIFF::AIFF::File*>(file)) {
            changed = setId3Cover(aiff->tag(), picture);
            if (changed && !aiff->save()) throw saveFailed();
        } else if (auto* tta = dynamic_cast<TagLib::TrueAudio::File*>(file)) {
            changed = setId3Cover(tta->ID3v2Tag(picture.has_value()), picture);
            if (changed && !tta->save()) throw saveFailed();
        } else {
            throw unsupported();
        }
        return changed;
    } catch (const CoverWriteError&) {
        throw;
    } catch (const std::exception& e) {
        throw CoverWriteError(
            tr("не удалось записать теги ({error})", {{"error", QString::fromUtf8(e.what())}}).toStdString());
    }
}

bool hasBackup(const QString& trackPath) {
    try { return !backupFiles(trackPath).isEmpty(); } catch (...) { return false; }
}

// ---------------------------------------------------------------------------------------------------------------
// operations used by the controller
// ---------------------------------------------------------------------------------------------------------------

CoverResult applySet(const QString& trackPath, const QString& imagePath, const std::vector<double>& crop) {
    const QByteArray data = loadPicture(imagePath, crop);
    bool created = false;
    try {
        created = makeBackup(trackPath);
        writeEmbedded(trackPath, data);
    } catch (const CoverWriteError& e) {
        if (created) dropBackup(trackPath);
        setCustom(trackPath, imagePath, crop);
        remember(imagePath, crop);
        return CoverResult{QStringLiteral("player"), QString::fromUtf8(e.what())};
    }
    remember(imagePath, crop);
    std::optional<QByteArray> back;
    try { back = media::readAttachedPicture(trackPath); } catch (...) {}
    if (!back || back->isEmpty()) {   // written, but the player cannot read it back
        setCustom(trackPath, imagePath, crop);
        return CoverResult{QStringLiteral("player"), tr("обложка из этого файла не читается")};
    }
    reset(trackPath);   // the file's own cover is used from now on
    return CoverResult{QStringLiteral("file"), QString()};
}

CoverResult applyRemove(const QString& trackPath) {
    bool created = false;
    CoverResult result{QStringLiteral("file"), QString()};
    try {
        created = makeBackup(trackPath);
        writeEmbedded(trackPath, {});
    } catch (const CoverWriteError& e) {
        if (created) dropBackup(trackPath);
        result = CoverResult{QStringLiteral("player"), QString::fromUtf8(e.what())};
    }
    remove(trackPath);   // marker: also keeps a cover.jpg next to the file hidden
    return result;
}

CoverResult applyReset(const QString& trackPath) {
    CoverResult result{QStringLiteral("player"), QString()};
    bool isNone = false;
    const auto [exists, data] = readBackup(trackPath, &isNone);
    if (exists) {
        try {
            writeEmbedded(trackPath, data);
        } catch (const CoverWriteError& e) {
            result = CoverResult{QStringLiteral("player"), QString::fromUtf8(e.what())};   // backup stays for retry
            reset(trackPath);
            return result;
        }
        dropBackup(trackPath);
        result = CoverResult{QStringLiteral("file"), QString()};
    }
    reset(trackPath);
    return result;
}

}  // namespace uni::covers
