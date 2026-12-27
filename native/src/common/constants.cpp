#include "common/constants.h"

#include <QFileInfo>

namespace uni {

const QSet<QString>& supportedAudioExtensions() {
    static const QSet<QString> s = {
        ".aac", ".aiff", ".ac3", ".amr", ".caf", ".alac", ".ape", ".flac", ".m4a", ".m4b",
        ".mka", ".mp2",  ".mp3", ".mpc", ".ogg", ".oga",  ".opus", ".wav", ".wma", ".wv",
    };
    return s;
}

const QSet<QString>& supportedMediaExtensions() {
    static const QSet<QString> s = [] {
        QSet<QString> r = supportedAudioExtensions();
        for (const char* e : {".3gp", ".asf", ".avi", ".m2ts", ".m4v", ".mkv", ".mov", ".mp4", ".mpeg",
                              ".mpg", ".mts", ".ts", ".vob", ".webm"})
            r.insert(QString::fromLatin1(e));
        return r;
    }();
    return s;
}

bool isSupportedMedia(const QString& path) {
    const QString suffix = QFileInfo(path).suffix();
    if (suffix.isEmpty()) return false;
    return supportedMediaExtensions().contains(QStringLiteral(".") + suffix.toLower());
}

}  // namespace uni
