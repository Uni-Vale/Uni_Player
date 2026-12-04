// HTTP radio (port of uni_audio/stream_server.py): /stream (MP3 chunked), / (player page), /status (JSON).
// Encoder thread (libmp3lame via FFmpeg), own LookaheadLimiter, QTcpServer-less: use plain sockets/threads or QTcpServer
// living in its own QThread - implementer's choice, but push() must be lock-light and callable from the audio thread.
#pragma once
#include <QJsonObject>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>

namespace uni {

constexpr int kDefaultStreamPort = 8765;
constexpr double kDefaultStreamVolume = 0.8;

class StreamHub {
public:
    StreamHub(int port = kDefaultStreamPort, double volume = kDefaultStreamVolume, bool allowLan = false,
              int bitrate = 192, std::function<void()> onChange = {});
    ~StreamHub();
    bool running() const;
    int listenerCount() const;
    QJsonObject snapshot() const;          // {running,port,volume,lan,bitrate,listeners,error,url}  (same keys as Python snapshot())
    bool start();
    void stop();
    // port/allowLan/volume/bitrate: pass negative / -1 for "unchanged"; for bools use std::optional-like ints: -1,0,1
    void configure(int port = -1, int allowLan = -1, double volume = -1.0, int bitrate = -1);
    // audio thread entry (copy into bounded queue, no allocation if possible)
    void push(const float* interleavedStereo, int frames, int rate);
    int port() const; double volume() const; bool allowLan() const; int bitrate() const;
    void setTitle(const QString& title);
    void setPlaying(bool playing);
private:
    struct Impl; std::unique_ptr<Impl> d;
};

}  // namespace uni
