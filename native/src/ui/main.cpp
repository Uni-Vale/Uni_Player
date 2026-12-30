// UI process entry point (port of ui/app.py main()).
#include <QCoreApplication>
#include <QtGlobal>
#include <cstdio>

#include "backend_control.h"
#include "common/argv.h"
#include "common/constants.h"
#include "common/log_setup.h"
#include "common/paths.h"
#include "ui_app.h"

int main(int argc, char** argv) {
    const QStringList rawArgs = uni::commandLineArgs(argc, argv);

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

    if (args.play) {   // no window: the backend does the playing
        QCoreApplication app(argc, argv);     // applicationDirPath() for the backend executable
        const auto [started, message] =
            uni::backendctl::launchBackend(QStringList{"--play", "--"} + uni::resolvePaths(args.paths));
        if (!started) qCritical().noquote() << message;
        return started ? 0 : 1;
    }

    return uni::UiApplication(args).run(argc, argv);
}
