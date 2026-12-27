// Folder scanning + live watching (port of uni_audio/library.py).
#pragma once
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "../../common/constants.h"

namespace uni {

struct ScannedTrack {
    QString path;
    QString root;      // normalised folder the file was found in ("" = dropped file)
    QString relDir;    // relative to root ("" = directly in it)
    QString group() const;
};

QString pathKey(const QString& path);              // os.path.normcase(abspath)  (lower-case on Windows only)
QString groupLabel(const QString& relDir);         // last path component
// sort key: root files first, then sub-folders by name (case-insensitive natural order as in Python's sort_key)
bool sortLess(const QString& relDirA, const QString& nameA, const QString& relDirB, const QString& nameB);
QVector<ScannedTrack> walkFolder(const QString& root, int limit = kMaxQueueItems);

struct FolderChange {
    QString root;
    QVector<ScannedTrack> added;
    QStringList removed;     // path keys
};

class FolderWatcher {
public:
    using Sink = std::function<void(const FolderChange&)>;   // called from the watcher thread; sink must be thread-safe
    using IgnoreFn = std::function<bool(const QString& key)>;
    FolderWatcher(const QStringList& roots, const QVector<ScannedTrack>& known, Sink sink, IgnoreFn isIgnored,
                  double intervalSeconds = 2.5);
    ~FolderWatcher();
    void start();
    void stop();
    QStringList roots() const;
    void scanOnce();       // exposed for tests
private:
    struct Impl; std::unique_ptr<Impl> d;
};

}  // namespace uni
