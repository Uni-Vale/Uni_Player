// UI process application object (port of ui/app.py UiApplication).
//
// The window itself (frameless shell, background styles, settings panel, file dialogs, single
// instance, renderer selection) comes from Uni_GUI (uni::App); this puts the player page into it
// and connects it to the audio backend over IPC.  Closing the window only ends the UI process.
#pragma once
#include <QString>
#include <QStringList>

namespace uni {

struct UiArgs {
    QString gfx = QStringLiteral("auto");
    bool verbose = false;
    bool noAutostart = false;
    bool openPlaylist = false;   // --open-playlist: start with the playlist drawer open
    bool play = false;           // --play: play in the background, without a window
    double smokeTest = 0.0;   // --smoke-test SECONDS (diagnostics)
    QStringList paths;
};

// Parses argv[1:]. Returns false (message in `error`) on invalid options; `exitNow` for --help/--version.
bool parseUiArgs(const QStringList& argv, UiArgs& out, QString& error, bool& exitNow);

class UiApplication {
public:
    explicit UiApplication(const UiArgs& args) : m_args(args) {}
    // argc / argv of main(); returns the process exit code.
    int run(int& argc, char** argv);

private:
    UiArgs m_args;
};

QStringList resolvePaths(const QStringList& raw);

}  // namespace uni
