// Look-ahead limiter (port of uni_audio/limiter.py).  Works on INTERLEAVED float32.
// Algorithm must stay identical: per-sample required gain g=min(1,ceiling/peak) -> sliding minimum over
// the look-ahead window -> two cascaded moving averages (triangular kernel) -> exponential release
// (implemented without a per-sample loop where possible, or with a cheap recursive one) ; audio delayed by `latency()`.
#pragma once
#include <cstdint>
#include <vector>

namespace uni {

class LookaheadLimiter {
public:
    static constexpr double kDefaultCeiling = 0.99;
    static constexpr double kDefaultLookaheadMs = 6.0;
    static constexpr double kDefaultReleaseMs = 150.0;

    LookaheadLimiter(int sampleRate, int channels = 2, double ceiling = kDefaultCeiling,
                     double lookaheadMs = kDefaultLookaheadMs, double releaseMs = kDefaultReleaseMs);
    int latency() const;            // delay in frames
    bool reducing() const;          // true while gain < 1
    void reset();
    // Process `frames` interleaved frames from `in` into `out` (may alias).  Output is delayed by latency() frames;
    // the first latency() frames after reset() are silence.
    void process(const float* in, float* out, int frames);
    // Emit the delayed tail (latency() frames) at end of stream.  Appends to `out` (interleaved).
    void flush(std::vector<float>& out);
    int channels() const { return m_channels; }
    bool primed() const { return m_primed; }
private:
    struct Impl;
    int m_sampleRate, m_channels;
    double m_ceiling, m_lookaheadMs, m_releaseMs;
    std::vector<float> m_state;   // implementation-defined, owned by limiter.cpp
    // --- implementation state (limiter.cpp) ---
    int m_look = 8, m_box1 = 4, m_box2 = 5, m_keep = 7, m_pos = 0;
    double m_a = 0.0, m_env = 0.0, m_sum1 = 0.0, m_sum2 = 0.0;
    bool m_active = false, m_primed = false;
    int64_t m_n = 0;                       // absolute sample counter (sliding-min indices)
    std::vector<float> m_delay;            // keep*channels ring
    std::vector<int64_t> m_dqIdx;          // monotone deque (only values < 1)
    std::vector<double> m_dqVal, m_mRing, m_bRing;
    int m_dqHead = 0, m_dqCount = 0, m_mPos = 0, m_bPos = 0, m_cntM = 0, m_cntB = 0;
    // (implementation may add members; keep the public API above)
};

}  // namespace uni
