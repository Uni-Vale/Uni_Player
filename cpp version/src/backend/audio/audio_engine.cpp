// Audio engine (port of audio_engine.py): device selection, hot swap, transport state machine, PortAudio realtime callback.
#include "audio/audio_engine.h"

#include <portaudio.h>

#include <QDebug>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <thread>

#include "audio/decoder.h"
#include "audio/effects.h"
#include "audio/limiter.h"
#include "audio/output_devices.h"
#include "audio/ring_buffer.h"
#include "common/constants.h"
#include "common/i18n.h"
#include "common/json_util.h"

namespace uni {
namespace {

constexpr double kRingSeconds = 2.2;
constexpr int kBlockFrames = 1024;
constexpr int kMaxChunk = 8192;            // callback sub-chunk (pre-allocated scratch)
constexpr double kDeviceCheckSeconds = 1.8;
constexpr double kRetrySeconds = 2.5;
constexpr double kMaxScratchSpeed = 4.0;
constexpr int kLevelSubblock = 256;
constexpr double kLevelFastRelease = 0.08;
constexpr double kLevelSlowTau = 1.6;

double monotonic() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
double round3(double v) { return std::round(v * 1000.0) / 1000.0; }
double round4(double v) { return std::round(v * 10000.0) / 10000.0; }
QString tr(const char16_t* ru) { return i18n::tr(QString::fromUtf16(ru)); }
QString trs(const QString& ru) { return i18n::tr(ru); }

bool isFriendlyOutput(const OutputDeviceInfo& device) {
    const QString name = device.name.trimmed();
    const QString low = name.toCaseFolded();
    if (name.isEmpty() || name.endsWith(QStringLiteral("()")) || low.contains(QStringLiteral("@system32")) ||
        low.contains(QStringLiteral("hands-free")))
        return false;
    static const QStringList bad = {"microphone", "микрофон", "line in", "stereo mix", "sound mapper", "звуковых устр", "первичный звуковой"};
    for (const QString& t : bad)
        if (low.contains(t)) return false;
    return true;
}

struct FxState {
    std::shared_ptr<DspChain> cur, old;
    uint64_t id = 0;
};

struct DeviceState {
    bool valid = false;
    int index = 0;
    QString name, hostapi, signature, defaultKey, defaultName;
    int sampleRate = 0, channels = 0;
    QJsonObject toJson() const {
        return QJsonObject{{"index", index}, {"name", name}, {"hostapi", hostapi}, {"sample_rate", sampleRate},
                           {"channels", channels}, {"default_key", defaultKey}, {"default_name", defaultName}};
    }
};

}  // namespace

struct AudioEngine::Impl {
    // ---- shared infrastructure ----
    EventQueue incoming;
    AudioRingBuffer ring{static_cast<int>(48000 * kRingSeconds), 2};
    std::atomic<bool> stopFlag{false};
    bool running = false;
    std::recursive_mutex streamM, stateM;
    std::mutex devM;      // device descriptor / default output / error dedup
    std::mutex lostM;
    std::mutex stopCvM;
    std::condition_variable stopCv;

    // ---- realtime-shared state ----
    std::atomic<double> speed{kDefaultSpeed}, volume{kDefaultVolume};
    double gainCurrent = kDefaultVolume;              // callback only
    std::atomic<double> phase{0.0};
    std::atomic<qint64> consumed{0};
    std::atomic<double> basePos{0.0};
    std::atomic<int> sampleRate{48000}, outChannels{2};
    std::atomic<int> fadeRemaining{0};
    std::atomic<double> level{0.0}, levelHold{0.0}, levelSlow{0.0};
    double levelFast = 0.0;                           // callback only
    std::atomic<int> xrun{0}, underruns{0};
    std::atomic<double> fadeSeconds{0.18};
    std::atomic<double> gate{0.0};
    std::atomic<bool> stopPending{false};
    std::atomic<double> stopDeadline{0.0};
    std::atomic<bool> fxSmooth{true}, fxCarry{false}, tailEnabled{false}, tailActive{false};
    int tailQuiet = 0;
    qint64 tailTotal = 0;                             // callback only
    std::atomic<bool> autoOutput{true};
    std::atomic<bool> forceCheck{false};
    std::atomic<bool> ready{false}, buffering{false}, desiredPlay{false}, eofFlag{false}, failed{false};
    std::atomic<int> generation{0};

    // ---- control state (stateM) ----
    QString status = kStatusIdle;
    QString currentPath;
    bool hasPath = false;
    std::shared_ptr<TrackInfo> info;
    double duration = 0.0;
    QString manualKey;
    QJsonObject reverbCfg, echoCfg;

    // ---- device state ----
    DeviceState device;
    std::optional<DefaultOutput> defaultOutput;
    QString fallbackKey;
    double fallbackRetryAt = 0.0;
    QString lastDeviceError;
    bool hasLastDeviceError = false;
    QString outputLostMsg;
    bool outputLost = false;
    std::mutex choicesM;
    double choicesStamp = 0.0;
    QJsonArray choicesCache;

    PaStream* stream = nullptr;
    std::unique_ptr<DecoderWorker> decoder;
    std::thread watcher;
    std::unique_ptr<LookaheadLimiter> limiter;

    // ---- fx / tap (lock-free hand-over to the callback with deferred deletion) ----
    std::mutex fxM;
    std::unique_ptr<FxState> fxCurrent;
    std::atomic<FxState*> fx{nullptr};
    std::atomic<uint64_t> fxDoneId{0};
    uint64_t fxCounter = 0;
    uint64_t lastFxId = 0;                            // callback only
    int xfadePos = 0;                                 // callback only
    std::vector<std::shared_ptr<void>> retired;
    std::atomic<uint64_t> cbEpoch{0};
    std::atomic<TapFn*> tap{nullptr};
    std::shared_ptr<TapFn> tapOwned;

    // ---- callback scratch ----
    std::vector<float> scratch, mix, bufOld, bufNew;

    Impl(double spd, double vol, const QJsonObject& rv, const QJsonObject& ec, double fadeMs)
        : reverbCfg(rv), echoCfg(ec) {
        speed = spd;
        volume = vol;
        gainCurrent = vol;
        fadeSeconds = std::max(0.0, std::min<double>(kMaxFadeMs, fadeMs)) / 1000.0;
        scratch.assign(static_cast<size_t>(kMaxChunk * 4 + 8) * 2, 0.0f);
        mix.assign(static_cast<size_t>(kMaxChunk) * 2, 0.0f);
        bufOld.assign(static_cast<size_t>(kMaxChunk) * 2, 0.0f);
        bufNew.assign(static_cast<size_t>(kMaxChunk) * 2, 0.0f);
        limiter = std::make_unique<LookaheadLimiter>(48000);
        auto st = std::make_unique<FxState>();
        st->cur = std::make_shared<DspChain>(48000, rv, ec);
        st->id = ++fxCounter;
        fx = st.get();
        fxCurrent = std::move(st);
    }

