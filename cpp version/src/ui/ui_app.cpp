// UI process application object (port of ui/app.py).
#include "ui_app.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHostAddress>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickWindow>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include "bridge.h"
#include "common/constants.h"
#include "common/dialogs.h"
#include "common/icons.h"
#include "common/log_setup.h"
#include "common/paths.h"
#include "fs_browser.h"
#include "ipc_client.h"
#include "window_effects.h"

#ifdef _WIN32
#include "backend/winshell.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace uni {

namespace {
const QStringList kGfxChoices = {"auto", "vulkan", "d3d11", "d3d12", "opengl", "software"};
}

bool parseUiArgs(const QStringList& argv, UiArgs& out, QString& error, bool& exitNow) {
    exitNow = false;
    out = UiArgs{};
    out.rawArgs = argv;
    const QString envGfx = qEnvironmentVariable("UNI_AUDIO_GFX");
    if (!envGfx.isEmpty()) out.gfx = envGfx;
    bool onlyPaths = false;
    for (int i = 0; i < argv.size(); ++i) {
        const QString a = argv[i];
        if (onlyPaths || !a.startsWith(QLatin1String("--")) || a == QLatin1String("--")) {
            if (!onlyPaths && a == QLatin1String("--")) { onlyPaths = true; continue; }
            out.paths << a;
            continue;
        }
        QString name = a, value;
        bool hasValue = false;
        const int eq = a.indexOf('=');
        if (eq > 0) { name = a.left(eq); value = a.mid(eq + 1); hasValue = true; }
        auto takeValue = [&]() -> bool {
            if (hasValue) return true;
            if (i + 1 < argv.size()) { value = argv[++i]; return true; }
            error = QStringLiteral("argument %1: expected one argument").arg(name);
            return false;
        };
        if (name == QLatin1String("--gfx")) {
            if (!takeValue()) return false;
            if (!kGfxChoices.contains(value)) {
                error = QStringLiteral("argument --gfx: invalid choice: '%1' (choose from %2)")
                            .arg(value, kGfxChoices.join(", "));
                return false;
            }
            out.gfx = value;
        } else if (name == QLatin1String("--verbose")) {
            out.verbose = true;
        } else if (name == QLatin1String("--no-autostart")) {
            out.noAutostart = true;
        } else if (name == QLatin1String("--smoke-test")) {
            if (!takeValue()) return false;
            bool ok = false;
            out.smokeTest = value.toDouble(&ok);
            if (!ok) { error = QStringLiteral("argument --smoke-test: invalid value"); return false; }
        } else if (name == QLatin1String("--version")) {
            error = QStringLiteral("uni_audio_ui %1").arg(kAppVersion);
            exitNow = true;
            return true;
        } else if (name == QLatin1String("--help")) {
            error = QStringLiteral(
                "usage: uni_audio_ui [--gfx {auto,vulkan,d3d11,d3d12,opengl,software}] [--verbose]\n"
                "                    [--no-autostart] [--smoke-test SECONDS] [paths ...]");
            exitNow = true;
            return true;
        } else {
            error = QStringLiteral("unrecognized arguments: %1").arg(a);
            return false;
        }
    }
    if (!kGfxChoices.contains(out.gfx)) out.gfx = QStringLiteral("auto");
    return true;
}

QStringList resolvePaths(const QStringList& raw) {
    QStringList result;
    for (QString text : raw) {
        text = text.trimmed();
        if (text.size() >= 2 && text.startsWith('"') && text.endsWith('"')) text = text.mid(1, text.size() - 2);
        text = text.trimmed();
        if (text.isEmpty()) continue;
        if (text == QLatin1String("~") || text.startsWith(QLatin1String("~/")))
            text = QDir::homePath() + text.mid(1);
        const QFileInfo fi(text);
        const QString canon = fi.canonicalFilePath();
        result << QDir::toNativeSeparators(canon.isEmpty() ? QDir::cleanPath(fi.absoluteFilePath()) : canon);
    }
    return result;
}

UiApplication::UiApplication(QGuiApplication* app, const UiArgs& args, const ui::GraphicsSelection& gfx)
    : QObject(app), m_app(app), m_args(args), m_gfx(gfx) {
#ifdef _WIN32
    winshell::setProcessAppId();
#endif
    app->setApplicationName(kAppName);
    app->setApplicationDisplayName(kAppName);
    app->setApplicationVersion(kAppVersion);
    const QString iconPath = icons::appIconPath();
    if (!iconPath.isEmpty() && QFile::exists(iconPath)) app->setWindowIcon(QIcon(iconPath));

    m_openPaths = resolvePaths(args.paths);
    m_lock = new QLockFile(paths::uiLockPath());
    m_lock->setStaleLockTime(30000);
    if (!m_lock->tryLock(0)) {
        // The first instance may still be starting its activation server (Explorer launches one
        // process per selected file), so retry briefly.
        bool activated = false;
        for (int attempt = 0; attempt < 15; ++attempt) {
            if (activateExisting(m_openPaths)) { activated = true; break; }
            QThread::msleep(200);
        }
        if (!activated) {
            const QString reason = describeLockFailure(*m_lock, paths::uiLockPath());
            const QString statePath = QDir(QFileInfo(paths::uiLockPath()).absolutePath()).absolutePath();
            QString text = QStringLiteral("Не удалось запустить UNI Audio.\n\n%1\n\n").arg(reason);
            if (security::isLowIntegrity()) text += QString::fromUtf8(security::kLowIntegrityHelp) + QStringLiteral("\n\n");
            text += QStringLiteral(
                        "Файлы состояния: %1\n\n"
                        "Если программа уже запущена — закройте её (включая backend в диспетчере задач). "
                        "Если папку создавал запуск от имени администратора, обычному пользователю она "
                        "может быть недоступна: переименуйте её и запустите снова.")
                        .arg(statePath);
            showErrorDialog(QStringLiteral("UNI Audio"), text);
            m_exitCode = 2;
        }
        delete m_lock;
        m_lock = nullptr;
        m_exit = true;
        return;
    }
    setup();
}

