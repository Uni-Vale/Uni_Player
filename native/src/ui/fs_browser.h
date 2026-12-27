// File-system helper behind the in-app file browser (port of ui/fs_browser.py).
// Slots return plain maps/lists so QML needs no custom model.
#pragma once
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace uni {

class FileBrowser : public QObject {
    Q_OBJECT
public:
    explicit FileBrowser(QObject* parent = nullptr) : QObject(parent) {}

    Q_INVOKABLE QVariantList places() const;
    Q_INVOKABLE QString parentOf(const QString& path) const;
    Q_INVOKABLE QString startFolder(const QString& preferred) const;
    // kind: "audio", "image" or "all" (files are filtered, folders always shown)
    Q_INVOKABLE QVariantMap list(const QString& path, const QString& kind, bool dirsOnly) const;
    // Empty string if a file can be created in `folder`; else a user-facing reason.
    Q_INVOKABLE QString checkWritable(const QString& folder) const;
    Q_INVOKABLE bool exists(const QString& path) const;
    Q_INVOKABLE QString join(const QString& folder, const QString& name) const;
    Q_INVOKABLE QString toUrl(const QString& path) const;
    Q_INVOKABLE QString fromUrl(const QString& url) const;
    Q_INVOKABLE QString dirname(const QString& path) const;
    Q_INVOKABLE QString basename(const QString& path) const;
};

namespace fsutil {
QString normPath(const QString& path);      // os.path.normpath (native separators)
QString pyDirname(const QString& path);     // os.path.dirname
}

}  // namespace uni