    // =====================================================================
    // fx management
    // =====================================================================
    void collectRetired() {
        std::lock_guard<std::mutex> l(fxM);
        if ((cbEpoch.load() & 1u) == 0) retired.clear();
    }
    void installFx(std::shared_ptr<DspChain> cur, std::shared_ptr<DspChain> old) {
        std::lock_guard<std::mutex> l(fxM);
        auto st = std::make_unique<FxState>();
        st->cur = std::move(cur);
        st->old = std::move(old);
        st->id = ++fxCounter;
        fx.store(st.get());
        retired.push_back(std::shared_ptr<void>(std::move(fxCurrent)));
        fxCurrent = std::move(st);
        if ((cbEpoch.load() & 1u) == 0) retired.clear();
    }
    void replaceDsp() {   // fresh chain with current settings, no cross-fade
        installFx(std::make_shared<DspChain>(sampleRate, reverbCfg, echoCfg), nullptr);
    }

    // =====================================================================
    // realtime callback
    // =====================================================================
    void silence(float* out, int frames) {
        std::fill(out, out + static_cast<size_t>(frames) * outChannels.load(), 0.0f);
        if (limiter && limiter->primed()) limiter->reset();
    }

    void updateLevel(const float* m, int n) {
        constexpr int ch = 2;
        double sums[kMaxChunk / kLevelSubblock + 2];
        int counts[kMaxChunk / kLevelSubblock + 2];
        int nsub = 0;
        double total = 0.0;
        for (int start = 0; start < n; start += kLevelSubblock) {
            const int len = std::min(kLevelSubblock, n - start);
            double s = 0.0;
            for (int i = start; i < start + len; ++i) {
                const double a = m[2 * i], b = m[2 * i + 1];
                s += a * a + b * b;
            }
            sums[nsub] = s;
            counts[nsub] = len * ch;
            total += s;
            ++nsub;
        }
        const double rms = std::sqrt(total / (static_cast<double>(n) * ch));
        if (nsub > 1 && counts[nsub - 1] < kLevelSubblock / 2) --nsub;
        double mx = 0.0;
        for (int i = 0; i < nsub; ++i) mx = std::max(mx, sums[i] / counts[i]);
        const double peakRms = std::sqrt(mx);
        const double dt = static_cast<double>(n) / std::max(1, sampleRate.load());
        double fast = levelFast;
        if (peakRms >= fast) fast = peakRms;
        else fast = peakRms + (fast - peakRms) * std::exp(-dt / kLevelFastRelease);
        double slow = levelSlow.load();
        if (slow <= 0.0) slow = std::max(rms, 1e-4);
        else slow += (rms - slow) * (1.0 - std::exp(-dt / kLevelSlowTau));
        levelFast = fast;
        levelSlow = slow;
        const double floorv = 1e-4;
        const double fastDb = 20.0 * std::log10(std::max(fast, floorv));
        const double slowDb = 20.0 * std::log10(std::max(slow, floorv));
        const double dynamic = std::min(1.0, std::max(0.0, (fastDb - slowDb + 0.5) / 7.0));
        const double absolute = std::min(1.0, std::max(0.0, (fastDb + 50.0) / 44.0));
        const double instant = (0.22 * absolute + 0.78 * dynamic) * std::min(1.0, absolute * 4.0);
        const double prev = level.load();
        const double lv = prev + (instant - prev) * (instant > prev ? 0.9 : 0.25);
        level = lv;
        if (lv > levelHold.load()) levelHold = lv;
    }

    void applyGate(float* m, int frames, bool desired) {
        double g = gate.load();
        const double goal = desired ? 1.0 : 0.0;
        if (g == goal) return;
        const int fadeFrames = static_cast<int>(fadeSeconds.load() * sampleRate.load());
        if (fadeFrames <= 0) {
            g = goal;
            if (goal == 0.0) std::fill(m, m + static_cast<size_t>(frames) * 2, 0.0f);
        } else {
            const double step = (goal > g ? 1.0 : -1.0) / fadeFrames;
            double last = g;
            for (int i = 0; i < frames; ++i) {
                const double ramp = std::min(1.0, std::max(0.0, g + step * (i + 1)));
                const float shaped = static_cast<float>(ramp * ramp * (3.0 - 2.0 * ramp));
                m[2 * i] *= shaped;
                m[2 * i + 1] *= shaped;
                last = ramp;
            }
            g = last;
        }
        gate = g;
    }

    void runChain(DspChain* c, float* m, int frames) {
        if (c && c->enabled()) c->process(m, frames);
    }

    void runDsp(FxState* fs, float* m, int frames) {
        DspChain* chain = fs->cur.get();
        DspChain* old = fs->old.get();
        if (old && fxDoneId.load() == fs->id) old = nullptr;
        if (fs->id != lastFxId) { lastFxId = fs->id; xfadePos = 0; }
        const size_t n = static_cast<size_t>(frames) * 2;
        if (old) {
            std::copy(m, m + n, bufOld.begin());
            std::copy(m, m + n, bufNew.begin());
            runChain(old, bufOld.data(), frames);
            runChain(chain, bufNew.data(), frames);
            const int total = std::max(1, static_cast<int>(0.15 * sampleRate.load()));
            const int pos = xfadePos;
            for (int i = 0; i < frames; ++i) {
                double t = std::min(1.0, std::max(0.0, (pos + i + 1.0) / total));
                const float tf = static_cast<float>(t * t * (3.0 - 2.0 * t));
                m[2 * i] = bufOld[2 * i] * (1.0f - tf) + bufNew[2 * i] * tf;
                m[2 * i + 1] = bufOld[2 * i + 1] * (1.0f - tf) + bufNew[2 * i + 1] * tf;
            }
            xfadePos = pos + frames;
            if (xfadePos >= total) fxDoneId = fs->id;
            return;
        }
        runChain(chain, m, frames);
    }

