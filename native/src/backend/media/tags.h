// Editable tags + safe rename (port of uni_audio/tags.py, TagLib instead of mutagen).
#pragma once
#include <QJsonObject>
#include <QString>
#include <optional>
#include <stdexcept>

namespace uni::tags {

struct TagWriteError : std::runtime_error { using std::runtime_error::runtime_error; };
QString sanitizeStem(const QString& name);
QJsonObject readEditable(const QString& path);      // {title,artist,album,tags_supported}
// nullopt = leave unchanged
void writeTags(const QString& path, std::optional<QString> title, std::optional<QString> artist, std::optional<QString> album);
QString renameFile(const QString& path, const QString& newStem);   // returns new path; throws std::runtime_error

}  // namespace uni::tags
