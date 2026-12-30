// Cover handling (port of uni_audio/covers.py).  TagLib writes embedded pictures (ID3 APIC, FLAC picture, MP4 covr,
// Ogg/Opus METADATA_BLOCK_PICTURE, ASF WM/Picture, APE); QImage for cropping/scaling; overrides stored in
// <configDir>/covers/<sha1>.* ; backup of the original embedded picture <sha1>_orig.* (or marker "no cover").
#pragma once
#include <QByteArray>
#include <QString>
#include <optional>
#include <stdexcept>
#include <vector>

namespace uni::covers {

struct CoverWriteError : std::runtime_error { using std::runtime_error::runtime_error; };
struct CoverResult { QString mode; QString reason; };      // mode: "file" | "player"

// Pictures applied on this PC (newest first); used by the UI's history list.
struct HistoryEntry { QString path; std::vector<double> crop; };
std::vector<HistoryEntry> history();
void remember(const QString& imagePath, const std::vector<double>& crop = {});

// player-side overrides: returns {origin, file} where origin = "custom" | "removed"; nullopt = none
struct Override { QString origin; QString file; };
std::optional<Override> getOverride(const QString& trackPath);
void setCustom(const QString& trackPath, const QString& imagePath, const std::vector<double>& crop = {});
void remove(const QString& trackPath);
void reset(const QString& trackPath);

// original_cover: custom > embedded > folder ("removed" -> nullopt).  Returns bytes + file extension (".jpg"...).
std::optional<std::pair<QByteArray, QString>> originalCover(const QString& trackPath);
QString exportCover(const QString& trackPath, const QString& destination);   // returns written path; throws std::runtime_error (translated message)
QByteArray loadPicture(const QString& imagePath, const std::vector<double>& crop = {});  // throws std::runtime_error(translated)
QByteArray cropImageBytes(const QByteArray& data, const std::vector<double>& crop);
bool writeEmbedded(const QString& path, const QByteArray& data);  // empty data = remove; throws CoverWriteError
bool hasBackup(const QString& trackPath);

CoverResult applySet(const QString& trackPath, const QString& imagePath, const std::vector<double>& crop = {});
CoverResult applyRemove(const QString& trackPath);
CoverResult applyReset(const QString& trackPath);

}  // namespace uni::covers
