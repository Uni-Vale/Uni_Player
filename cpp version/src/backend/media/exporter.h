// Offline render with speed/reverb/echo + limiter to MP3/FLAC/WAV, embeds cover (port of uni_audio/exporter.py).
// FFmpeg decode + swresample + encode (libmp3lame / flac / pcm_s16le).
#pragma once
#include <QJsonObject>
#include <QString>
#include <atomic>
#include <functional>
#include <stdexcept>

namespace uni::exporter {

struct ExportCancelled : std::runtime_error { ExportCancelled() : std::runtime_error("cancelled") {} };
bool isSupportedFormat(const QString& suffixWithDot);          // .mp3 .flac .wav
QString suggestedSuffix(double speed, const QJsonObject& reverb, const QJsonObject& echo);
// Throws ExportCancelled / std::runtime_error (translated text).  Returns destination path.
QString exportAudio(const QString& source, const QString& destination, double speed, const QJsonObject& reverb,
                    const QJsonObject& echo, const QString& titleSuffix = {}, bool embedCover = true,
                    std::function<void(double)> progress = {}, const std::atomic<bool>* cancel = nullptr);

}  // namespace uni::exporter
