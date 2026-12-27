// Audio engine (port of uni_audio/audio_engine.py + decoder.py + ring_buffer.py + output_devices.py).
// FFmpeg (libavformat/libavcodec/libswresample) decodes on a worker thread into a pre-allocated float32 ring buffer
// (2.2 s); PortAudio's realtime callback reads the ring, does varispeed (linear interpolation), pause/seek gate fade,
// level meter, volume, DspChain, limiter, stream tap.  Same behaviours/constants as the Python version.
#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVariant>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>

#include "../media/metadata.h"

namespace uni {

class AudioRingBuffer;

struct EngineEvent {
    // kind: "loaded" (info != null) | "ready" | "ended" | "error" | "device" | "output_lost" | "device_error"
    QString kind;
    QJsonObject data;                  // for "device": {name,hostapi,sample_rate,channels,index}; "error"/"device_error"/"output_lost": {"message": "..."}
    std::shared_ptr<TrackInfo> info;   // for "loaded"
    int token = 0;
};

// Snapshot returned by releaseFile()/restoreFile(): (path, position seconds, wasPlaying)
struct FileSnapshot { QString path; double position = 0.0; bool playing = false; };

// Called from the audio thread AFTER effects+gate but BEFORE device volume: interleaved stereo float32 at `rate`.
using TapFn = std::function<void(const float* interleaved, int frames, int rate)>;

class AudioEngine {
public:
    AudioEngine(double speed, double volume, const QJsonObject& reverb, const QJsonObject& echo, double fadeMs);
    ~AudioEngine();

    void start();                      // starts decoder thread + device watcher thread + opens output
    void close();

    // control (thread-safe; called from the backend main thread)
    void load(const QString& path, bool autoplay = true, double start = 0.0);
    void unload();
    void play();
    void pause();
    void toggle();
    void stop();                       // fade out, then rewind to 0 (deferred seek in poll())
    void seek(double position);
    std::optional<FileSnapshot> releaseFile();     // fade out + close decoder handle (blocks until released, bounded)
    void restoreFile(const FileSnapshot& snap);    // reopen at same position/state
    void setSpeed(double v);
    void setVolume(double v);
    void setFadeMs(double v);
    int fadeMs() const;
    void setEffects(const QJsonObject& reverb, const QJsonObject& echo);
    void setTail(bool enabled);        // fx_tail
    void setFxCarry(bool enabled);     // fx_carry
    void setFxSmooth(bool enabled);    // fx_smooth
    void setOutputMode(bool autoSelect, const QString& key);
    void setTap(TapFn tap);
    void invalidateOutputChoices();    // "refresh_outputs" command

    // state
    QJsonObject snapshotTransport() const;   // {status,position,duration,speed,volume,buffering,buffer_seconds,buffer_capacity,device|null,underruns,xruns,desired_play}
    QJsonArray outputChoices();               // [{key,name,api}]   (cached 2 s)
    double level() const;                     // 0..1 cover-pulse meter
    QString outputLost() const;               // non-empty when manual device vanished
    QString currentPath() const;

    // Drain events produced by decoder/device threads (call from backend main thread every ~50 ms).
    // Handles state transitions (loaded/ready/ended/...) and returns events to the controller.
    std::vector<EngineEvent> poll();

    // ---- test hooks (no audio device needed) [added by agent B] ----
    AudioRingBuffer& testRing();
    void testPrepare(int sampleRate, bool desiredPlay = true);   // ready, not buffering, gate=1 (if desiredPlay)
    void testSetDesired(bool desired);
    void testCallback(float* interleavedStereo, int frames);     // exactly what the PortAudio callback does
    double testGate() const;
    double testPhase() const;
    bool testStopPending() const;
    double testBasePosition() const;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

}  // namespace uni
