// Look-ahead peak limiter (port of uni_audio/limiter.py), streaming form of the same maths:
// need=min(1,ceil/peak) -> trailing min over `look` samples -> two cascaded trailing means (box1, box2, box1+box2-1==look)
// -> release envelope e[n]=max(r[n], a*e[n-1]) -> gain=1-e, applied to the audio delayed by look-1 frames.
#include "audio/limiter.h"

#include <algorithm>
#include <cmath>

namespace uni {

LookaheadLimiter::LookaheadLimiter(int sampleRate, int channels, double ceiling, double lookaheadMs, double releaseMs)
    : m_sampleRate(sampleRate), m_channels(channels), m_ceiling(ceiling), m_lookaheadMs(lookaheadMs),
      m_releaseMs(releaseMs) {
    m_look = std::max(8, static_cast<int>(std::llround(sampleRate * lookaheadMs / 1000.0)));
    m_box1 = (m_look + 1) / 2;
    m_box2 = m_look + 1 - m_box1;
    m_keep = m_look - 1;
    m_a = std::exp(-1.0 / std::max(1.0, releaseMs * 1e-3 * sampleRate));
    m_delay.assign(static_cast<size_t>(m_keep) * m_channels, 0.0f);
    m_dqIdx.assign(m_look + 1, 0);
    m_dqVal.assign(m_look + 1, 1.0);
    m_mRing.assign(m_box1 - 1, 1.0);
    m_bRing.assign(m_box2 - 1, 1.0);
    reset();
}

int LookaheadLimiter::latency() const { return m_look - 1; }
bool LookaheadLimiter::reducing() const { return m_active; }

void LookaheadLimiter::reset() {
    std::fill(m_delay.begin(), m_delay.end(), 0.0f);
    m_pos = 0;
    m_dqHead = m_dqCount = 0;
    std::fill(m_mRing.begin(), m_mRing.end(), 1.0);
    std::fill(m_bRing.begin(), m_bRing.end(), 1.0);
    m_mPos = m_bPos = 0;
    m_cntM = m_cntB = 0;
    m_sum1 = static_cast<double>(m_box1 - 1);
    m_sum2 = static_cast<double>(m_box2 - 1);
    m_env = 0.0;
    m_active = false;
    m_primed = false;
}

void LookaheadLimiter::process(const float* in, float* out, int frames) {
    if (frames <= 0) return;
    m_primed = true;
    const int ch = m_channels;
    const double ceil = m_ceiling;
    const size_t total = static_cast<size_t>(frames) * ch;

    bool finite = true;
    double top = 0.0;
    for (size_t i = 0; i < total; ++i) {
        const float v = in[i];
        if (!std::isfinite(v)) { finite = false; break; }
        top = std::max(top, static_cast<double>(std::fabs(v)));
    }

    if (finite && top <= ceil && !m_active) {  // idle fast path: delay line only
        for (int f = 0; f < frames; ++f) {
            float* slot = &m_delay[static_cast<size_t>(m_pos) * ch];
            for (int c = 0; c < ch; ++c) {
                const float d = slot[c];
                slot[c] = in[static_cast<size_t>(f) * ch + c];
                out[static_cast<size_t>(f) * ch + c] = d;
            }
            if (++m_pos == m_keep) m_pos = 0;
        }
        return;
    }

    const int H1 = m_box1 - 1, H2 = m_box2 - 1;
    for (int f = 0; f < frames; ++f) {
        float* slot = &m_delay[static_cast<size_t>(m_pos) * ch];
        double peak = 0.0;
        float cur[8];
        const int cc = std::min(ch, 8);
        for (int c = 0; c < cc; ++c) {
            float v = in[static_cast<size_t>(f) * ch + c];
            if (!std::isfinite(v)) v = std::isnan(v) ? 0.0f : (v > 0 ? static_cast<float>(ceil) : static_cast<float>(-ceil));
            cur[c] = v;
            peak = std::max(peak, static_cast<double>(std::fabs(v)));
        }
        const double need = peak > ceil ? ceil / std::max(peak, 1e-12) : 1.0;
        // sliding minimum (deque keeps only values < 1; empty == 1)
        const int cap = m_look + 1;
        if (need < 1.0) {
            while (m_dqCount > 0) {
                const int back = (m_dqHead + m_dqCount - 1) % cap;
                if (m_dqVal[back] >= need) --m_dqCount; else break;
            }
            const int at = (m_dqHead + m_dqCount) % cap;
            m_dqIdx[at] = m_n;
            m_dqVal[at] = need;
            ++m_dqCount;
        }
        while (m_dqCount > 0 && m_dqIdx[m_dqHead] <= m_n - m_look) {
            m_dqHead = (m_dqHead + 1) % cap;
            --m_dqCount;
        }
        const double tm = m_dqCount > 0 ? m_dqVal[m_dqHead] : 1.0;
        ++m_n;
        // first trailing mean
        const double b1 = (m_sum1 + tm) / m_box1;
        if (H1 > 0) {
            const double old = m_mRing[m_mPos];
            if (old < 1.0) --m_cntM;
            if (tm < 1.0) ++m_cntM;
            m_mRing[m_mPos] = tm;
            m_sum1 += tm - old;
            if (++m_mPos == H1) m_mPos = 0;
        }
        const double smooth = (m_sum2 + b1) / m_box2;
        if (H2 > 0) {
            const double old = m_bRing[m_bPos];
            if (old < 1.0 - 1e-9) --m_cntB;
            if (b1 < 1.0 - 1e-9) ++m_cntB;
            m_bRing[m_bPos] = b1;
            m_sum2 += b1 - old;
            if (++m_bPos == H2) m_bPos = 0;
        }
        const double reduction = 1.0 - smooth;
        m_env = std::max(reduction, m_a * m_env);
        const float gain = static_cast<float>(1.0 - m_env);
        for (int c = 0; c < cc; ++c) {
            const float d = slot[c];
            slot[c] = cur[c];
            out[static_cast<size_t>(f) * ch + c] = d * gain;
        }
        if (++m_pos == m_keep) m_pos = 0;
    }
    bool gActive = false;
    if (m_dqCount > 0) {
        const int back = (m_dqHead + m_dqCount - 1) % (m_look + 1);
        gActive = m_dqIdx[back] >= m_n - m_keep;
    }
    m_active = m_env > 1e-4 || gActive || m_cntM > 0 || m_cntB > 0;
    if (!m_active) {
        m_env = 0.0;
        std::fill(m_mRing.begin(), m_mRing.end(), 1.0);
        std::fill(m_bRing.begin(), m_bRing.end(), 1.0);
        m_sum1 = H1; m_sum2 = H2; m_cntM = m_cntB = 0; m_dqCount = 0;
    }
}

void LookaheadLimiter::flush(std::vector<float>& out) {
    const size_t n = static_cast<size_t>(m_keep) * m_channels;
    std::vector<float> zeros(n, 0.0f), res(n);
    process(zeros.data(), res.data(), m_keep);
    out.insert(out.end(), res.begin(), res.end());
    reset();
}

}  // namespace uni
