// Reverb (Freeverb as in juce::Reverb / pedalboard.Reverb) + echo (pedalboard.Delay-like) chain.
#include "audio/effects.h"

#include <algorithm>
#include <cmath>

#include "common/json_util.h"

namespace uni {
namespace {

constexpr int kCombTunings[8] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
constexpr int kAllPassTunings[4] = {556, 441, 341, 225};
constexpr int kStereoSpread = 23;

inline float undenorm(float x) { return std::fabs(x) < 1e-20f ? 0.0f : x; }

struct Comb {
    std::vector<float> buf;
    int idx = 0;
    float last = 0.0f;
    void setSize(int n) { buf.assign(static_cast<size_t>(std::max(1, n)), 0.0f); idx = 0; last = 0.0f; }
    void clear() { std::fill(buf.begin(), buf.end(), 0.0f); idx = 0; last = 0.0f; }
    inline float process(float input, float damp1, float damp2, float feedback) {
        const float out = buf[idx];
        last = undenorm(out * damp2 + last * damp1);
        buf[idx] = input + last * feedback;
        if (++idx >= static_cast<int>(buf.size())) idx = 0;
        return out;
    }
};

struct AllPass {
    std::vector<float> buf;
    int idx = 0;
    void setSize(int n) { buf.assign(static_cast<size_t>(std::max(1, n)), 0.0f); idx = 0; }
    void clear() { std::fill(buf.begin(), buf.end(), 0.0f); idx = 0; }
    inline float process(float input) {
        const float v = buf[idx];
        buf[idx] = input + v * 0.5f;
        if (++idx >= static_cast<int>(buf.size())) idx = 0;
        return v - input;
    }
};

bool truthy(const QJsonValue& v) {
    if (v.isBool()) return v.toBool();
    if (v.isDouble()) return v.toDouble() != 0.0;
    if (v.isString()) return !v.toString().isEmpty();
    return false;
}

struct Reverb {
    Comb combs[2][8];
    AllPass allpass[2][4];
    float gain = 0.015f, feedback = 0.0f, damp1 = 0.0f, damp2 = 1.0f, wet1 = 0, wet2 = 0, dry = 0;

    Reverb(int sr, double roomSize, double damping, double wetLevel, double dryLevel, double width) {
        for (int i = 0; i < 8; ++i) {
            combs[0][i].setSize((sr * kCombTunings[i]) / 44100);
            combs[1][i].setSize((sr * (kCombTunings[i] + kStereoSpread)) / 44100);
        }
        for (int i = 0; i < 4; ++i) {
            allpass[0][i].setSize((sr * kAllPassTunings[i]) / 44100);
            allpass[1][i].setSize((sr * (kAllPassTunings[i] + kStereoSpread)) / 44100);
        }
        const double wet = wetLevel * 3.0, d = dryLevel * 2.0;
        wet1 = static_cast<float>(wet * (width * 0.5 + 0.5));
        wet2 = static_cast<float>(wet * (1.0 - width) * 0.5);
        dry = static_cast<float>(d);
        damp1 = static_cast<float>(damping * 0.4);
        damp2 = 1.0f - damp1;
        feedback = static_cast<float>(roomSize * 0.28 + 0.7);
    }
    void reset() {
        for (auto& c : combs) for (auto& x : c) x.clear();
        for (auto& c : allpass) for (auto& x : c) x.clear();
    }
    void process(float* io, int frames) {
        for (int f = 0; f < frames; ++f) {
            const float l = io[2 * f], r = io[2 * f + 1];
            const float input = (l + r) * gain;
            float outL = 0, outR = 0;
            for (int i = 0; i < 8; ++i) {
                outL += combs[0][i].process(input, damp1, damp2, feedback);
                outR += combs[1][i].process(input, damp1, damp2, feedback);
            }
            for (int i = 0; i < 4; ++i) {
                outL = allpass[0][i].process(outL);
                outR = allpass[1][i].process(outR);
            }
            io[2 * f] = outL * wet1 + outR * wet2 + l * dry;
            io[2 * f + 1] = outR * wet1 + outL * wet2 + r * dry;
        }
    }
};

struct Echo {
    std::vector<float> buf[2];
    int idx = 0;
    float feedback = 0.3f, mix = 0.22f;
    Echo(int sr, double delaySeconds, double fb, double mixv) {
        const int n = std::max(1, static_cast<int>(std::lround(delaySeconds * sr)));
        buf[0].assign(n, 0.0f);
        buf[1].assign(n, 0.0f);
        feedback = static_cast<float>(fb);
        mix = static_cast<float>(mixv);
    }
    void reset() { std::fill(buf[0].begin(), buf[0].end(), 0.0f); std::fill(buf[1].begin(), buf[1].end(), 0.0f); idx = 0; }
    void process(float* io, int frames) {
        const int n = static_cast<int>(buf[0].size());
        for (int f = 0; f < frames; ++f) {
            for (int c = 0; c < 2; ++c) {
                const float in = io[2 * f + c];
                const float delayed = buf[c][idx];
                buf[c][idx] = undenorm(in + delayed * feedback);
                io[2 * f + c] = in * (1.0f - mix) + delayed * mix;
            }
            if (++idx >= n) idx = 0;
        }
    }
};

}  // namespace

struct DspChain::Impl {
    bool enabled = false;
    std::unique_ptr<Echo> echo;
    std::unique_ptr<Reverb> reverb;
};

DspChain::DspChain(int sampleRate, const QJsonObject& reverb, const QJsonObject& echo) : d(new Impl) {
    using namespace json;
    if (truthy(echo.value("enabled"))) {
        d->echo = std::make_unique<Echo>(sampleRate, getDouble(echo, "delay_seconds", 0.28),
                                         getDouble(echo, "feedback", 0.3), getDouble(echo, "mix", 0.22));
    }
    if (truthy(reverb.value("enabled"))) {
        d->reverb = std::make_unique<Reverb>(sampleRate, getDouble(reverb, "room_size", 0.58),
                                             getDouble(reverb, "damping", 0.45), getDouble(reverb, "wet_level", 0.22),
                                             getDouble(reverb, "dry_level", 0.8), getDouble(reverb, "width", 1.0));
    }
    d->enabled = d->echo || d->reverb;
}

DspChain::~DspChain() { delete d; }
bool DspChain::enabled() const { return d->enabled; }

void DspChain::process(float* interleaved, int frames) {
    if (!d->enabled || frames <= 0) return;
    if (d->echo) d->echo->process(interleaved, frames);
    if (d->reverb) d->reverb->process(interleaved, frames);
}

void DspChain::reset() {
    if (d->echo) d->echo->reset();
    if (d->reverb) d->reverb->reset();
}

}  // namespace uni
