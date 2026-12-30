// Start the backend process from the UI without blocking the GUI (port of ui/backend_control.py).
#pragma once
#include <QStringList>
#include <QString>
#include <utility>

namespace uni::backendctl {

// True when a live backend holds its lock file (stale locks of crashed processes are ignored).
bool backendRunning();
// Path of uni_audio_backend[.exe] next to the UI executable.
QString backendExecutable();
// Starts the backend detached.  Returns {started, errorMessage (translated, empty on success)}.
std::pair<bool, QString> launchBackend(const QStringList& args = {});

}  // namespace uni::backendctl