    void finishBlock(float* m, int frames, float* out) {
        if (TapFn* t = tap.load()) {
            try { (*t)(m, frames, sampleRate.load()); } catch (...) {}
        }
        const double target = volume.load();
        const double cur = gainCurrent;
        const size_t n2 = static_cast<size_t>(frames) * 2;
        if (std::fabs(target - cur) > 1e-5) {
            for (int i = 0; i < frames; ++i) {
                const float g = static_cast<float>(cur + (target - cur) * i / frames);
                m[2 * i] *= g;
                m[2 * i + 1] *= g;
            }
            gainCurrent = target;
        } else if (target != 1.0) {
            const float g = static_cast<float>(target);
            for (size_t i = 0; i < n2; ++i) m[i] *= g;
        }
        limiter->process(m, m, frames);
        for (size_t i = 0; i < n2; ++i) m[i] = std::min(1.0f, std::max(-1.0f, m[i]));
        const int ch = outChannels.load();
        if (ch == 1) {
            for (int i = 0; i < frames; ++i) out[i] = m[2 * i] * 0.5f + m[2 * i + 1] * 0.5f;
        } else if (ch == 2) {
            std::copy(m, m + n2, out);
        } else {
            std::fill(out, out + static_cast<size_t>(frames) * ch, 0.0f);
            for (int i = 0; i < frames; ++i) { out[i * ch] = m[2 * i]; out[i * ch + 1] = m[2 * i + 1]; }
        }
    }

    bool tailStep(float* out, int frames) {
        FxState* fs = fx.load();
        DspChain* chain = fs->cur.get();
        const bool oldLive = fs->old && fxDoneId.load() != fs->id;
        if (!(tailActive.load() && chain && (chain->enabled() || oldLive))) return false;
        float* m = mix.data();
        std::fill(m, m + static_cast<size_t>(frames) * 2, 0.0f);
        runDsp(fs, m, frames);
        float peak = 0.0f;
        for (size_t i = 0; i < static_cast<size_t>(frames) * 2; ++i) peak = std::max(peak, std::fabs(m[i]));
        const int rate = std::max(1, sampleRate.load());
        tailTotal += frames;
        tailQuiet = peak < 1e-4f ? tailQuiet + frames : 0;
        if (tailQuiet > 0.35 * rate || tailTotal > 25LL * rate) {
            tailActive = false;
            chain->reset();
        }
        finishBlock(m, frames, out);
        return true;
    }

    void callbackBlock(float* out, int frames) {
        const bool playable = ready.load() && !buffering.load() && !failed.load();
        const bool desired = desiredPlay.load();
        if (!playable || (!desired && gate.load() <= 0.0)) {
            if (!desired) gate = 0.0;
            if (((!desired && tailEnabled.load()) || (!playable && fxCarry.load())) && tailStep(out, frames)) return;
            silence(out, frames);
            return;
        }
        if (desired) { tailActive = true; tailQuiet = 0; tailTotal = 0; }

        float* m = mix.data();
        std::fill(m, m + static_cast<size_t>(frames) * 2, 0.0f);
        const double spd = std::max(0.25, std::min(kMaxScratchSpeed, speed.load()));
        const bool unity = std::fabs(spd - 1.0) < 1e-6;
        const double ph = unity ? 0.0 : phase.load();
        const int avail = ring.available();
        if (avail <= 0) { silence(out, frames); ++underruns; return; }

        const int required = static_cast<int>(ph + (frames - 1) * spd) + 2;
        int n = frames;
        if (avail < required) {
            n = static_cast<int>((avail - 1 - ph) / spd) + 1;
            n = std::max(0, std::min(frames, n));
            ++underruns;
        }
        if (n <= 0) { silence(out, frames); return; }

        uint64_t gen = 0;
        const int copied = ring.peekInto(scratch.data(), std::min(required, avail), gen);
        if (copied <= 0) { silence(out, frames); ++underruns; return; }
        const float* src = scratch.data();
        if (unity) {
            std::copy(src, src + static_cast<size_t>(n) * 2, m);
        } else {
            for (int i = 0; i < n; ++i) {
                const double pos = ph + static_cast<double>(i) * spd;
                int idx = std::min(std::max(static_cast<int>(pos), 0), copied - 1);
                const int nxt = std::min(idx + 1, copied - 1);
                const double frac = pos - idx;
                for (int c = 0; c < 2; ++c) {
                    const float a = src[2 * idx + c], b = src[2 * nxt + c];
                    m[2 * i + c] = static_cast<float>(a + (b - a) * frac);
                }
            }
        }
        const int cons = std::min(copied, static_cast<int>(ph + n * spd));
        if (cons <= 0 || !ring.discard(cons, gen)) { silence(out, frames); return; }
        consumed += cons;
        phase = ph + n * spd - cons;

        const int fade = fadeRemaining.load();
        if (fade > 0) {
            const int k = std::min(frames, fade);
            for (int i = 0; i < k; ++i) {
                const float g = static_cast<float>(i) / static_cast<float>(k);
                m[2 * i] *= g;
                m[2 * i + 1] *= g;
            }
            fadeRemaining = fade - k;
        }
        updateLevel(m, n);

        FxState* fs = fx.load();
        const bool oldLive = fs->old && fxDoneId.load() != fs->id;
        const bool dspOn = fs->cur->enabled() || oldLive;
        const bool gateFirst = dspOn && (tailEnabled.load() || fxCarry.load());
        if (gateFirst) applyGate(m, frames, desired);
        if (dspOn) runDsp(fs, m, frames);
        if (!gateFirst) applyGate(m, frames, desired);
        finishBlock(m, frames, out);
    }

    void audioCallback(float* out, unsigned long frames, PaStreamCallbackFlags flags) {
        cbEpoch.fetch_add(1);
        try {
            if (flags) ++xrun;
            const int ch = outChannels.load();
            unsigned long done = 0;
            while (done < frames) {
                const int n = static_cast<int>(std::min<unsigned long>(kMaxChunk, frames - done));
                callbackBlock(out + done * ch, n);
                done += n;
            }
        } catch (...) {
            std::fill(out, out + frames * outChannels.load(), 0.0f);
        }
        cbEpoch.fetch_add(1);
    }

    static int paCallback(const void*, void* output, unsigned long frames, const PaStreamCallbackTimeInfo*,
                          PaStreamCallbackFlags flags, void* user) {
        static_cast<Impl*>(user)->audioCallback(static_cast<float*>(output), frames, flags);
        return paContinue;
    }