UiApplication::~UiApplication() {
    cleanup();
}

void UiApplication::setup() {
    const auto qtApi = ui::applyToQt(m_gfx);
    qInfo().noquote() << "Selected Qt graphics API:" << int(qtApi) << m_gfx.apiName;
    const QString level = security::integrityLevel();
    qInfo().noquote() << "Process integrity level:" << level;
    if (level == QLatin1String("low")) qWarning().noquote() << security::kLowIntegrityHelp;

    m_ipc = new UiIpcClient(this);
    m_ipc->start();
    m_bridge = new UiBridge(m_ipc, !m_args.noAutostart, this);
    connect(m_bridge, &UiBridge::quitRequested, m_app, &QCoreApplication::quit);

    m_engine = new QQmlApplicationEngine(this);
    connect(m_engine, &QQmlApplicationEngine::warnings, this, [](const QList<QQmlError>& list) {
        for (const auto& w : list) qWarning().noquote() << "QML:" << w.toString();
    });
    m_fs = new FileBrowser(this);
    QQmlContext* ctx = m_engine->rootContext();
    ctx->setContextProperty(QStringLiteral("bridge"), m_bridge);
    ctx->setContextProperty(QStringLiteral("queueModel"), m_bridge->queueModel());
    ctx->setContextProperty(QStringLiteral("fs"), m_fs);

    const QUrl qmlUrl(QStringLiteral("qrc:/qml/Main.qml"));
    m_engine->load(qmlUrl);
    const auto roots = m_engine->rootObjects();
    if (roots.isEmpty()) {
        qCritical().noquote() << "QML failed to load:" << qmlUrl.toString();
        m_exit = true;
        m_exitCode = 1;
        return;
    }
    m_window = qobject_cast<QQuickWindow*>(roots.first());
    if (!m_window) {
        qCritical() << "QML root object is not a QQuickWindow";
        m_exit = true;
        m_exitCode = 1;
        return;
    }
    ui::prepareWindow(m_window);
    m_bridge->attachWindow(m_window);

    QString selectedGpu;
    if (m_gfx.isVulkan() && m_gfx.vulkanIndex >= 0) {
        for (const auto& d : m_gfx.vulkanDevices)
            if (d.index == m_gfx.vulkanIndex) { selectedGpu = QStringLiteral(" · ") + d.name; break; }
    }
    if (m_gfx.isFallback()) selectedGpu += QStringLiteral(" · fallback");
    const ui::BlurResult blur = ui::applyNativeBlur(m_window);
    m_blurMode = blur.mode;
    m_bridge->setGraphicsInfo(m_gfx.apiName + selectedGpu, blur.message);
    qInfo().noquote() << "Blur:" << blur.mode << "(" << blur.message << ")";

    connect(m_window, &QQuickWindow::sceneGraphError, this,
            [this](QQuickWindow::SceneGraphError e, const QString& msg) { onSceneGraphError(int(e), msg); });
    connect(m_window, &QQuickWindow::sceneGraphInitialized, this, [this] { ui::logRuntimeGraphics(m_window); });
    m_window->show();
    ui::enableNativeFrameAnimations(m_window, m_app);
    ui::logWindowDiagnostics(m_window);

    if (!m_openPaths.isEmpty()) m_bridge->queueOpenPaths(m_openPaths);

    m_roundingTimer = new QTimer(this);
    m_roundingTimer->setSingleShot(true);
    m_roundingTimer->setInterval(60);
    connect(m_roundingTimer, &QTimer::timeout, this, &UiApplication::applyRounding);
    connect(m_window, &QWindow::widthChanged, m_roundingTimer, qOverload<>(&QTimer::start));
    connect(m_window, &QWindow::heightChanged, m_roundingTimer, qOverload<>(&QTimer::start));
    applyRounding();

    QTimer::singleShot(300, this, &UiApplication::verifyRuntimeGraphics);

    m_server = new QTcpServer(this);
    connect(m_server, &QTcpServer::newConnection, this, &UiApplication::onNewConnection);
    if (m_server->listen(QHostAddress::LocalHost, 0)) {
        QFile f(paths::uiActivationPath());
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write(QJsonDocument(QJsonObject{{"port", int(m_server->serverPort())}}).toJson(QJsonDocument::Compact));
        } else {
            qDebug() << "Could not write UI activation endpoint";
        }
    } else {
        qWarning().noquote() << "Could not start UI activation server:" << m_server->errorString();
    }

    connect(m_app, &QCoreApplication::aboutToQuit, this, &UiApplication::cleanup);
    if (m_args.smokeTest > 0) {
        qInfo("Smoke test: will exit after %.1f seconds", m_args.smokeTest);
        QTimer::singleShot(int(qMax(0.2, m_args.smokeTest) * 1000), m_app, &QCoreApplication::quit);
    }
}

