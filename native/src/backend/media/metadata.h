// Track metadata + cover extraction (port of uni_audio/metadata.py).  FFmpeg for tags/duration/attached_pic,
// QImage for rounding/scaling (COVER_SIZE 512, radius ratio 0.055, PNG with alpha -> data URL).
#pragma once
#include <QImage>
#include <QJsonObject>
#include <QString>

namespace uni {

constexpr int kCoverSize = 512;
constexpr double kCoverRadiusRatio = 0.055;

struct TrackInfo {
    QString path, title, artist, album;
    double duration = 0.0;
    int sampleRate = 0, channels = 0;
    QString codec, container;
    int bitRate = 0;
    QString coverDataUrl;       // "data:image/png;base64,..." or empty
    QString coverOrigin;        // custom | embedded | folder | removed | ""
    bool coverRestorable = false;
    // same keys as TrackInfo.to_dict() (incl. "cover" = coverDataUrl or null)
    QJsonObject toJson() const;
};

QImage roundCover(const QImage& image);                     // port of round_cover
QString imageToDataUrl(const QImage& image);                // PNG data URL ("" on failure)
QString placeholderCoverDataUrl();
// Never throws for unreadable media: returns a TrackInfo with title=file stem; throws std::runtime_error only when the
// file cannot be opened at all (message already friendly/translated like the Python version).
TrackInfo readTrackInfo(const QString& path, bool wantCover = true);

}  // namespace uni
