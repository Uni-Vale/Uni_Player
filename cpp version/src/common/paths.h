// Directories / lock files / IPC endpoint (port of uni_audio/paths.py).
// All functions create the directory when needed, fall back to ~/.uni_audio when the
// preferred location is not writable, and honour UNI_AUDIO_CONFIG_DIR / _STATE_DIR / _CACHE_DIR.
#pragma once
#include <QString>

namespace uni::paths {

QString configDir();      // Win: %APPDATA%/UNI Audio ; Linux: $XDG_CONFIG_HOME/uni-audio
QString stateDir();       // Win: %LOCALAPPDATA%/UNI Audio ; Linux: $XDG_STATE_HOME/uni-audio
QString cacheDir();
QString logDir();         // <stateDir>/logs
QString settingsPath();   // <configDir>/settings.json
QString backendLogPath();
QString uiLogPath();
QString backendLockPath();  // QLockFile target
QString uiLockPath();
QString uiActivationPath(); // file that publishes the loopback TCP port of the running UI

// Name for QLocalServer/QLocalSocket (named pipe on Windows, unix socket on Linux).
// Per-user unique; UNI_AUDIO_IPC overrides it (isolation of a second instance).
QString ipcName();

}  // namespace uni::paths
