// Shared constants (port of uni_audio/constants.py).  Header-only.
#pragma once
#include <QSet>
#include <QString>
#include <QStringList>

namespace uni {

inline const QString kAppName = QStringLiteral("UNI Audio");
inline const QString kAppId = QStringLiteral("uni_audio");
inline const QString kAppVersion = QStringLiteral("1.0.0");  // see uni_audio/__init__.py for the Python value
constexpr int kProtocolVersion = 1;

// Lower-case extensions WITH leading dot.
const QSet<QString>& supportedAudioExtensions();   // .aac .aiff ... .wv
const QSet<QString>& supportedMediaExtensions();   // audio + video containers (.mp4 .mkv ...)
bool isSupportedMedia(const QString& path);        // by suffix, case-insensitive

constexpr int kMaxQueueItems = 5000;
constexpr int kMaxPathLength = 32767;
constexpr double kMaxSpeed = 4.0;
constexpr double kMinSpeed = 0.25;
constexpr double kDefaultSpeed = 1.0;
constexpr double kDefaultVolume = 0.8;
constexpr int kDefaultFadeMs = 180;
constexpr int kMaxFadeMs = 1500;

// playback status strings
inline const QString kStatusIdle = QStringLiteral("idle");
inline const QString kStatusLoading = QStringLiteral("loading");
inline const QString kStatusPlaying = QStringLiteral("playing");
inline const QString kStatusPaused = QStringLiteral("paused");
inline const QString kStatusEnded = QStringLiteral("ended");
inline const QString kStatusError = QStringLiteral("error");

}  // namespace uni
