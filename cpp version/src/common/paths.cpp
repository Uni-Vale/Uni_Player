#include "common/paths.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QMutex>
#include <QSet>
#include <QStandardPaths>
#include <QtGlobal>

#include "common/constants.h"
#include "common/log_setup.h"

namespace uni::paths {

namespace {

QString envPath(const char* name) {
    const QString v = qEnvironmentVariable(name);
    return v;  // empty == unset
}

bool writable(const QString& path) {
    QDir dir;
    if (!dir.mkpath(path)) return false;
    const QString probe = QDir(path).filePath(QStringLiteral(".write-test-%1").arg(QCoreApplication::applicationPid()));
    QFile f(probe);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.close();
    return QFile::remove(probe);
}

void warnFallback(const QString& original, const QString& used) {
    static QMutex mutex;
    static QSet<QString> warned;
    const QString key = original + QStringLiteral("->") + used;
    {
        QMutexLocker lock(&mutex);
        if (warned.contains(key)) return;
        warned.insert(key);
    }
    qWarning().noquote() << original << "is not writable for this process; using" << used << "instead";
    if (security::isLowIntegrity()) qWarning().noquote() << QString::fromUtf8(security::kLowIntegrityHelp);
}

void warnUnwritable(const QString& purpose, const QStringList& tried, const QString& used) {
    static QMutex mutex;
    static QSet<QString> warned;
    const QString key = purpose + QStringLiteral("|") + used;
    {
        QMutexLocker lock(&mutex);
        if (warned.contains(key)) return;
        warned.insert(key);
    }
    qWarning().noquote() << QStringLiteral("No writable %1 directory (tried %2); using %3 anyway")
                                .arg(purpose, tried.join(QStringLiteral(", ")), used);
    if (security::isLowIntegrity()) qWarning().noquote() << QString::fromUtf8(security::kLowIntegrityHelp);
}

QString ensure(const QString& path, const QString& purpose) {
    if (writable(path)) return QDir::cleanPath(path);
    const QStringList candidates = {
        QDir::homePath() + QStringLiteral("/.uni_audio/") + purpose,
        QDir::tempPath() + QStringLiteral("/") + kAppId + QStringLiteral("/") + purpose,
    };
    for (const QString& c : candidates) {
        if (writable(c)) {
            warnFallback(path, c);
            return QDir::cleanPath(c);
        }
    }
    // Nothing is writable (typical for a process confined by a sandbox, or when the directory was
    // created by an elevated run of the program).  Returning the bare path used to make QLockFile
    // fail with an obscure "unexpected locking error"; at least create it and say what happened.
    const QString last = QDir::cleanPath(candidates.last());
    QDir().mkpath(last);
    QStringList tried{path};
    tried += candidates;
    warnUnwritable(purpose, tried, last);
    return last;
}

#ifndef _WIN32
QString appIdDashed() { return QString(kAppId).replace(u'_', u'-'); }
#endif

#ifdef _WIN32
QString winRoaming() {
    const QString v = envPath("APPDATA");
    return v.isEmpty() ? QDir::homePath() + QStringLiteral("/AppData/Roaming") : v;
}
QString winLocal() {
    const QString v = envPath("LOCALAPPDATA");
    return v.isEmpty() ? QDir::homePath() + QStringLiteral("/AppData/Local") : v;
}
#endif
#ifndef _WIN32
QString xdg(const char* env, const QString& homeRel) {
    const QString v = envPath(env);
    return v.isEmpty() ? QDir::homePath() + QStringLiteral("/") + homeRel : v;
}
#endif

}  // namespace

QString configDir() {
    const QString o = envPath("UNI_AUDIO_CONFIG_DIR");
    if (!o.isEmpty()) return ensure(o, QStringLiteral("config"));
#ifdef _WIN32
    return ensure(winRoaming() + QStringLiteral("/") + kAppName, QStringLiteral("config"));
#else
    return ensure(xdg("XDG_CONFIG_HOME", QStringLiteral(".config")) + QStringLiteral("/") + appIdDashed(),
                  QStringLiteral("config"));
#endif
}

QString stateDir() {
    const QString o = envPath("UNI_AUDIO_STATE_DIR");
    if (!o.isEmpty()) return ensure(o, QStringLiteral("state"));
#ifdef _WIN32
    return ensure(winLocal() + QStringLiteral("/") + kAppName, QStringLiteral("state"));
#else
    return ensure(xdg("XDG_STATE_HOME", QStringLiteral(".local/state")) + QStringLiteral("/") + appIdDashed(),
                  QStringLiteral("state"));
#endif
}

QString cacheDir() {
    const QString o = envPath("UNI_AUDIO_CACHE_DIR");
    if (!o.isEmpty()) return ensure(o, QStringLiteral("cache"));
#ifdef _WIN32
    return ensure(winLocal() + QStringLiteral("/") + kAppName + QStringLiteral("/Cache"), QStringLiteral("cache"));
#else
    return ensure(xdg("XDG_CACHE_HOME", QStringLiteral(".cache")) + QStringLiteral("/") + appIdDashed(),
                  QStringLiteral("cache"));
#endif
}

QString logDir() { return ensure(stateDir() + QStringLiteral("/logs"), QStringLiteral("state")); }
QString settingsPath() { return configDir() + QStringLiteral("/settings.json"); }
QString backendLogPath() { return logDir() + QStringLiteral("/backend.log"); }
QString uiLogPath() { return logDir() + QStringLiteral("/ui.log"); }
QString backendLockPath() { return stateDir() + QStringLiteral("/backend.lock"); }
QString uiLockPath() { return stateDir() + QStringLiteral("/ui.lock"); }
QString uiActivationPath() { return stateDir() + QStringLiteral("/ui_activation.json"); }

QString ipcName() {
    const QString o = envPath("UNI_AUDIO_IPC");
    if (!o.isEmpty()) return o;
    QString user = qEnvironmentVariable("USERNAME");
    if (user.isEmpty()) user = qEnvironmentVariable("USER");
    const QByteArray seed = (user + QLatin1Char('|') + QDir::homePath()).toUtf8();
    const QByteArray h = QCryptographicHash::hash(seed, QCryptographicHash::Sha1).toHex().left(12);
    return kAppId + QStringLiteral("_player_") + QString::fromLatin1(h);
}

}  // namespace uni::paths
