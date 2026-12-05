// UI process application object (port of ui/app.py UiApplication).
#pragma once
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QStringList>

#include "graphics.h"

class QGuiApplication;
class QLockFile;
class QQmlApplicationEngine;
class QQuickWindow;
class QTcpServer;
class QTcpSocket;
class QTimer;

namespace uni {

class UiBridge;
class UiIpcClient;
class FileBrowser;

struct UiArgs {
    QString gfx = QStringLiteral("auto");
    bool verbose = false;
    bool noAutostart = false;
    bool openPlaylist = false;   // --open-playlist: start with the playlist drawer open
    double smokeTest = 0.0;   // --smoke-test SECONDS (diagnostics)
    QStringList paths;
    QStringList rawArgs;   // original argv[1:], reused for the renderer relaunch
};

// Parses argv[1:]. Returns false (message in `error`) on invalid options; `exitNow` for --help/--version.
bool parseUiArgs(const QStringList& argv, UiArgs& out, QString& error, bool& exitNow);

class UiApplication : public QObject {
    Q_OBJECT
public:
    // `app` must outlive this object.  `gfx` is the selection configured before the QGuiApplication.
    UiApplication(QGuiApplication* app, const UiArgs& args, const ui::GraphicsSelection& gfx);
    ~UiApplication() override;

    // 0 = ok / continue, otherwise process exit code (SystemExit equivalent).  `exited` set when
    // construction decided that the process should end immediately (e.g. second instance).
    bool shouldExit() const { return m_exit; }
    int exitCode() const { return m_exitCode; }
    int run();
    int relaunchAttempt() const { return m_relaunchAttempt; }

private slots:
    void onNewConnection();
    void onSceneGraphError(int error, const QString& message);
    void applyRounding();
    void verifyRuntimeGraphics();
    void cleanup();

private:
    bool activateExisting(const QStringList& paths);
    void onConnectionData(QTcpSocket* connection);
    void raiseWindow();
    void setup();

    QGuiApplication* m_app;
    UiArgs m_args;
    ui::GraphicsSelection m_gfx;
    QStringList m_openPaths;
    QLockFile* m_lock = nullptr;
    QTcpServer* m_server = nullptr;
    QQmlApplicationEngine* m_engine = nullptr;
    QPointer<QQuickWindow> m_window;
    UiBridge* m_bridge = nullptr;
    UiIpcClient* m_ipc = nullptr;
    FileBrowser* m_fs = nullptr;
    QTimer* m_roundingTimer = nullptr;
    QString m_blurMode;
    int m_relaunchAttempt = 0;
    bool m_exit = false;
    int m_exitCode = 0;
    bool m_cleaned = false;
};

QStringList resolvePaths(const QStringList& raw);

}  // namespace uni