bool UiApplication::activateExisting(const QStringList& paths) {
    QFile f(paths::uiActivationPath());
    if (!f.open(QIODevice::ReadOnly)) return false;
    QJsonParseError err;
    const auto doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return false;
    const int port = doc.object().value("port").toInt(0);
    if (port <= 0) return false;
#ifdef _WIN32
    AllowSetForegroundWindow(ASFW_ANY);
#endif
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, quint16(port));
    if (!socket.waitForConnected(500)) return false;
    QByteArray message = "raise";
    if (!paths.isEmpty()) {
        QJsonArray arr;
        for (const auto& p : paths) arr.append(p);
        message = QJsonDocument(QJsonObject{{"cmd", "open"}, {"paths", arr}}).toJson(QJsonDocument::Compact);
    }
    socket.write(message + '\n');
    socket.waitForBytesWritten(300);
    socket.flush();
    socket.disconnectFromHost();
    if (socket.state() != QAbstractSocket::UnconnectedState) socket.waitForDisconnected(300);
    return true;
}

void UiApplication::onNewConnection() {
    if (!m_server) return;
    while (m_server->hasPendingConnections()) {
        QTcpSocket* c = m_server->nextPendingConnection();
        if (!c) continue;
        connect(c, &QTcpSocket::readyRead, this, [this, c] { onConnectionData(c); });
        connect(c, &QTcpSocket::disconnected, c, &QObject::deleteLater);
        if (c->bytesAvailable()) onConnectionData(c);
    }
}

void UiApplication::onConnectionData(QTcpSocket* connection) {
    const QString raw = QString::fromUtf8(connection->readAll());
    const auto lines = raw.split('\n');
    for (QString line : lines) {
        line = line.trimmed();
        if (line.isEmpty()) continue;
        QStringList paths;
        if (line.startsWith('{')) {
            const auto doc = QJsonDocument::fromJson(line.toUtf8());
            if (doc.isObject() && doc.object().value("cmd").toString() == QLatin1String("open")) {
                for (const auto& v : doc.object().value("paths").toArray()) {
                    const QString p = v.toVariant().toString();
                    if (!p.trimmed().isEmpty()) paths << p;
                }
            }
        }
        if (!paths.isEmpty() && m_bridge) m_bridge->queueOpenPaths(paths);
        raiseWindow();
    }
    connection->disconnectFromHost();
}

void UiApplication::raiseWindow() {
    if (!m_window) return;
    if (m_window->windowStates() & Qt::WindowMinimized) m_window->showNormal();
    m_window->show();
    m_window->raise();
    m_window->requestActivate();
}

void UiApplication::onSceneGraphError(int error, const QString& message) {
    qCritical().noquote() << "Qt scene graph error (" << error << "):" << message;
    const int nxt = m_gfx.attempt + 1;
    if (nxt < m_gfx.chain.size() && !m_relaunchAttempt) {
        qWarning().noquote() << "Renderer" << m_gfx.backend << "failed; relaunching with" << m_gfx.chain[nxt];
        m_relaunchAttempt = nxt;
        m_app->quit();
        return;
    }
    if (m_bridge)
        m_bridge->setGraphicsInfo(
            QStringLiteral("Ошибка рендера: ") + m_gfx.apiName,
            QStringLiteral("Попробуйте запустить UI с --gfx d3d11 (Windows) или --gfx opengl (Linux)."));
}

void UiApplication::applyRounding() {
    if (!m_window) return;
    ui::applyWindowRounding(m_window, ui::kWindowCornerRadius);
    // KWin stores the blur region as window geometry, so a resize needs a fresh rounded region.
    if (m_blurMode == QLatin1String("kwin-x11")) ui::applyNativeBlur(m_window);
}

void UiApplication::verifyRuntimeGraphics() {
    if (m_window) ui::logRuntimeGraphics(m_window);
}

void UiApplication::cleanup() {
    if (m_cleaned) return;
    m_cleaned = true;
    // QML context properties are nulled while the engine is torn down; those binding warnings are
    // noise, not runtime failures (Python: _QUIET_TEARDOWN).
    qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString&) {});
    if (m_server) {
        m_server->close();
        QFile::remove(paths::uiActivationPath());
    }
    if (m_bridge) m_bridge->shutdown();
    if (m_ipc) m_ipc->stop();
    if (m_lock) {
        m_lock->unlock();
        delete m_lock;
        m_lock = nullptr;
    }
}

int UiApplication::run() {
    return m_app->exec();
}

}  // namespace uni
