#include "fs_browser.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>
#include <algorithm>
#include <cerrno>
#include <cstring>

#include "common/i18n.h"
#include "common/log_setup.h"

namespace uni {

using i18n::tr;

namespace {

const QSet<QString>& imageExts() {
    static const QSet<QString> s{".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif"};
    return s;
}
const QSet<QString>& audioExts() {
    static const QSet<QString> s{".wav", ".flac", ".mp3", ".ogg", ".opus", ".m4a", ".aac", ".wma", ".aiff",
                                 ".aif", ".ape", ".mp4", ".mkv", ".webm", ".mov"};
    return s;
}
constexpr int kMaxEntries = 4000;

#ifdef _WIN32
constexpr bool kIsNt = true;
#else
constexpr bool kIsNt = false;
#endif

QString urlOf(const QString& path) { return QUrl::fromLocalFile(path).toString(); }

QString extOf(const QString& name) {   // os.path.splitext(name)[1].lower()
    const qsizetype dot = name.lastIndexOf('.');
    if (dot <= 0) return {};
    // leading dots only (".bashrc") -> no extension
    qsizetype i = 0;
    while (i < name.size() && name[i] == '.') ++i;
    if (dot < i) return {};
    return name.mid(dot).toLower();
}

struct Stage { QString name; bool ok; QString reason; };

QString describe(const QFile& f, int err) {
    return tr(QStringLiteral("{reason} (код {code})"), {{"reason", f.errorString()}, {"code", err}});
}

// Try create / write / rename / delete in `folder`; report each stage.
QList<Stage> probeFolder(const QString& folder) {
    QList<Stage> results;
    const QString probe = QDir(folder).filePath(
        QStringLiteral("uni-audio-write-test-%1.tmp").arg(QCoreApplication::applicationPid()));
    const QString renamed = probe + QStringLiteral(".r");
    QFile file(probe);
    errno = 0;
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        results.append({QStringLiteral("создание"), false, describe(file, errno)});
        return results;
    }
    results.append({QStringLiteral("создание"), true, {}});
    errno = 0;
    if (file.write("test", 4) == 4 && file.flush()) {
        file.close();
        results.append({QStringLiteral("запись"), true, {}});
    } else {
        const int err = errno;
        results.append({QStringLiteral("запись"), false, describe(file, err)});
        file.close();
    }
    QString current = probe;
    {
        QFile::remove(renamed);
        QFile f(probe);
        errno = 0;
        if (f.rename(renamed)) {
            current = renamed;
            results.append({QStringLiteral("переименование"), true, {}});
        } else {
            results.append({QStringLiteral("переименование"), false, describe(f, errno)});
        }
    }
    {
        QFile f(current);
        errno = 0;
        if (f.remove()) results.append({QStringLiteral("удаление"), true, {}});
        else results.append({QStringLiteral("удаление"), false, describe(f, errno)});
    }
    return results;
}

bool isSep(QChar c) { return c == '/' || (kIsNt && c == '\\'); }

}  // namespace

namespace fsutil {

QString normPath(const QString& path) {
    if (path.isEmpty()) return {};
    return QDir::toNativeSeparators(QDir::cleanPath(path));
}

QString pyDirname(const QString& path) {
    QString drive;
    QString rest = path;
    if (kIsNt && path.size() >= 2 && path[1] == ':') {
        drive = path.left(2);
        rest = path.mid(2);
    }
    qsizetype i = 0;
    for (qsizetype k = rest.size() - 1; k >= 0; --k) {
        if (isSep(rest[k])) { i = k + 1; break; }
    }
    QString head = rest.left(i);
    bool allSep = !head.isEmpty();
    for (QChar c : head) if (!isSep(c)) { allSep = false; break; }
    if (!head.isEmpty() && !allSep) {
        while (!head.isEmpty() && isSep(head.back())) head.chop(1);
    }
    return drive + head;
}

}  // namespace fsutil

using fsutil::normPath;

QVariantList FileBrowser::places() const {
    QVariantList items;
    QSet<QString> seen;
    auto add = [&](const QString& name, const QString& path, const QString& icon) {
        if (path.isEmpty() || !QFileInfo(path).isDir()) return;
        const QString n = normPath(path);
        const QString key = n.toLower();
        if (seen.contains(key)) return;
        seen.insert(key);
        items.append(QVariantMap{{"name", name}, {"path", n}, {"icon", icon}});
    };
    using SL = QStandardPaths;
    add(i18n::tr("Музыка"), SL::writableLocation(SL::MusicLocation), "music");
    add(i18n::tr("Загрузки"), SL::writableLocation(SL::DownloadLocation), "download");
    add(i18n::tr("Рабочий стол"), SL::writableLocation(SL::DesktopLocation), "folder");
    add(i18n::tr("Документы"), SL::writableLocation(SL::DocumentsLocation), "folder");
    add(i18n::tr("Изображения"), SL::writableLocation(SL::PicturesLocation), "image");
    add(i18n::tr("Видео"), SL::writableLocation(SL::MoviesLocation), "folder");
    add(i18n::tr("Домашняя папка"), QDir::homePath(), "folder");
    if (kIsNt) {
        for (char letter = 'A'; letter <= 'Z'; ++letter) {
            const QString root = QStringLiteral("%1:\\").arg(QChar(letter));
            add(i18n::tr("Диск {letter}:", {{"letter", QString(QChar(letter))}}), root, "drive");
        }
    } else {
        add(i18n::tr("Корень"), QStringLiteral("/"), "drive");
    }
    return items;
}

