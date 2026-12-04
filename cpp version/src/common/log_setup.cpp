#include "common/log_setup.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QMutex>
#include <QThread>
#include <cstdio>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace uni {

namespace {

constexpr qint64 kMaxLogBytes = 2 * 1024 * 1024;
constexpr int kBackups = 3;

struct LogState {
    QMutex mutex;
    QString name;
    QString path;
    bool verbose = false;
    QFile file;
};

LogState& state() {
    static LogState* s = new LogState;  // intentionally leaked: handler may run during shutdown
    return *s;
}

void rotate(LogState& s) {
    s.file.close();
    QFile::remove(QStringLiteral("%1.%2").arg(s.path).arg(kBackups));
    for (int i = kBackups - 1; i >= 1; --i)
        QFile::rename(QStringLiteral("%1.%2").arg(s.path).arg(i), QStringLiteral("%1.%2").arg(s.path).arg(i + 1));
    QFile::rename(s.path, QStringLiteral("%1.1").arg(s.path));
    s.file.setFileName(s.path);
    s.file.open(QIODevice::WriteOnly | QIODevice::Append);
}

void handler(QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
    LogState& s = state();
    const char* level = "INFO";
    switch (type) {
        case QtDebugMsg: level = "DEBUG"; break;
        case QtInfoMsg: level = "INFO"; break;
        case QtWarningMsg: level = "WARNING"; break;
        case QtCriticalMsg: level = "ERROR"; break;
        case QtFatalMsg: level = "CRITICAL"; break;
    }
    if (type == QtDebugMsg && !s.verbose) return;
    QString thread = (QCoreApplication::instance() && QThread::currentThread() == QCoreApplication::instance()->thread()) ? QStringLiteral("MainThread") : QThread::currentThread()->objectName();
    if (thread.isEmpty()) thread = QStringLiteral("Thread-%1").arg(reinterpret_cast<quintptr>(QThread::currentThreadId()) & 0xffff);
    QString category = (ctx.category && QLatin1String(ctx.category) != QLatin1String("default"))
                           ? QString::fromLatin1(ctx.category)
                           : s.name;
    const QString line = QStringLiteral("%1 %2 [%3] %4: %5\n")
                             .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                                  QString::fromLatin1(level).leftJustified(8), thread, category, msg);
    const QByteArray bytes = line.toUtf8();
    QMutexLocker lock(&s.mutex);
    if (s.file.isOpen()) {
        s.file.write(bytes);
        s.file.flush();
        if (s.file.size() > kMaxLogBytes) rotate(s);
    }
#ifdef _WIN32
    // GUI-subsystem processes have no stderr; only write when a valid handle exists.
    if (s.verbose && GetStdHandle(STD_ERROR_HANDLE) != nullptr && GetStdHandle(STD_ERROR_HANDLE) != INVALID_HANDLE_VALUE)
        std::fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stderr);
#else
    // Python logged to stderr always; keep it for verbose runs and for warnings/errors.
    if (s.verbose || type >= QtWarningMsg) std::fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stderr);
#endif
    if (type == QtFatalMsg) {
        if (s.file.isOpen()) s.file.flush();
        std::abort();
    }
}

}  // namespace

void setupLogging(const QString& name, const QString& logPath, bool verbose) {
    LogState& s = state();
    {
        QMutexLocker lock(&s.mutex);
        s.name = name;
        s.path = logPath;
        s.verbose = verbose;
        if (s.file.isOpen()) s.file.close();
        QDir().mkpath(QFileInfo(logPath).absolutePath());
        s.file.setFileName(logPath);
        // Logging must never prevent the player from starting: a failed open just disables the file.
        s.file.open(QIODevice::WriteOnly | QIODevice::Append);
    }
    qInstallMessageHandler(handler);
}

QString describeLockFailure(const QLockFile& lock, const QString& path) {
    const auto error = lock.error();
    if (error == QLockFile::PermissionError) {
        return QString::fromUtf8(
                   "Нет прав на создание %1. Обычно папка создана при запуске от имени администратора. "
                   "Запустите scripts/doctor.py для диагностики.")
            .arg(path);
    }
    if (error == QLockFile::UnknownError)
        return QString::fromUtf8("Не удалось создать %1 (неизвестная ошибка файловой системы)").arg(path);
    qint64 pid = 0;
    QString host, app;
    if (lock.getLockInfo(&pid, &host, &app))
        return QString::fromUtf8("%1 занят процессом pid=%2 (%3) на %4; возможно, он запущен от администратора")
            .arg(path).arg(pid).arg(app, host);
    return QString::fromUtf8("%1 занят другим экземпляром").arg(path);
}

namespace security {

const char* kLowIntegrityHelp =
    "Программа запущена с НИЗКИМ уровнем целостности (песочница), поэтому Windows не даёт ей "
    "писать в папки профиля. Запустите её двойным щелчком по start_uni_audio.bat в Проводнике "
    "или из обычного окна, открытого через Пуск.";

QString integrityLevel() {
#ifdef _WIN32
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    QString result;
    DWORD size = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
    if (size > 0) {
        QByteArray buf(static_cast<int>(size), 0);
        if (GetTokenInformation(token, TokenIntegrityLevel, buf.data(), size, &size)) {
            auto* label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
            PSID sid = label->Label.Sid;
            const UCHAR* count = GetSidSubAuthorityCount(sid);
            if (count && *count > 0) {
                const DWORD rid = *GetSidSubAuthority(sid, static_cast<DWORD>(*count - 1));
                if (rid < 0x2000) result = QStringLiteral("low");
                else if (rid < 0x3000) result = QStringLiteral("medium");
                else if (rid < 0x4000) result = QStringLiteral("high");
                else result = QStringLiteral("system");
            }
        }
    }
    CloseHandle(token);
    return result;
#else
    return {};
#endif
}

bool isLowIntegrity() { return integrityLevel() == QLatin1String("low"); }

}  // namespace security

}  // namespace uni