    // =====================================================================
    // events / errors
    // =====================================================================
    void emitDevice() {
        EngineEvent e;
        e.kind = QStringLiteral("device");
        {
            std::lock_guard<std::mutex> l(devM);
            if (device.valid) e.data = device.toJson();
        }
        incoming.push(std::move(e));
    }
    void emitDeviceError(const QString& message) {
        {
            std::lock_guard<std::mutex> l(devM);
            if (hasLastDeviceError && message == lastDeviceError) return;
            hasLastDeviceError = true;
            lastDeviceError = message;
        }
        qWarning() << "Audio device error:" << message;
        EngineEvent e;
        e.kind = QStringLiteral("device_error");
        e.data = QJsonObject{{"message", message}};
        incoming.push(std::move(e));
    }
    void clearLastDeviceError() {
        std::lock_guard<std::mutex> l(devM);
        hasLastDeviceError = false;
        lastDeviceError.clear();
    }
    void pushOutputLost(const QString& msg) {
        EngineEvent e;
        e.kind = QStringLiteral("output_lost");
        if (!msg.isEmpty()) e.data = QJsonObject{{"message", msg}};
        incoming.push(std::move(e));
    }
    bool isOutputLost() { std::lock_guard<std::mutex> l(lostM); return outputLost; }
    QString lostMessage() { std::lock_guard<std::mutex> l(lostM); return outputLostMsg; }
    void setLost(bool lost, const QString& msg = {}) {
        std::lock_guard<std::mutex> l(lostM);
        outputLost = lost;
        outputLostMsg = msg;
    }
    void setDevice(const DeviceState& d) { std::lock_guard<std::mutex> l(devM); device = d; }
    void clearDevice() { std::lock_guard<std::mutex> l(devM); device = DeviceState(); }
    DeviceState deviceCopy() { std::lock_guard<std::mutex> l(devM); return device; }

    void notifyBlocked() {
        clearLastDeviceError();
        const QString msg = lostMessage();
        emitDeviceError(msg.isEmpty() ? tr(u"Устройство вывода недоступно") : msg);
    }

    // =====================================================================
    // position / state helpers
    // =====================================================================
    double position() {
        double base, dur;
        qint64 cons;
        int rate;
        QString st;
        {
            std::lock_guard<std::recursive_mutex> l(stateM);
            base = basePos.load();
            cons = consumed.load();
            rate = sampleRate.load();
            dur = duration;
            st = status;
        }
        if (rate <= 0) return base;
        double pos = base + static_cast<double>(cons) / rate;
        if (dur > 0) pos = std::min(pos, dur);
        if (st == kStatusEnded && dur > 0) pos = dur;
        return std::max(0.0, pos);
    }

    // =====================================================================
    // output stream
    // =====================================================================
    bool streamActive() { return stream && Pa_IsStreamActive(stream) == 1; }

    void closeOutput() {
        PaStream* s = stream;
        stream = nullptr;
        if (!s) return;
        Pa_StopStream(s);
        Pa_CloseStream(s);
    }

    // Must be called with streamM held.
    bool tryOpenOutput(const OutputDeviceInfo& info, const std::optional<DefaultOutput>& defaultOut) {
        const int channels = info.maxOutputChannels >= 2 ? 2 : 1;
        std::vector<int> rates;
        for (double cand : {info.defaultSamplerate, 48000.0, 44100.0}) {
            const int rate = static_cast<int>(std::lround(cand));
            if (rate >= 8000 && rate <= 192000 && std::find(rates.begin(), rates.end(), rate) == rates.end()) rates.push_back(rate);
        }
        if (rates.empty()) rates.push_back(48000);
        const PaDeviceInfo* pinfo = Pa_GetDeviceInfo(info.index);
        if (!pinfo) return false;
        PaError lastError = paNoError;
        for (int rate : rates) {
            PaStreamParameters params{};
            params.device = info.index;
            params.channelCount = channels;
            params.sampleFormat = paFloat32;
            params.suggestedLatency = pinfo->defaultLowOutputLatency;
            params.hostApiSpecificStreamInfo = nullptr;
            lastError = Pa_IsFormatSupported(nullptr, &params, rate);
            if (lastError != paFormatIsSupported) continue;
            for (int attempt = 0; attempt < 2; ++attempt) {
                params.suggestedLatency = attempt == 0 ? pinfo->defaultLowOutputLatency : pinfo->defaultHighOutputLatency;
                const int prevRate = sampleRate.load(), prevCh = outChannels.load();
                limiter = std::make_unique<LookaheadLimiter>(rate);   // stream is closed here: callback is not running
                sampleRate = rate;
                outChannels = channels;
                PaStream* s = nullptr;
                PaError e = Pa_OpenStream(&s, nullptr, &params, rate, kBlockFrames, paNoFlag, &Impl::paCallback, this);
                if (e == paNoError) {
                    e = Pa_StartStream(s);
                    if (e != paNoError) { Pa_CloseStream(s); s = nullptr; }
                }
                if (e == paNoError) {
                    stream = s;
                    DeviceState d;
                    d.valid = true;
                    d.index = info.index;
                    d.name = info.name;
                    d.hostapi = info.hostapi;
                    d.sampleRate = rate;
                    d.channels = channels;
                    d.signature = info.signature();
                    d.defaultKey = defaultOut ? defaultOut->key() : info.defaultKey;
                    d.defaultName = defaultOut ? defaultOut->name : QString();
                    setDevice(d);
                    clearLastDeviceError();
                    qInfo().noquote() << QStringLiteral("Audio output: %1 | %2 | %3 Hz | %4 ch | latency=%5")
                                             .arg(info.name, info.hostapi).arg(rate).arg(channels)
                                             .arg(attempt == 0 ? "low" : "default");
                    emitDevice();
                    return true;
                }
                lastError = e;
                sampleRate = prevRate;
                outChannels = prevCh;
                qWarning().noquote() << QStringLiteral("Cannot open output %1 at %2 Hz / %3 ch: %4")
                                            .arg(info.name).arg(rate).arg(channels).arg(QString::fromUtf8(Pa_GetErrorText(e)));
            }
        }
        qWarning().noquote() << "All output formats failed for" << info.name << ":" << QString::fromUtf8(Pa_GetErrorText(lastError));
        return false;
    }

    void setDeviceUnavailable(const QString& message) {
        clearDevice();
        emitDevice();
        emitDeviceError(message);
    }

    // =====================================================================
    // device management
    // =====================================================================
    static QString deviceKey(const OutputDeviceInfo& d) { return d.hostapi + QLatin1Char('|') + d.name; }

    static std::optional<DefaultOutput> currentDefaultOutput() {
        DefaultOutputMonitor monitor;
        auto r = monitor.poll();
        monitor.close();
        return r;
    }

    bool waitStop(double seconds) {
        std::unique_lock<std::mutex> l(stopCvM);
        return stopCv.wait_for(l, std::chrono::duration<double>(seconds), [&] { return stopFlag.load(); });
    }

