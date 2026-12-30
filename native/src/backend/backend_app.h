// Backend process: lock, controller, IPC server, tray, media keys, 50 ms pump (port of uni_audio/backend/app.py).
#pragma once
#include <QStringList>
#include <QString>
#include <memory>

namespace uni {

struct BackendOptions {
    bool enableTray = true;
    bool verbose = false;
    bool enableMediaKeys = true;
    bool play = false;          // --play (implied by paths): start playing right away
    QStringList paths;          // files / folders to play, absolute
};

// Parses argv (--no-tray --verbose --no-media-keys --play --version --help [paths]); returns false (and fills exitCode) when the
// process should exit immediately.
bool parseBackendArgs(int argc, char** argv, BackendOptions& out, int& exitCode);
// Complete process entry (used by main.cpp): logging, lock, QApplication, event loop, cleanup.  Returns exit code.
int runBackend(int argc, char** argv, const BackendOptions& options);

}  // namespace uni
