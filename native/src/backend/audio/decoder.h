// Streaming audio decoder worker (port of decoder.py) on FFmpeg.  Only the chosen audio stream is demuxed
// (other streams get AVDISCARD_ALL), resampled with swresample to device rate stereo float32 and written to the ring.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "audio/audio_engine.h"
#include "audio/ring_buffer.h"

namespace uni {

// Thread-safe FIFO of EngineEvent (replaces queue.SimpleQueue).
class EventQueue {
public:
    void push(EngineEvent e) {
        std::lock_guard<std::mutex> l(m_m);
        m_q.push_back(std::move(e));
        m_cv.notify_all();
    }
    bool tryPop(EngineEvent& out) {
        std::lock_guard<std::mutex> l(m_m);
        if (m_q.empty()) return false;
        out = std::move(m_q.front());
        m_q.pop_front();
        return true;
    }
    bool waitPop(EngineEvent& out, int timeoutMs) {
        std::unique_lock<std::mutex> l(m_m);
        if (!m_cv.wait_for(l, std::chrono::milliseconds(timeoutMs), [&] { return !m_q.empty(); })) return false;
        out = std::move(m_q.front());
        m_q.pop_front();
        return true;
    }
private:
    std::mutex m_m;
    std::condition_variable m_cv;
    std::deque<EngineEvent> m_q;
};

// Completion latch returned by requestRelease().
struct ReleaseHandle {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    bool wait(double seconds) {
        std::unique_lock<std::mutex> l(m);
        return cv.wait_for(l, std::chrono::duration<double>(seconds), [&] { return done; });
    }
    void signal() { { std::lock_guard<std::mutex> l(m); done = true; } cv.notify_all(); }
};

class DecoderWorker {
public:
    // Events pushed: "loaded"(info) "ready" "eof" "error"(data.message); all carry the token of the load/seek.
    DecoderWorker(AudioRingBuffer& ring, EventQueue& events, int sampleRate);
    ~DecoderWorker();
    void start();                       // starts the thread
    void stop();                        // asks the thread to finish
    void join(int timeoutMs = 2000);

    void requestLoad(const QString& path, int sampleRate, double start = 0.0, int token = 0);
    void requestSeek(double position, int token = 0);
    void requestStop();
    std::shared_ptr<ReleaseHandle> requestRelease();

    QString currentPath() const;
    bool eof() const;

    // Optional replacement of metadata reading (default: uni::readTrackInfo(path, true)).
    void setInfoReader(std::function<TrackInfo(const QString&)> fn);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

}  // namespace uni