    void switchDevice(QList<OutputDeviceInfo> candidates, const std::optional<DefaultOutput>& hint, bool refreshFirst = false) {
        std::lock_guard<std::recursive_mutex> sl(streamM);
        if (stopFlag) return;
        const double pos = position();
        QString path;
        bool desired;
        {
            std::lock_guard<std::recursive_mutex> l(stateM);
            path = hasPath ? currentPath : QString();
        }
        desired = desiredPlay.load();
        const bool wasReady = ready.load();
        const int oldRate = sampleRate.load();
        const bool wasActive = streamActive();
        int token = 0;

        buffering = true;
        ready = false;
        closeOutput();
        clearDevice();
        if (!path.isEmpty()) {
            token = ++generation;
            std::lock_guard<std::recursive_mutex> l(stateM);
            basePos = pos;
            consumed = 0;
            eofFlag = false;
            failed = false;
            status = desired ? kStatusLoading : kStatusPaused;
            fadeRemaining = 0;
        }
        if (refreshFirst) {
            refreshPortAudio();
            const auto refreshed = selectCandidates(queryOutputDevices(), hint);
            if (!refreshed.isEmpty()) candidates = refreshed;
        }
        bool opened = false;
        std::optional<OutputDeviceInfo> openedInfo;
        for (const auto& info : candidates) {
            if (tryOpenOutput(info, hint)) { opened = true; openedInfo = info; break; }
        }
        if (!opened) {
            qInfo() << "Opening output failed; refreshing PortAudio devices and retrying";
            refreshPortAudio();
            for (const auto& info : selectCandidates(queryOutputDevices(), hint)) {
                if (tryOpenOutput(info, hint)) { opened = true; openedInfo = info; break; }
            }
        }
        if (!opened) {
            buffering = true;
            ready = false;
            {
                std::lock_guard<std::recursive_mutex> l(stateM);
                status = path.isEmpty() ? kStatusIdle : kStatusError;
            }
            if (decoder) decoder->requestStop();
            fallbackKey.clear();
            fallbackRetryAt = 0.0;
            emitDevice();
            emitDeviceError(tr(u"Не удалось открыть устройство вывода"));
            return;
        }
        {
            std::lock_guard<std::mutex> l(devM);
            defaultOutput = hint;
        }
        if (hint && openedInfo) {
            if (!matchHint({*openedInfo}, hint)) {
                fallbackKey = hint->key();
                fallbackRetryAt = monotonic() + 30.0;
                qInfo().noquote() << "System default" << hint->name << "is unavailable; using fallback output" << openedInfo->name;
            } else {
                fallbackKey.clear();
                fallbackRetryAt = 0.0;
            }
        }
        if (!path.isEmpty()) {
            const int newRate = sampleRate.load();
            if (newRate == oldRate && wasReady && wasActive) {
                ++generation;
                ready = true;
                buffering = false;
                {
                    std::lock_guard<std::recursive_mutex> l(stateM);
                    status = desired ? kStatusPlaying : kStatusPaused;
                }
                fadeRemaining = static_cast<int>(sampleRate.load() * 0.012);
            } else if (decoder) {
                decoder->requestLoad(path, newRate, pos, token);
            }
        } else {
            std::lock_guard<std::recursive_mutex> l(stateM);
            status = kStatusIdle;
            buffering = false;
        }
        QJsonObject rv, ec;
        { std::lock_guard<std::recursive_mutex> l(stateM); rv = reverbCfg; ec = echoCfg; }
        installFx(std::make_shared<DspChain>(sampleRate, rv, ec), nullptr);
    }

    void loseOutput(const QString& message) {
        {
            std::lock_guard<std::recursive_mutex> l(stateM);
            desiredPlay = false;
            if (status == kStatusPlaying || status == kStatusLoading) status = kStatusPaused;
        }
        {
            std::lock_guard<std::recursive_mutex> l(streamM);
            closeOutput();
            clearDevice();
            ready = false;
            buffering = true;
            if (decoder) decoder->requestStop();
        }
        const bool already = isOutputLost();
        setLost(true, message);
        emitDevice();
        if (!already) {
            clearLastDeviceError();
            emitDeviceError(message);
            pushOutputLost(message);
        }
    }

    void clearLost() {
        if (isOutputLost()) {
            setLost(false);
            pushOutputLost({});
        }
    }

    void watchManual(const QList<OutputDeviceInfo>& devices, const std::optional<DefaultOutput>& hint) {
        QString key;
        { std::lock_guard<std::recursive_mutex> l(stateM); key = manualKey; }
        if (key.isEmpty()) {
            if (streamActive()) return;
            const auto cands = selectCandidates(devices, hint);
            if (!cands.isEmpty()) switchDevice(cands, hint);
            return;
        }
        std::optional<OutputDeviceInfo> target;
        for (const auto& d : devices) if (deviceKey(d) == key) { target = d; break; }
        QString currentSig;
        bool streamOk;
        {
            std::lock_guard<std::recursive_mutex> l(streamM);
            currentSig = deviceCopy().valid ? deviceCopy().signature : QString();
            streamOk = streamActive();
        }
        if (target && streamOk && !currentSig.isEmpty() && currentSig == target->signature()) {
            clearLost();
            return;
        }
        if (target && streamOk) {
            switchDevice({*target}, std::nullopt);
            return;
        }
        {
            std::lock_guard<std::recursive_mutex> l(streamM);
            closeOutput();
        }
        refreshPortAudio();
        target.reset();
        for (const auto& d : queryOutputDevices()) if (deviceKey(d) == key) { target = d; break; }
        if (!target) {
            loseOutput(tr(u"Выбранное устройство вывода недоступно"));
            return;
        }
        clearLost();
        {
            std::lock_guard<std::recursive_mutex> l(stateM);
            desiredPlay = false;
            if (status == kStatusPlaying || status == kStatusLoading) status = kStatusPaused;
        }
        switchDevice({*target}, std::nullopt);
    }

