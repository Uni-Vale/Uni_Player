// Single-producer/single-consumer float32 ring buffer (port of ring_buffer.py).
// One pre-allocated array, a mutex held only for short memcpy slices.  A monotonically increasing generation lets
// the audio callback detect a seek/flush between peekInto() and discard().
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace uni {

class AudioRingBuffer {
public:
    explicit AudioRingBuffer(int capacityFrames, int channels = 2)
        : m_capacity(capacityFrames), m_channels(channels) {
        if (capacityFrames <= 0 || channels <= 0) throw std::invalid_argument("capacity and channels must be positive");
        m_buffer.assign(static_cast<size_t>(capacityFrames) * channels, 0.0f);
    }
    int channels() const { return m_channels; }
    int capacityFrames() const { return m_capacity; }
    int available() const { std::lock_guard<std::mutex> l(m_mutex); return m_available; }
    int free() const { std::lock_guard<std::mutex> l(m_mutex); return m_capacity - m_available; }
    uint64_t generation() const { std::lock_guard<std::mutex> l(m_mutex); return m_generation; }

    // Drop all buffered audio and invalidate in-flight peeks.
    uint64_t clear() {
        std::lock_guard<std::mutex> l(m_mutex);
        m_read = m_write = m_available = 0;
        return ++m_generation;
    }
    // Copy interleaved frames in.  Returns frames written.
    int write(const float* frames, int count) {
        if (count <= 0) return 0;
        std::lock_guard<std::mutex> l(m_mutex);
        const int n = std::min(count, m_capacity - m_available);
        if (n <= 0) return 0;
        const int first = std::min(n, m_capacity - m_write);
        const size_t ch = static_cast<size_t>(m_channels);
        std::memcpy(&m_buffer[static_cast<size_t>(m_write) * ch], frames, sizeof(float) * first * ch);
        if (n > first) std::memcpy(&m_buffer[0], frames + static_cast<size_t>(first) * ch, sizeof(float) * (n - first) * ch);
        m_write = (m_write + n) % m_capacity;
        m_available += n;
        return n;
    }
    // Copy the next frames without consuming.  Returns frames copied; generation must be passed to discard().
    int peekInto(float* dest, int count, uint64_t& generation) const {
        std::lock_guard<std::mutex> l(m_mutex);
        const int n = std::max(0, std::min(count, m_available));
        if (n) {
            const int first = std::min(n, m_capacity - m_read);
            const size_t ch = static_cast<size_t>(m_channels);
            std::memcpy(dest, &m_buffer[static_cast<size_t>(m_read) * ch], sizeof(float) * first * ch);
            if (n > first) std::memcpy(dest + static_cast<size_t>(first) * ch, &m_buffer[0], sizeof(float) * (n - first) * ch);
        }
        generation = m_generation;
        return n;
    }
    // Consume frames if the ring was not flushed since the peek.
    bool discard(int count, uint64_t expectedGeneration) {
        if (count <= 0) return true;
        std::lock_guard<std::mutex> l(m_mutex);
        if (expectedGeneration != m_generation) return false;
        const int n = std::min(count, m_available);
        m_read = (m_read + n) % m_capacity;
        m_available -= n;
        return n == count;
    }
    int readInto(float* dest, int count) {
        uint64_t g = 0;
        const int n = peekInto(dest, count, g);
        if (n && !discard(n, g)) return 0;
        return n;
    }
    std::pair<int, int> stats() const {
        std::lock_guard<std::mutex> l(m_mutex);
        return {m_available, m_capacity};
    }
private:
    int m_capacity, m_channels;
    std::vector<float> m_buffer;
    int m_read = 0, m_write = 0, m_available = 0;
    uint64_t m_generation = 0;
    mutable std::mutex m_mutex;
};

}  // namespace uni
