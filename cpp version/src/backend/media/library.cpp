#include "media/library.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QDebug>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <system_error>
#include <utility>

#include "media/media_util.h"

namespace uni {

namespace fs = std::filesystem;

namespace {
constexpr int kMaxDepth = 24;

#ifdef _WIN32
constexpr QChar kSep = u'\\';
#else
constexpr QChar kSep = u'/';
#endif

QString joinRel(const QString& rel, const QString& name) { return rel.isEmpty() ? name : rel + kSep + name; }

QStringList relParts(const QString& rel) {
    QStringList out;
    for (const QString& p : rel.split(QRegularExpression(QStringLiteral("[/\\\\]")), Qt::SkipEmptyParts))
        if (p != u".") out << p;
    return out;
}

// Path(path).resolve()
QString resolvePath(const QString& path) {
    QFileInfo fi(path);
    QString c = fi.canonicalFilePath();
    if (c.isEmpty()) c = QDir::cleanPath(fi.absoluteFilePath());
    return QDir::toNativeSeparators(c);
}

bool hasSupportedExt(const QString& name) {
    const qsizetype dot = name.lastIndexOf(u'.');
    if (dot < 0) return false;
    // os.path.splitext ignores leading dots
    qsizetype lead = 0;
    while (lead < name.size() && name[lead] == u'.') ++lead;
    if (dot < lead) return false;
    return supportedMediaExtensions().contains(name.mid(dot).toLower());
}

struct Entry { QString name; fs::path path; bool isDir; bool isFile; };

void visit(const fs::path& dir, const QString& rel, int depth, const QString& rootKey, int limit,
           QVector<ScannedTrack>& out) {
    if (depth > kMaxDepth || static_cast<int>(out.size()) >= limit) return;
    std::vector<Entry> entries;
    try {
        std::error_code ec;
        fs::directory_iterator it(dir, ec), end;
        if (ec) return;
        for (; it != end; it.increment(ec)) {
            if (ec) break;
            Entry e;
            e.path = it->path();
            e.name = media::fromFs(e.path.filename());
            std::error_code e2;
            const fs::file_status st = it->symlink_status(e2);   // never follows symlinks (no cycles)
            e.isDir = !e2 && st.type() == fs::file_type::directory;
            e.isFile = !e2 && st.type() == fs::file_type::regular;
            entries.push_back(std::move(e));
        }
    } catch (const std::exception&) {
        return;
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [](const Entry& a, const Entry& b) { return a.name.toLower() < b.name.toLower(); });
    std::vector<const Entry*> subdirs;
    for (const Entry& e : entries) {
        if (e.name.startsWith(u'.')) continue;
        if (e.isDir) {
            subdirs.push_back(&e);
        } else if (e.isFile && hasSupportedExt(e.name)) {
            if (static_cast<int>(out.size()) >= limit) return;
            out.push_back(ScannedTrack{resolvePath(media::fromFs(e.path)), rootKey, rel});
        }
    }
    for (const Entry* e : subdirs) visit(e->path, joinRel(rel, e->name), depth + 1, rootKey, limit, out);
}
}  // namespace

QString ScannedTrack::group() const { return groupLabel(relDir); }

QString pathKey(const QString& path) {
    QString p = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    p = QDir::toNativeSeparators(p);
#ifdef _WIN32
    p = p.toLower();
#endif
    return p;
}

QString groupLabel(const QString& relDir) {
    if (relDir.isEmpty()) return {};
    const QStringList parts = relDir.split(QRegularExpression(QStringLiteral("[/\\\\]")), Qt::SkipEmptyParts);
    return parts.isEmpty() ? relDir : parts.last();
}

bool sortLess(const QString& relDirA, const QString& nameA, const QString& relDirB, const QString& nameB) {
    auto key = [](const QString& rel, const QString& name) {
        std::vector<std::pair<int, QString>> k;
        for (const QString& p : relParts(rel)) k.emplace_back(1, p.toLower());
        k.emplace_back(0, name.toLower());
        return k;
    };
    return key(relDirA, nameA) < key(relDirB, nameB);
}

QVector<ScannedTrack> walkFolder(const QString& root, int limit) {
    QVector<ScannedTrack> out;
    visit(media::fsPath(root), QString(), 0, pathKey(root), limit, out);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------

struct FolderWatcher::Impl {
    QStringList rawRoots, rootKeys;
    Sink sink;
    IgnoreFn isIgnored;
    double interval;
    std::mutex m;                 // guards known/newSeen/goneSeen (scanOnce) and stop flag
    std::condition_variable cv;
    bool stopFlag = false;
    std::thread th;
    QHash<QString, ScannedTrack> known;
    QHash<QString, qint64> newSeen;
    QHash<QString, int> goneSeen;
    std::mutex scanMutex;

    static bool belongs(const QString& key, const QString& rootKey) {
        return key.startsWith(rootKey + kSep) || key == rootKey;
    }
    bool stopped() { std::lock_guard<std::mutex> l(m); return stopFlag; }

    void scan() {
        std::lock_guard<std::mutex> sl(scanMutex);
        for (qsizetype i = 0; i < rawRoots.size(); ++i) {
            if (stopped()) return;
            const QString& raw = rawRoots[i];
            const QString& rootKey = rootKeys[i];
            if (!QFileInfo(raw).isDir()) continue;   // unmounted / renamed root: not a mass deletion
            QHash<QString, ScannedTrack> current;
            for (const ScannedTrack& t : walkFolder(raw)) current.insert(pathKey(t.path), t);
            FolderChange change;
            change.root = rootKey;

            // keep deterministic order of "added": iterate in scan order
            for (const ScannedTrack& t : walkFolder(raw)) {
                const QString key = pathKey(t.path);
                if (known.contains(key)) { goneSeen.remove(key); continue; }
                if (isIgnored && isIgnored(key)) { known.insert(key, t); continue; }
                QFileInfo fi(t.path);
                if (!fi.exists()) continue;
                const qint64 size = fi.size();
                auto it = newSeen.find(key);
                if (it != newSeen.end() && it.value() == size) {
                    newSeen.erase(it);
                    known.insert(key, t);
                    change.added.push_back(t);
                } else {
                    newSeen.insert(key, size);
                }
            }
            for (const QString& k : newSeen.keys())
                if (!current.contains(k) && belongs(k, rootKey)) newSeen.remove(k);

            const QStringList knownKeys = known.keys();
            for (const QString& key : knownKeys) {
                const ScannedTrack track = known.value(key);
                if (track.root != rootKey || current.contains(key)) continue;
                const int count = goneSeen.value(key, 0) + 1;
                if (count >= 2 && !QFileInfo::exists(track.path)) {
                    goneSeen.remove(key);
                    known.remove(key);
                    change.removed.push_back(key);
                } else {
                    goneSeen.insert(key, count);
                }
            }
            if ((!change.added.isEmpty() || !change.removed.isEmpty()) && sink) sink(change);
        }
    }
};

FolderWatcher::FolderWatcher(const QStringList& roots, const QVector<ScannedTrack>& known, Sink sink,
                             IgnoreFn isIgnored, double intervalSeconds)
    : d(new Impl) {
    d->rawRoots = roots;
    for (const QString& r : roots) d->rootKeys << pathKey(r);
    d->sink = std::move(sink);
    d->isIgnored = std::move(isIgnored);
    d->interval = std::max(0.05, intervalSeconds);
    for (const ScannedTrack& t : known) d->known.insert(pathKey(t.path), t);
}

FolderWatcher::~FolderWatcher() { stop(); }

void FolderWatcher::start() {
    if (d->th.joinable()) return;
    d->th = std::thread([this] {
        for (;;) {
            {
                std::unique_lock<std::mutex> l(d->m);
                if (d->cv.wait_for(l, std::chrono::duration<double>(d->interval), [&] { return d->stopFlag; })) return;
            }
            try {
                d->scan();
            } catch (const std::exception& e) {
                qWarning() << "Folder watch scan failed:" << e.what();
            }
        }
    });
}

void FolderWatcher::stop() {
    {
        std::lock_guard<std::mutex> l(d->m);
        d->stopFlag = true;
    }
    d->cv.notify_all();
    if (d->th.joinable()) {
        if (d->th.get_id() == std::this_thread::get_id()) d->th.detach();
        else d->th.join();
    }
}

QStringList FolderWatcher::roots() const { return d->rootKeys; }

void FolderWatcher::scanOnce() { d->scan(); }

}  // namespace uni
