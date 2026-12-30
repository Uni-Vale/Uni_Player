// UI process application object (port of ui/app.py).
#include "ui_app.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QTimer>
#include <QVariant>
#include <uniwindow/app.h>

#include "bridge.h"
#include "common/constants.h"
#include "common/icons.h"
#include "common/log_setup.h"
#include "common/paths.h"
#include "file_dialogs.h"
#include "ipc_client.h"
#include "shell.h"

#ifdef _WIN32
#include "backend/winshell.h"
#endif

namespace uni {

namespace {
const QStringList kGfxChoices = {"auto", "vulkan", "d3d11", "d3d12", "opengl", "software"};
}

bool parseUiArgs(const QStringList& argv, UiArgs& out, QString& error, bool& exitNow) {
    exitNow = false;
    out = UiArgs{};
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
        } else if (name == QLatin1String("--play")) {
            out.play = true;
        } else if (name == QLatin1String("--open-playlist")) {
            out.openPlaylist = true;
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
                "                    [--no-autostart] [--open-playlist] [--smoke-test SECONDS] [--play] [paths ...]");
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

int UiApplication::run(int& argc, char** argv) {
    AppOptions options;
    options.title = kAppName;
    options.appId = QStringLiteral("uni-audio");
    options.subtitle = QStringLiteral("lightweight player");
    options.icon = QStringLiteral("wave");
    options.size = {1180, 760};
    options.minSize = {980, 650};
    options.gfx = m_args.gfx;
    options.singleInstance = true;
    options.configDir = paths::uiConfigDir();
    App app(argc, argv, options);
#ifdef _WIN32
    winshell::setProcessAppId();   // after uni::App: it sets its own AppUserModelID
#endif
    QGuiApplication::setApplicationDisplayName(kAppName);
    QCoreApplication::setApplicationVersion(kAppVersion);
    const QString iconPath = icons::appIconPath();
    if (!iconPath.isEmpty() && QFile::exists(iconPath)) QGuiApplication::setWindowIcon(QIcon(iconPath));

    // A second start hands its files to the running window before it opens any IPC connection or
    // starts a backend.
    const QStringList openPaths = resolvePaths(m_args.paths);
    if (!app.claimInstance(openPaths)) return 0;

    const QString level = security::integrityLevel();
    qInfo().noquote() << "Process integrity level:" << level;
    if (level == QLatin1String("low")) qWarning().noquote() << security::kLowIntegrityHelp;

    UiIpcClient ipc;
    ipc.start();
    UiBridge bridge(&ipc, !m_args.noAutostart);
    QObject::connect(&bridge, &UiBridge::quitRequested, &bridge, [&app] { app.quit(); });

    FileDialogs dialogs(app, bridge, m_args.openPlaylist);
    TitleBar titleBar(app, bridge, dialogs);
    ViewSync viewSync(app, bridge);
    addWindowOptions(app);

    app.setContent(QStringLiteral("qrc:/qml/Main.qml"),
                   {{QStringLiteral("bridge"), &bridge},
                    {QStringLiteral("queueModel"), bridge.queueModel()},
                    {QStringLiteral("dialogs"), &dialogs}},
                   true);
    app.setSettingsContent(QStringLiteral("qrc:/qml/SettingsContent.qml"), 430, {}, true);
    app.onDrop([&bridge](const QStringList& dropped) {
        bridge.openPaths(QVariantList(dropped.begin(), dropped.end()));
    });
    app.onOpen([&bridge](const QStringList& received) { bridge.queueOpenPaths(received); });
    app.onReady([&bridge](const QVariantMap& info) {
        QString graphics = info.value("api").toString();
        if (info.value("fallback").toBool()) graphics += QStringLiteral(" · fallback");
        bridge.setGraphicsInfo(graphics, info.value("blur").toString());
    });
    // QML context properties are nulled while the engine is torn down; those binding warnings are
    // noise, not runtime failures (Python: _QUIET_TEARDOWN).
    const auto quiet = [] {
        qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString&) {});
    };
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, &bridge, quiet);

    if (m_args.smokeTest > 0) {
        qInfo("Smoke test: will exit after %.1f seconds", m_args.smokeTest);
        QTimer::singleShot(int(qMax(0.2, m_args.smokeTest) * 1000), &bridge, [&app] { app.quit(); });
    }

    const int code = app.run(true, openPaths);
    quiet();
    bridge.shutdown();
    ipc.stop();
    return code;
}

}  // namespace uni
