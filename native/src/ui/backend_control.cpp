#include "backend_control.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLockFile>
#include <QProcess>
#include <QtDebug>

#include "common/i18n.h"
#include "common/paths.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <cerrno>
#include <sys/types.h>
#endif

namespace uni::backendctl {

namespace {

bool processAlive(qint64 pid) {
    if (pid <= 0) return false;
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) {
        // ERROR_ACCESS_DENIED: the process exists but belongs to another (elevated) session.
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD code = 0;
    const bool ok = GetExitCodeProcess(h, &code) != 0;
    CloseHandle(h);
    return ok && code == STILL_ACTIVE;
#else
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return true;
    return errno == EPERM;
#endif
}

}  // namespace

bool backendRunning() {
    QLockFile lock(paths::backendLockPath());
    qint64 pid = 0;
    QString host, app;
    if (!lock.getLockInfo(&pid, &host, &app)) return false;
    return processAlive(pid);
}

QString backendExecutable() {
#ifdef _WIN32
    const QString name = QStringLiteral("uni_audio_backend.exe");
#else
    const QString name = QStringLiteral("uni_audio_backend");
#endif
    return QDir(QCoreApplication::applicationDirPath()).filePath(name);
}

std::pair<bool, QString> launchBackend(const QStringList& args) {
    const QString exe = backendExecutable();
    if (!QFileInfo::exists(exe))
        return {false, i18n::tr(QStringLiteral("Каталог проекта не найден: {path}"), {{"path", exe}})};
    QProcess proc;
    proc.setProgram(exe);
    proc.setArguments(args);
    proc.setWorkingDirectory(QCoreApplication::applicationDirPath());
#ifdef _WIN32
    // No console window, detached from this process group.
    proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    });
#endif
    qint64 pid = 0;
    if (!proc.startDetached(&pid)) {
        const QString err = proc.errorString();
        qWarning().noquote() << "Could not start backend:" << err;
        return {false, i18n::tr(QStringLiteral("Не удалось запустить backend: {error}"), {{"error", err}})};
    }
    qInfo().noquote() << "Backend autostart requested:" << exe;
    return {true, QString()};
}

}  // namespace uni::backendctl