    void watchDevices() {
        DefaultOutputMonitor monitor;
        double nextCheck = 0.0;
        while (!stopFlag) {
            if (waitStop(0.25)) break;
            const double now = monotonic();
            if (now < nextCheck && !forceCheck.load()) continue;
            forceCheck = false;
            nextCheck = now + kDeviceCheckSeconds;
            try {
                const auto hint = monitor.poll();
                const auto devices = queryOutputDevices();
                if (!autoOutput.load()) { watchManual(devices, hint); continue; }
                if (devices.isEmpty()) {
                    emitDeviceError(tr(u"Нет доступного устройства вывода"));
                    nextCheck = now + kRetrySeconds;
                    continue;
                }
                const auto hinted = matchHint(devices, hint);
                QString currentSig;
                bool streamOk, currentPresent = false, same = false;
                std::optional<DefaultOutput> defOut;
                {
                    std::lock_guard<std::recursive_mutex> l(streamM);
                    const DeviceState dev = deviceCopy();
                    if (dev.valid) currentSig = dev.signature;
                    streamOk = streamActive();
                    if (!currentSig.isEmpty())
                        for (const auto& d : devices) if (d.signature() == currentSig) { currentPresent = true; break; }
                    same = !currentSig.isEmpty() && hinted && currentSig == hinted->signature();
                }
                { std::lock_guard<std::mutex> l(devM); defOut = defaultOutput; }
                const bool hintChanged = hint && (!defOut || defOut->key() != hint->key());
                const bool fallbackActive = streamOk && currentPresent && hint && hinted && fallbackKey == hint->key() &&
                                            currentSig != hinted->signature() && now < fallbackRetryAt;
                if (fallbackActive) continue;

                if (hint && !hinted) {
                    if (streamOk && !hintChanged) continue;
                    qInfo() << "System default output" << hint->name << "is not in PortAudio's list; rebuilding devices";
                    switchDevice(selectCandidates(devices, hint), hint, true);
                    continue;
                }
                if (streamOk && currentPresent && (!hint || same)) {
                    if (hint) {
                        std::lock_guard<std::mutex> l(devM);
                        if (device.valid) { device.defaultKey = hint->key(); device.defaultName = hint->name; }
                    }
                    continue;
                }
                const auto candidates = selectCandidates(devices, hint);
                if (candidates.isEmpty()) {
                    emitDeviceError(tr(u"Нет доступного устройства вывода"));
                    nextCheck = now + kRetrySeconds;
                    continue;
                }
                switchDevice(candidates, hint);
            } catch (const std::exception& ex) {
                qWarning() << "Device watcher error:" << ex.what();
                emitDeviceError(tr(u"Ошибка наблюдения за аудиоустройством"));
                nextCheck = now + kRetrySeconds;
            }
        }
        monitor.close();
    }

    // =====================================================================
    // transport (callers hold stateM where Python did)
    // =====================================================================
    void loadLocked(const QString& path, bool autoplay, double start) {
        if (!decoder) { qCritical() << "Audio engine is not running"; return; }
        if (isOutputLost() && autoplay) { autoplay = false; notifyBlocked(); }
        int token;
        int rate;
        {
            std::lock_guard<std::recursive_mutex> l(stateM);
            token = ++generation;
            currentPath = path;
            hasPath = true;
            info.reset();
            duration = 0.0;
            status = kStatusLoading;
            desiredPlay = autoplay;
            ready = false;
            buffering = true;
            eofFlag = false;
            failed = false;
            basePos = std::max(0.0, start);
            consumed = 0;
            phase = 0.0;
            fadeRemaining = 0;
            gate = 0.0;
            stopPending = false;
            levelSlow = 0.0;
            if (!fxCarry.load()) replaceDsp();
            rate = sampleRate.load();
        }
        decoder->requestLoad(path, rate, std::max(0.0, start), token);
        qInfo().noquote() << QStringLiteral("Load request: %1 (start=%2s)").arg(path).arg(start, 0, 'f', 2);
    }

