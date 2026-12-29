#include "fs_browser.h"

namespace uni::fsutil {

namespace {
#ifdef _WIN32
constexpr bool kIsNt = true;
#else
constexpr bool kIsNt = false;
#endif

bool isSep(QChar c) { return c == '/' || (kIsNt && c == '\\'); }
}  // namespace

QStringList audioExts() {
    return {"aac", "aif", "aiff", "ape", "flac", "m4a", "mkv", "mov", "mp3", "mp4",
            "ogg", "opus", "wav", "webm", "wma"};
}

QStringList imageExts() { return {"bmp", "gif", "jpeg", "jpg", "png", "webp"}; }

QString pyDirname(const QString& path) {
    QString drive;
    QString rest = path;
    if (kIsNt && path.size() >= 2 && path[1] == ':') {
        drive = path.left(2);
        rest = path.mid(2);
    }
    qsizetype i = 0;
    for (qsizetype k = rest.size() - 1; k >= 0; --k) {
        if (isSep(rest[k])) { i = k + 1; break; }
    }
    QString head = rest.left(i);
    bool allSep = !head.isEmpty();
    for (QChar c : head) if (!isSep(c)) { allSep = false; break; }
    if (!head.isEmpty() && !allSep) {
        while (!head.isEmpty() && isSep(head.back())) head.chop(1);
    }
    return drive + head;
}

}  // namespace uni::fsutil
