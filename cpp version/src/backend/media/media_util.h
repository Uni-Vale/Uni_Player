// Internal helpers shared by the media translation units (not part of the public contract).
#pragma once
#include <QByteArray>
#include <QImage>
#include <QString>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace uni::media {

// Path -> encoding expected by FFmpeg (UTF-8 on Windows, filesystem encoding elsewhere).
std::string ffPath(const QString& path);
std::filesystem::path fsPath(const QString& path);
QString fromFs(const std::filesystem::path& p);
QString avErrorText(int err);
// Port of decoder._friendly_error for FFmpeg open failures.
QString friendlyOpenError(int averr, const QString& path);
QString baseName(const QString& path);   // splits on both separators

struct FormatCtx {
    AVFormatContext* ctx = nullptr;
    FormatCtx() = default;
    FormatCtx(const FormatCtx&) = delete;
    FormatCtx& operator=(const FormatCtx&) = delete;
    ~FormatCtx() { if (ctx) avformat_close_input(&ctx); }
    // returns 0 or AVERROR
    int open(const QString& path);
};

// Raw bytes of the first attached_pic stream (packet data), nullopt when there is none.
std::optional<QByteArray> readAttachedPicture(const QString& path);
bool isAttachedPic(const AVStream* st);

// Image loading with Qt (JPEG/PNG/...); autoTransform = apply EXIF orientation.  Null image on failure.
QImage loadImage(const QByteArray& data, bool autoTransform, QString* format = nullptr);
QImage loadImageFile(const QString& path, bool autoTransform);
// "jpeg"/"png"/... -> ".jpg"/".png"/...; empty when unknown.
QString extForFormat(const QString& fmt);
QString guessExt(const QByteArray& data);   // ".jpg" when unknown

const QStringList& folderCoverNames();

}  // namespace uni::media