    bool maybeFinish() {
        std::lock_guard<std::recursive_mutex> l(stateM);
        if (eofFlag && ready && desiredPlay && !buffering && ring.available() <= 1 && status == kStatusPlaying) {
            status = kStatusEnded;
            ready = false;
            desiredPlay = false;
            fadeRemaining = 0;
            qInfo().noquote() << "Track ended:" << currentPath;
            return true;
        }
        return false;
    }
};

// =========================================================================
// public API
// =========================================================================
AudioEngine::AudioEngine(double speed, double volume, const QJsonObject& reverb, const QJsonObject& echo, double fadeMs)
    : d(std::make_unique<Impl>(speed, volume, reverb, echo, fadeMs)) {}

AudioEngine::~AudioEngine() { close(); }

void AudioEngine::start() {
    if (d->running) return;
    d->running = true;
    d->stopFlag = false;
    ensurePortAudio();
    {
        std::lock_guard<std::recursive_mutex> sl(d->streamM);
        auto devices = queryOutputDevices();
        if (devices.isEmpty()) {
            refreshPortAudio();
            devices = queryOutputDevices();
        }
        const auto hint = Impl::currentDefaultOutput();
        { std::lock_guard<std::mutex> l(d->devM); d->defaultOutput = hint; }
        const auto candidates = selectCandidates(devices, hint);
        if (candidates.isEmpty()) {
            d->emitDeviceError(tr(u"Системное устройство вывода не найдено"));
        } else {
            std::optional<OutputDeviceInfo> opened;
            for (const auto& info : candidates)
                if (d->tryOpenOutput(info, hint)) { opened = info; break; }
            if (!opened) {
                d->setDeviceUnavailable(tr(u"Не удалось открыть устройство вывода"));
            } else if (hint && !matchHint({*opened}, hint)) {
                d->fallbackKey = hint->key();
                d->fallbackRetryAt = monotonic() + 30.0;
            }
        }
    }
    d->decoder = std::make_unique<DecoderWorker>(d->ring, d->incoming, d->sampleRate.load());
    d->decoder->start();
    d->watcher = std::thread([this] { d->watchDevices(); });
}

void AudioEngine::close() {
    if (!d->running) return;
    d->running = false;
    d->stopFlag = true;
    d->stopCv.notify_all();
    if (d->watcher.joinable()) d->watcher.join();
    if (d->decoder) {
        d->decoder->stop();
        d->decoder->join();
        d->decoder.reset();
    }
    {
        std::lock_guard<std::recursive_mutex> sl(d->streamM);
        d->closeOutput();
    }
    qInfo() << "Audio engine stopped";
}

void AudioEngine::load(const QString& path, bool autoplay, double start) { d->loadLocked(path, autoplay, start); }

void AudioEngine::unload() {
    {
        std::lock_guard<std::recursive_mutex> l(d->stateM);
        ++d->generation;
        d->currentPath.clear();
        d->hasPath = false;
        d->info.reset();
        d->duration = 0.0;
        d->status = kStatusIdle;
        d->desiredPlay = false;
        d->ready = false;
        d->buffering = false;
        d->eofFlag = true;
        d->failed = false;
        d->basePos = 0.0;
        d->consumed = 0;
    }
    if (d->decoder) d->decoder->requestStop();
    d->ring.clear();
}

void AudioEngine::play() {
    if (d->isOutputLost()) { d->notifyBlocked(); return; }
    std::lock_guard<std::recursive_mutex> l(d->stateM);
    if (!d->hasPath) return;
    if (d->status == kStatusError) {
        d->loadLocked(d->currentPath, true, d->basePos.load());
        return;
    }
    if (d->status == kStatusEnded || (d->eofFlag && d->ring.available() == 0)) {
        d->desiredPlay = true;
        const int token = ++d->generation;
        d->basePos = 0.0;
        d->consumed = 0;
        d->ready = false;
        d->buffering = true;
        d->eofFlag = false;
        d->failed = false;
        d->status = kStatusLoading;
        if (d->decoder) d->decoder->requestSeek(0.0, token);
        return;
    }
    d->desiredPlay = true;
    d->stopPending = false;
    d->fadeRemaining = static_cast<int>(d->sampleRate.load() * 0.012);
    if (d->ready && !d->buffering) d->status = kStatusPlaying;
}

void AudioEngine::pause() {
    std::lock_guard<std::recursive_mutex> l(d->stateM);
    d->desiredPlay = false;
    if (d->status == kStatusPlaying || d->status == kStatusLoading) d->status = kStatusPaused;
}

void AudioEngine::toggle() {
    const bool playing = d->desiredPlay.load();
    if (playing) pause(); else play();
}

void AudioEngine::stop() {
    {
        std::lock_guard<std::recursive_mutex> l(d->stateM);
        if (!d->hasPath) return;
        d->stopPending = true;
        d->stopDeadline = monotonic() + d->fadeSeconds.load() + 0.4;
    }
    pause();
}

std::optional<FileSnapshot> AudioEngine::releaseFile() {
    QString path;
    bool wasPlaying;
    DecoderWorker* decoder;
    {
        std::lock_guard<std::recursive_mutex> l(d->stateM);
        if (!d->hasPath) return std::nullopt;
        path = d->currentPath;
        decoder = d->decoder.get();
        wasPlaying = d->desiredPlay.load();
    }
    if (!decoder) return std::nullopt;
    if (wasPlaying) {
        pause();
        const double deadline = monotonic() + d->fadeSeconds.load() + 0.25;
        while (d->gate.load() > 0.0 && d->ready.load() && monotonic() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    double position;
    {
        std::lock_guard<std::recursive_mutex> l(d->stateM);
        if (!d->hasPath || d->currentPath != path) return std::nullopt;
        position = d->position();
        ++d->generation;
        d->ready = false;
        d->buffering = true;
        d->eofFlag = false;
        d->status = kStatusPaused;
    }
    decoder->requestRelease()->wait(2.0);
    FileSnapshot s;
    s.path = path;
    s.position = position;
    s.playing = wasPlaying;
    return s;
}

void AudioEngine::restoreFile(const FileSnapshot& snap) {
    bool autoplay;
    {
        std::lock_guard<std::recursive_mutex> l(d->stateM);
        if (!d->hasPath || d->currentPath != snap.path) return;
        autoplay = snap.playing || d->desiredPlay.load();
    }
    load(snap.path, autoplay, snap.position);
}

void AudioEngine::setSpeed(double v) { d->speed = std::max(0.25, std::min(4.0, v)); }
void AudioEngine::setVolume(double v) { d->volume = std::max(0.0, std::min(1.0, v)); }
void AudioEngine::setFadeMs(double v) { d->fadeSeconds = std::max(0.0, std::min<double>(kMaxFadeMs, v)) / 1000.0; }
int AudioEngine::fadeMs() const { return static_cast<int>(std::lround(d->fadeSeconds.load() * 1000.0)); }
void AudioEngine::setTail(bool enabled) { d->tailEnabled = enabled; }
void AudioEngine::setFxCarry(bool enabled) { d->fxCarry = enabled; }
void AudioEngine::setFxSmooth(bool enabled) { d->fxSmooth = enabled; }

void AudioEngine::setEffects(const QJsonObject& reverb, const QJsonObject& echo) {
    std::lock_guard<std::recursive_mutex> l(d->stateM);
    d->reverbCfg = reverb;
    d->echoCfg = echo;
    auto chain = std::make_shared<DspChain>(d->sampleRate.load(), reverb, echo);
    std::shared_ptr<DspChain> old;
    {
        std::lock_guard<std::mutex> fl(d->fxM);
        old = d->fxCurrent->cur;
    }
    if (d->fxSmooth.load() && old && (old->enabled() || chain->enabled()))
        d->installFx(chain, old);
    else
        d->installFx(chain, nullptr);
}

void AudioEngine::setOutputMode(bool autoSelect, const QString& key) {
    bool changed;
    {
        std::lock_guard<std::recursive_mutex> l(d->stateM);
        changed = autoSelect != d->autoOutput.load() || (!autoSelect && key != d->manualKey);
        d->autoOutput = autoSelect;
        d->manualKey = key;
    }
    if (changed) {
        d->setLost(false);
        d->pushOutputLost({});
        d->forceCheck = true;
    }
}

void AudioEngine::setTap(TapFn tap) {
    std::shared_ptr<TapFn> owned = tap ? std::make_shared<TapFn>(std::move(tap)) : nullptr;
    std::lock_guard<std::mutex> l(d->fxM);
    d->tap.store(owned ? owned.get() : nullptr);
    if (d->tapOwned) d->retired.push_back(d->tapOwned);
    d->tapOwned = std::move(owned);
    if ((d->cbEpoch.load() & 1u) == 0) d->retired.clear();
}

void AudioEngine::invalidateOutputChoices() {
    std::lock_guard<std::mutex> l(d->choicesM);
    d->choicesStamp = 0.0;
    d->choicesCache = QJsonArray();
}

QJsonObject AudioEngine::snapshotTransport() const {
    std::lock_guard<std::recursive_mutex> l(d->stateM);
    const auto st = d->ring.stats();
    const int rate = std::max(1, d->sampleRate.load());
    const DeviceState dev = d->deviceCopy();
    QJsonObject o;
    o.insert("status", d->status);
    o.insert("position", round3(d->position()));
    o.insert("duration", round3(d->duration));
    o.insert("speed", round4(d->speed.load()));
    o.insert("volume", round4(d->volume.load()));
    o.insert("buffering", d->buffering.load());
    o.insert("buffer_seconds", round3(static_cast<double>(st.first) / rate));
    o.insert("buffer_capacity", round3(static_cast<double>(st.second) / rate));
    o.insert("device", dev.valid ? QJsonValue(dev.toJson()) : QJsonValue(QJsonValue::Null));
    o.insert("underruns", d->underruns.load());
    o.insert("xruns", d->xrun.load());
    o.insert("desired_play", d->desiredPlay.load());
    return o;
}

QJsonArray AudioEngine::outputChoices() {
    const double now = monotonic();
    {
        std::lock_guard<std::mutex> l(d->choicesM);
        if (!d->choicesCache.isEmpty() && now - d->choicesStamp < 2.0) return d->choicesCache;
    }
    QList<OutputDeviceInfo> usable;
    for (const auto& dev : queryOutputDevices())
        if (dev.maxOutputChannels > 0 && isFriendlyOutput(dev)) usable.append(dev);
    QList<OutputDeviceInfo> wasapi;
    for (const auto& dev : usable)
        if (dev.hostapi.toLower().contains(QStringLiteral("wasapi"))) wasapi.append(dev);
    if (!wasapi.isEmpty()) usable = wasapi;
    std::map<QString, OutputDeviceInfo> best;
    for (const auto& dev : usable) {
        const QString name = normalizeName(dev.name);
        auto it = best.find(name);
        if (it == best.end() || hostapiRank(dev.hostapi) < hostapiRank(it->second.hostapi)) best[name] = dev;
    }
    std::vector<OutputDeviceInfo> sorted;
    for (auto& kv : best) sorted.push_back(kv.second);
    std::stable_sort(sorted.begin(), sorted.end(), [](const OutputDeviceInfo& a, const OutputDeviceInfo& b) {
        return a.name.toCaseFolded() < b.name.toCaseFolded();
    });
    QJsonArray result;
    for (const auto& dev : sorted)
        result.append(QJsonObject{{"key", Impl::deviceKey(dev)}, {"name", dev.name}, {"api", dev.hostapi}});
    std::lock_guard<std::mutex> l(d->choicesM);
    d->choicesStamp = now;
    d->choicesCache = result;
    return result;
}

double AudioEngine::level() const {
    if (!(d->desiredPlay.load() && d->ready.load() && !d->buffering.load() && !d->failed.load())) {
        d->level = 0.0;
        d->levelHold = 0.0;
        return 0.0;
    }
    const double value = std::max(d->level.load(), d->levelHold.load());
    d->levelHold = d->level.load();
    return value;
}

QString AudioEngine::outputLost() const {
    std::lock_guard<std::mutex> l(d->lostM);
    return d->outputLost ? (d->outputLostMsg.isEmpty() ? QStringLiteral(" ") : d->outputLostMsg) : QString();
}

QString AudioEngine::currentPath() const {
    std::lock_guard<std::recursive_mutex> l(d->stateM);
    return d->hasPath ? d->currentPath : QString();
}

void AudioEngine::seek(double position) {
    int token;
    double target;
    {
        std::lock_guard<std::recursive_mutex> l(d->stateM);
        if (!d->hasPath || !d->decoder) return;
        target = std::max(0.0, position);
        if (d->duration > 0) target = std::min(target, d->duration);
        token = ++d->generation;
        d->basePos = target;
        d->consumed = 0;
        d->phase = 0.0;
        d->ready = false;
        d->buffering = true;
        d->eofFlag = false;
        d->failed = false;
        d->status = d->desiredPlay.load() ? kStatusPlaying : kStatusPaused;
    }
    d->decoder->requestSeek(target, token);
    qInfo("Seek to %.3fs", target);
}

AudioRingBuffer& AudioEngine::testRing() { return d->ring; }
void AudioEngine::testPrepare(int sampleRate, bool desiredPlay) {
    d->sampleRate = sampleRate;
    d->limiter = std::make_unique<LookaheadLimiter>(sampleRate);
    d->gainCurrent = d->volume.load();
    d->ready = true;
    d->buffering = false;
    d->desiredPlay = desiredPlay;
    d->gate = desiredPlay ? 1.0 : 0.0;
}
void AudioEngine::testSetDesired(bool desired) { d->desiredPlay = desired; }
void AudioEngine::testCallback(float* out, int frames) { d->audioCallback(out, static_cast<unsigned long>(frames), 0); }
double AudioEngine::testGate() const { return d->gate.load(); }
double AudioEngine::testPhase() const { return d->phase.load(); }
bool AudioEngine::testStopPending() const { return d->stopPending.load(); }
double AudioEngine::testBasePosition() const { return d->basePos.load(); }

std::vector<EngineEvent> AudioEngine::poll() {
    std::vector<EngineEvent> output;
    d->collectRetired();
    EngineEvent event;
    while (d->incoming.tryPop(event)) {
        const QString& k = event.kind;
        if ((k == QLatin1String("loaded") || k == QLatin1String("ready") || k == QLatin1String("eof") || k == QLatin1String("error")) &&
            event.token != d->generation.load()) {
            qDebug() << "Ignoring stale decoder event" << k << event.token;
            continue;
        }
        if (k == QLatin1String("loaded")) {
            std::lock_guard<std::recursive_mutex> l(d->stateM);
            d->info = event.info;
            d->duration = event.info ? event.info->duration : 0.0;
            output.push_back(event);
        } else if (k == QLatin1String("ready")) {
            {
                std::lock_guard<std::recursive_mutex> l(d->stateM);
                if (event.token == d->generation.load()) {
                    d->ready = true;
                    d->buffering = false;
                    d->failed = false;
                    d->status = d->desiredPlay.load() ? kStatusPlaying : kStatusPaused;
                    d->fadeRemaining = static_cast<int>(d->sampleRate.load() * 0.012);
                }
            }
            output.push_back(event);
        } else if (k == QLatin1String("eof")) {
            d->eofFlag = true;     // internal; not forwarded (Python controller ignores it)
        } else if (k == QLatin1String("error")) {
            {
                std::lock_guard<std::recursive_mutex> l(d->stateM);
                d->failed = true;
                d->ready = false;
                d->buffering = false;
                d->desiredPlay = false;
                d->status = kStatusError;
            }
            output.push_back(event);
        } else {
            output.push_back(event);
        }
    }
    if (d->stopPending.load()) {
        if (d->desiredPlay.load()) {
            d->stopPending = false;
        } else if (d->gate.load() <= 0.0 || !d->ready.load() || monotonic() >= d->stopDeadline.load()) {
            d->stopPending = false;
            seek(0.0);
        }
    }
    if (d->maybeFinish()) {
        EngineEvent e;
        e.kind = QStringLiteral("ended");
        e.token = d->generation.load();
        output.push_back(std::move(e));
    }
    // cross-fade finished: drop the old chain
    {
        std::shared_ptr<DspChain> keep;
        {
            std::lock_guard<std::mutex> l(d->fxM);
            if (d->fxCurrent && d->fxCurrent->old && d->fxDoneId.load() == d->fxCurrent->id) keep = d->fxCurrent->cur;
        }
        if (keep) d->installFx(keep, nullptr);
    }
    return output;
}

}  // namespace uni
