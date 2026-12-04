// Logging (port of log_setup.py + security.py + icons/about helpers that are common).
#pragma once
#include <QString>

class QLockFile;

namespace uni {

// Installs a Qt message handler that writes timestamped lines to `logPath` (rotating ~1 MB x 3)
// and, when `verbose`, to stderr.  Use qDebug/qInfo/qWarning everywhere else.
void setupLogging(const QString& name, const QString& logPath, bool verbose);
// Human description of why a QLockFile could not be taken (holder pid / host / app)
QString describeLockFailure(const QLockFile& lock, const QString& path);

namespace security {
QString integrityLevel();     // "low"/"medium"/"high"/"system" or empty (non-Windows)
bool isLowIntegrity();
extern const char* kLowIntegrityHelp;
}

}  // namespace uni
