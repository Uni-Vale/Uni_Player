// UI process entry point (port of ui/app.py main()).
#include <QCoreApplication>
#include <QtGlobal>
#include <cstdio>

#include "common/constants.h"
#include "common/log_setup.h"
#include "common/paths.h"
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

    return uni::UiApplication(args).run(argc, argv);
}
