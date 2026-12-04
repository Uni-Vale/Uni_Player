// UI process entry point (port of ui/app.py main()).
//
// Order matters: logging, then the graphics bootstrap *before* QGuiApplication (the RHI backend
// is read from the environment during Qt initialisation), then the QML application.
#include <QGuiApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QtGlobal>
#include <cstdio>

#include "common/constants.h"
#include "common/log_setup.h"
#include "common/paths.h"
#include "graphics.h"
#include "ui_app.h"

int main(int argc, char** argv) {
    QStringList rawArgs;
    for (int i = 1; i < argc; ++i) rawArgs << QString::fromLocal8Bit(argv[i]);

    uni::UiArgs args;
    QString error;
    bool exitNow = false;
    if (!uni::parseUiArgs(rawArgs, args, error, exitNow)) {
        std::fprintf(stderr, "uni_audio_ui: error: %s\n", error.toLocal8Bit().constData());
        return 2;
    }
    if (exitNow) {
        std::printf("%s\n", error.toLocal8Bit().constData());
        return 0;
    }

    uni::setupLogging(QStringLiteral("uni_audio.ui"), uni::paths::uiLogPath(), args.verbose);
    qInfo().noquote() << "Starting" << uni::kAppName << "UI" << uni::kAppVersion << "| pid"
                      << QCoreApplication::applicationPid();

    const uni::ui::GraphicsSelection gfx = uni::ui::configureGraphics(args.gfx);

    QGuiApplication app(argc, argv);
    int code = 0;
    int relaunch = 0;
    {
        uni::UiApplication ui(&app, args, gfx);
        if (ui.shouldExit()) return ui.exitCode();
        code = ui.run();
        relaunch = ui.relaunchAttempt();
    }  // cleanup() releases the lock before the next candidate starts
    if (relaunch) {
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("UNI_AUDIO_GFX_ATTEMPT"), QString::number(relaunch));
        p.setProgram(QCoreApplication::applicationFilePath());
        p.setArguments(args.rawArgs);
        p.setProcessEnvironment(env);
        if (!p.startDetached()) qCritical() << "Could not relaunch the UI with the next renderer";
    }
    return code;
}
