// Internal: TagLib helpers shared by tags.cpp and covers.cpp.
#pragma once
#include <QFile>
#include <QString>
#include <taglib/fileref.h>
#include <taglib/tstring.h>

#include <string>

namespace uni::media {

inline TagLib::String toTl(const QString& s) {
    const QByteArray u = s.toUtf8();
    return TagLib::String(std::string(u.constData(), static_cast<size_t>(u.size())), TagLib::String::UTF8);
}
inline QString fromTl(const TagLib::String& s) { return QString::fromUtf8(s.toCString(true)); }

// Opens through FileRef (type by extension, content fallback).  Wide path on Windows.
inline TagLib::FileRef openRef(const QString& path, bool readStyles = true) {
    const auto style = readStyles ? TagLib::AudioProperties::Average : TagLib::AudioProperties::Fast;
#ifdef _WIN32
    return TagLib::FileRef(reinterpret_cast<const wchar_t*>(path.utf16()), false, style);
#else
    const QByteArray n = QFile::encodeName(path);
    return TagLib::FileRef(n.constData(), false, style);
#endif
}

}  // namespace uni::media