QString FileBrowser::parentOf(const QString& pathIn) const {
    const QString path = normPath(pathIn);
    QString trimmed = path;
    while (!trimmed.isEmpty() && (trimmed.back() == '/' || trimmed.back() == '\\')) trimmed.chop(1);
    const QString parent = path.isEmpty() ? QString() : fsutil::pyDirname(trimmed);
    return (!parent.isEmpty() && parent != path) ? parent : QString();
}

QString FileBrowser::startFolder(const QString& preferred) const {
    const QString candidates[] = {preferred, QStandardPaths::writableLocation(QStandardPaths::MusicLocation),
                                  QDir::homePath()};
    for (const QString& c : candidates)
        if (!c.isEmpty() && QFileInfo(c).isDir()) return normPath(c);
    return normPath(QDir::tempPath());
}

QVariantMap FileBrowser::list(const QString& pathIn, const QString& kind, bool dirsOnly) const {
    const QString path = normPath(pathIn);
    QVariantMap result{{"path", path}, {"parent", parentOf(path)}, {"entries", QVariantList{}},
                       {"error", QString()}, {"truncated", false}};
    const QSet<QString>* exts = kind == QLatin1String("audio")   ? &audioExts()
                                : kind == QLatin1String("image") ? &imageExts()
                                                                 : nullptr;
    struct Item { QString name; QVariantMap map; };
    QList<Item> folders, files;
    const QFileInfo info(path);
    if (path.isEmpty() || !info.exists()) {
        result["error"] = i18n::tr("Папка не найдена");
    } else if (!info.isDir()) {
        result["error"] = i18n::tr("Не удалось прочитать папку: {error}", {{"error", QStringLiteral("Not a directory")}});
    } else if (!info.isReadable() || !info.isExecutable()) {
        result["error"] = i18n::tr("Нет доступа к этой папке");
    } else {
        QDirIterator it(path, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
        while (it.hasNext()) {
            if (folders.size() + files.size() >= kMaxEntries) {
                result["truncated"] = true;
                break;
            }
            it.next();
            const QFileInfo fi = it.fileInfo();
            const QString name = fi.fileName();
            if (!kIsNt && name.startsWith('.')) continue;
            const QString full = normPath(fi.absoluteFilePath());
            if (fi.isDir()) {
                folders.append({name, QVariantMap{{"name", name}, {"path", full}, {"dir", true},
                                                  {"image", false}, {"size", 0}}});
                continue;
            }
            if (dirsOnly) continue;
            const QString ext = extOf(name);
            if (exts && !exts->contains(ext)) continue;
            files.append({name, QVariantMap{{"name", name}, {"path", full}, {"dir", false},
                                            {"image", imageExts().contains(ext)}, {"size", fi.size()},
                                            {"url", urlOf(full)}}});
        }
    }
    auto byName = [](const Item& a, const Item& b) { return a.name.toLower() < b.name.toLower(); };
    std::stable_sort(folders.begin(), folders.end(), byName);
    std::stable_sort(files.begin(), files.end(), byName);
    QVariantList entries;
    for (const Item& i : folders) entries.append(i.map);
    for (const Item& i : files) entries.append(i.map);
    result["entries"] = entries;
    return result;
}

QString FileBrowser::checkWritable(const QString& folderIn) const {
    const QString folder = normPath(folderIn);
    if (folder.isEmpty() || !QFileInfo(folder).isDir()) return i18n::tr("Папка не существует");
    const QList<Stage> stages = probeFolder(folder);
    const Stage* failed = nullptr;
    for (const Stage& st : stages) {
        if ((st.name == QLatin1String("создание") || st.name == QLatin1String("запись")) && !st.ok) {
            failed = &st;
            break;
        }
    }
    if (!failed) return {};
    if (security::isLowIntegrity()) return QString::fromUtf8(security::kLowIntegrityHelp);
    return i18n::tr("Нельзя создать файл в этой папке: {reason}", {{"reason", failed->reason}});
}

bool FileBrowser::exists(const QString& path) const {
    const QString p = normPath(path);
    return !p.isEmpty() && (QFileInfo::exists(p) || QFileInfo(p).isSymLink());
}

QString FileBrowser::join(const QString& folder, const QString& nameIn) const {
    QString name;
    for (QChar ch : nameIn) {
        const bool bad = QStringLiteral("<>:\"/\\|?*").contains(ch) || ch.unicode() < 32;
        name.append(bad ? QChar('_') : ch);
    }
    int b = 0, e = static_cast<int>(name.size());
    while (b < e && (name[b] == ' ' || name[b] == '.')) ++b;
    while (e > b && (name[e - 1] == ' ' || name[e - 1] == '.')) --e;
    name = name.mid(b, e - b);
    if (name.isEmpty()) return {};
    QString base = normPath(folder);
    if (base.isEmpty()) return name;
    const QChar sep = QDir::separator();
    if (!isSep(base.back())) base.append(sep);
    return base + name;
}

QString FileBrowser::toUrl(const QString& path) const { return urlOf(normPath(path)); }

QString FileBrowser::fromUrl(const QString& url) const {
    if (url.startsWith(QLatin1String("file:"))) return normPath(QUrl(url).toLocalFile());
    return normPath(url);
}

QString FileBrowser::dirname(const QString& path) const { return fsutil::pyDirname(normPath(path)); }

QString FileBrowser::basename(const QString& pathIn) const {
    const QString path = normPath(pathIn);
    qsizetype i = 0;
    for (qsizetype k = path.size() - 1; k >= 0; --k) {
        if (isSep(path[k])) { i = k + 1; break; }
    }
    return path.mid(i);
}

}  // namespace uni
