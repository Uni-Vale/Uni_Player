// Reverb + echo chain (replacement for pedalboard.Reverb / pedalboard.Delay used in effects.py).
// Reverb: Freeverb as in JUCE's juce::Reverb (that is what pedalboard wraps): 8 parallel lowpass-feedback combs +
// 4 series allpasses per channel, stereo spread 23, params mapping exactly like JUCE::Reverb::setParameters
// (roomSize->0.28+0.7*r feedback, damping*0.4, wet*3, dry*2, width) - gain 0.015.  Echo: pedalboard Delay
// (feedback delay line, output = dry*(1-mix)+... see effects.py for how the 'mix' is applied).
#pragma once
#include <QJsonObject>
#include <memory>
#include <vector>

namespace uni {

class DspChain {
public:
    // reverb: {enabled, room_size, damping, wet_level, dry_level, width}; echo: {enabled, delay_seconds, feedback, mix}
    DspChain(int sampleRate, const QJsonObject& reverb, const QJsonObject& echo);
    ~DspChain();
    bool enabled() const;                         // any effect active
    // In-place on interleaved stereo float32 (channels==2).  Realtime-safe (no allocation after construction).
    void process(float* interleaved, int frames);
    void reset();                                 // clear delay lines / comb state
private:
    struct Impl;
    Impl* d;
    DspChain(const DspChain&) = delete;
    DspChain& operator=(const DspChain&) = delete;
};

}  // namespace uni
