// File dialogs of the player, shown by the Uni_GUI shell (port of ui/dialogs.py).
// QML calls these slots (context object "dialogs"); the picked paths go back to the bridge.
#pragma once
#include <QObject>
#include <QString>

namespace uni {

class App;
class UiBridge;

class FileDialogs : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool openPlaylist READ openPlaylist CONSTANT)

public:
    FileDialogs(App& app, UiBridge& bridge, bool openPlaylist, QObject* parent = nullptr)
        : QObject(parent), m_app(app), m_bridge(bridge), m_openPlaylist(openPlaylist) {}

    bool openPlaylist() const { return m_openPlaylist; }

    Q_INVOKABLE void browseFiles();
    Q_INVOKABLE void browseFolder();
    Q_INVOKABLE void browseExport();
    Q_INVOKABLE void browseCoverSave();
    Q_INVOKABLE void browseCoverPick();

signals:
    void cropRequested(const QString& path);   // a picture was chosen as the cover: show the crop dialog
    void aboutRequested();                     // raised by the settings panel, shown by the page

private:
    App& m_app;
    UiBridge& m_bridge;
    bool m_openPlaylist;
};

}  // namespace uni
