// Audio tests (port of the device-free parts of test_audio_quality.py / test_core.py).
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <chrono>
#include <cmath>
#include <random>
#include <thread>

#include "audio/audio_engine.h"
#include "audio/decoder.h"
#include "audio/effects.h"
#include "audio/limiter.h"
#include "audio/output_devices.h"
#include "audio/ring_buffer.h"
#include "test_harness.h"

using namespace uni;

namespace {
constexpr int SR = 48000;
constexpr int BLOCK = 1024;
constexpr double kPi = 3.14159265358979323846;

std::vector<float> sine(double amp, double seconds = 3.0, double freq = 200.0) {
    const int n = static_cast<int>(SR * seconds);
    std::vector<float> v(static_cast<size_t>(n) * 2);
    for (int i = 0; i < n; ++i) {
        const float s = static_cast<float>(amp * std::sin(2 * kPi * freq * i / SR));
        v[2 * i] = v[2 * i + 1] = s;
    }
    return v;
}

// Run the limiter block by block, flush, drop latency.
std::vector<float> runLimiter(const std::vector<float>& sig, int block = BLOCK) {
    LookaheadLimiter lim(SR);
    std::vector<float> all;
    const int frames = static_cast<int>(sig.size() / 2);
    std::vector<float> tmp(static_cast<size_t>(block) * 2);
    for (int i = 0; i < frames; i += block) {
        const int n = std::min(block, frames - i);
        lim.process(&sig[static_cast<size_t>(i) * 2], tmp.data(), n);
        all.insert(all.end(), tmp.begin(), tmp.begin() + static_cast<size_t>(n) * 2);
    }
    lim.flush(all);
    return std::vector<float>(all.begin() + static_cast<size_t>(lim.latency()) * 2, all.end());
}
float maxAbs(const std::vector<float>& v, size_t from = 0) {
    float m = 0;
    for (size_t i = from; i < v.size(); ++i) m = std::max(m, std::fabs(v[i]));
    return m;
}

struct Drive {
    std::vector<float> out, levels;
};
Drive drive(AudioEngine& e, const std::vector<float>& src, int blocks, const std::function<void(int)>& actions = {}) {
    Drive d;
    e.testRing().clear();
    size_t ptr = 0;
    const size_t total = src.size() / 2;
    for (int i = 0; i < blocks; ++i) {
        if (actions) actions(i);
        while (e.testRing().free() > BLOCK * 4 && ptr < total) {
            const size_t n = std::min<size_t>(BLOCK * 4, total - ptr);
            e.testRing().write(&src[ptr * 2], static_cast<int>(n));
            ptr += n;
        }
        std::vector<float> o(static_cast<size_t>(BLOCK) * 2, 0.0f);
        e.testCallback(o.data(), BLOCK);
        d.out.insert(d.out.end(), o.begin(), o.end());
        d.levels.push_back(static_cast<float>(e.level()));
    }
    return d;
}
std::unique_ptr<AudioEngine> makeEngine(double volume = 1.0, double fadeMs = 200.0) {
    auto e = std::make_unique<AudioEngine>(1.0, volume, QJsonObject{}, QJsonObject{}, fadeMs);
    e->testPrepare(SR, true);
    return e;
}
std::vector<float> blockEnv(const std::vector<float>& out, int blocks) {
    std::vector<float> env(blocks, 0.0f);
    for (int b = 0; b < blocks; ++b)
        for (int i = 0; i < BLOCK; ++i) env[b] = std::max(env[b], std::fabs(out[(static_cast<size_t>(b) * BLOCK + i) * 2]));
    return env;
}

QString makeWav(const QString& path, double seconds = 1.0, int rate = 44100) {
    const int n = static_cast<int>(rate * seconds);
    QByteArray pcm;
    pcm.resize(n * 4);
    auto* p = reinterpret_cast<qint16*>(pcm.data());
    for (int i = 0; i < n; ++i) {
        p[2 * i] = static_cast<qint16>(0.22 * std::sin(2 * kPi * 330 * i / rate) * 32767);
        p[2 * i + 1] = static_cast<qint16>(0.22 * std::sin(2 * kPi * 550 * i / rate) * 32767);
    }
    QByteArray h;
    auto le32 = [&](quint32 v) { for (int i = 0; i < 4; ++i) h.append(char((v >> (8 * i)) & 0xff)); };
    auto le16 = [&](quint16 v) { for (int i = 0; i < 2; ++i) h.append(char((v >> (8 * i)) & 0xff)); };
    h.append("RIFF"); le32(36 + pcm.size()); h.append("WAVEfmt "); le32(16); le16(1); le16(2); le32(rate);
    le32(rate * 4); le16(4); le16(16); h.append("data"); le32(pcm.size());
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write(h);
    f.write(pcm);
    return path;
}

bool waitEvents(EventQueue& q, int token, std::map<QString, EngineEvent>& got, const QStringList& want, int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < deadline) {
        EngineEvent e;
        if (!q.waitPop(e, 100)) continue;
        if (token < 0 || e.token == token) got[e.kind] = e;
        bool all = true;
        for (const auto& w : want) all = all && got.count(w);
        if (all) return true;
    }
    return false;
}
}  // namespace

// ---------------------------------------------------------------- ring buffer
TEST(audio_ring_wrap_peek_discard_generation) {
    AudioRingBuffer ring(8, 2);
    float a[10];
    for (int i = 0; i < 10; ++i) a[i] = static_cast<float>(i);
    CHECK(ring.write(a, 5) == 5);
    CHECK(ring.available() == 5);
    float dest[10] = {0};
    uint64_t gen = 0;
    CHECK(ring.peekInto(dest, 5, gen) == 5);
    for (int i = 0; i < 10; ++i) CHECK(dest[i] == a[i]);
    CHECK(ring.discard(3, gen));
    CHECK(ring.available() == 2);
    ring.clear();
    CHECK(ring.available() == 0);
    float ones[16];
    for (float& f : ones) f = 1.0f;
    CHECK(ring.write(ones, 8) == 8);
    CHECK(ring.available() == 8);
    CHECK(ring.write(ones, 1) == 0);
    // wrap-around content
    ring.clear();
    CHECK(ring.write(a, 5) == 5);
    CHECK(ring.readInto(dest, 4) == 4);
    float b[12];
    for (int i = 0; i < 12; ++i) b[i] = 100.0f + i;
    CHECK(ring.write(b, 6) == 6);
    CHECK(ring.readInto(dest, 1) == 1);
    CHECK(dest[0] == 8.0f);
    float out2[14];
    CHECK(ring.readInto(out2, 6) == 6);
    for (int i = 0; i < 12; ++i) CHECK(out2[i] == b[i]);
}

TEST(audio_ring_flush_invalidates_inflight_peek) {
    AudioRingBuffer ring(16, 2);
    float ones[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    ring.write(ones, 4);
    float dest[8];
    uint64_t gen;
    ring.peekInto(dest, 4, gen);
    ring.clear();
    CHECK(!ring.discard(4, gen));
}

// ---------------------------------------------------------------- limiter
TEST(audio_limiter_never_exceeds_ceiling_and_keeps_length) {
    const auto loud = sine(1.8);
    const auto out = runLimiter(loud);
    CHECK(out.size() == loud.size());
    CHECK(maxAbs(out) <= 0.99f + 1e-6f);
}
TEST(audio_limiter_quiet_signal_bit_exact) {
    std::mt19937 rng(3);
    std::normal_distribution<float> nd(0.0f, 0.5f);
    std::vector<float> quiet(SR * 2);
    for (auto& v : quiet) v = std::max(-0.9f, std::min(0.9f, nd(rng)));
    const auto out = runLimiter(quiet);
    CHECK(out == quiet);
}
TEST(audio_limiter_block_size_independent) {
    const auto loud = sine(1.5, 1.5);
    const auto a = runLimiter(loud, 1024), b = runLimiter(loud, 333);
    CHECK(a.size() == b.size());
    float d = 0;
    for (size_t i = 0; i < a.size(); ++i) d = std::max(d, std::fabs(a[i] - b[i]));
    CHECK(d < 1e-6f);
}
TEST(audio_limiter_spike_is_ramped) {
    std::vector<float> spike(static_cast<size_t>(SR / 2) * 2, 0.0f);
    for (int i = 9000; i < 11000; ++i) spike[2 * i] += 0.3f, spike[2 * i + 1] += 0.3f;
    spike[2 * 10000] = spike[2 * 10000 + 1] = 3.0f;
    const auto out = runLimiter(spike);
    CHECK(maxAbs(out) <= 0.99f + 1e-6f);
    double before = 0, after = 0;
    for (int i = 9900; i < 9990; ++i) before += out[2 * i];
    for (int i = 10010; i < 10100; ++i) after += out[2 * i];
    CHECK(before / 90 < 0.3);
    CHECK(after / 90 < 0.3);
}
TEST(audio_limiter_in_range_untouched) {
    const auto loud = sine(0.985, 1.0, 80.0);
    CHECK(runLimiter(loud) == loud);
}
TEST(audio_limiter_gain_recovers) {
    auto sig = sine(0.5, 2.0);
    sig[2000] = sig[2001] = 4.0f;
    const auto out = runLimiter(sig);
    float d = 0;
    for (size_t i = out.size() - 8000; i < out.size(); ++i) d = std::max(d, std::fabs(out[i] - sig[i]));
    CHECK(d < 1e-4f);
}
TEST(audio_limiter_nonfinite_input_is_safe) {
    LookaheadLimiter lim(SR);
    std::vector<float> in(2048, 0.1f), out(2048);
    in[10] = std::nanf("");
    in[20] = INFINITY;
    lim.process(in.data(), out.data(), 1024);
    CHECK(maxAbs(out) <= 0.99f + 1e-6f);
    for (float v : out) CHECK(std::isfinite(v));
}

// ---------------------------------------------------------------- effects
TEST(audio_dsp_chain_processes_stereo) {
    QJsonObject rv{{"enabled", true}, {"room_size", 0.58}, {"damping", 0.45}, {"wet_level", 0.3}, {"dry_level", 0.8}, {"width", 1.0}};
    QJsonObject ec{{"enabled", true}, {"delay_seconds", 0.28}, {"feedback", 0.3}, {"mix", 0.2}};
    DspChain chain(48000, rv, ec);
    CHECK(chain.enabled());
    std::vector<float> a(2048, 0.0f);
    a[20] = 0.5f;
    chain.process(a.data(), 1024);
    double energy = 0;
    for (float v : a) { CHECK(std::isfinite(v)); energy += std::fabs(v); }
    CHECK(energy > 0.0);
    std::vector<float> z(2 * 4096, 0.0f);   // tail keeps ringing after the impulse
    chain.process(z.data(), 4096);
    CHECK(maxAbs(z) > 1e-5f);
}
TEST(audio_dsp_disabled_chain_is_noop) {
    DspChain chain(48000, QJsonObject{{"enabled", false}}, QJsonObject{{"enabled", false}});
    CHECK(!chain.enabled());
    std::vector<float> a(128, 1.0f);
    chain.process(a.data(), 64);
    for (float v : a) CHECK(v == 1.0f);
}
TEST(audio_dsp_echo_delays_impulse) {
    DspChain chain(48000, QJsonObject{}, QJsonObject{{"enabled", true}, {"delay_seconds", 0.1}, {"feedback", 0.5}, {"mix", 0.5}});
    std::vector<float> a(2 * 10000, 0.0f);
    a[0] = a[1] = 1.0f;
    chain.process(a.data(), 10000);
    CHECK_NEAR(a[0], 0.5, 1e-6);
    CHECK_NEAR(a[2 * 4800], 0.5, 1e-6);
    CHECK_NEAR(a[2 * 9600], 0.25, 1e-6);
}

// ---------------------------------------------------------------- engine callback (no device)
TEST(audio_engine_loud_track_limited_not_clipped) {
    auto e = makeEngine();
    const auto d = drive(*e, sine(1.6), 60);
    CHECK(maxAbs(d.out) <= 0.99f + 1e-6f);
    int flat = 0, cnt = 0;
    for (size_t i = SR / 2; i < d.out.size() / 2; ++i, ++cnt) flat += std::fabs(d.out[2 * i]) >= 0.989f;
    CHECK(static_cast<double>(flat) / cnt < 0.03);
}
TEST(audio_engine_pause_fades_and_resume_fades_in) {
    auto e = makeEngine(1.0, 200.0);
    const auto src = sine(0.5, 4.0);
    const auto d = drive(*e, src, 80, [&](int i) {
        if (i == 20) e->testSetDesired(false);
        if (i == 50) e->testSetDesired(true);
    });
    const auto env = blockEnv(d.out, 80);
    CHECK_NEAR(env[10], 0.5, 0.01);
    for (int i = 21; i < 29; ++i) CHECK(env[i + 1] - env[i] <= 1e-6);
    CHECK(env[22] < 0.5f);
    CHECK(env[35] == 0.0f);
    for (int i = 50; i < 59; ++i) CHECK(env[i + 1] - env[i] >= -1e-6);
    CHECK_NEAR(env[70], 0.5, 0.01);
    float natural = 0, step = 0;
    for (size_t i = 1; i < src.size() / 2; ++i) natural = std::max(natural, std::fabs(src[2 * i] - src[2 * (i - 1)]));
    for (size_t i = 1; i < d.out.size() / 2; ++i) step = std::max(step, std::fabs(d.out[2 * i] - d.out[2 * (i - 1)]));
    CHECK(step <= natural * 1.05f);
}
TEST(audio_engine_treble_survives_speed_change) {
    auto e = makeEngine();
    const int n = SR * 6;
    std::vector<float> src(static_cast<size_t>(n) * 2);
    for (int i = 0; i < n; ++i) src[2 * i] = src[2 * i + 1] = static_cast<float>(0.5 * std::sin(2 * kPi * 12000.0 * i / SR));
    e->testRing().clear();
    size_t ptr = 0;
    float lastPeak = 0;
    for (int i = 0; i < 14; ++i) {
        e->setSpeed(i >= 3 && i < 6 ? 0.93 : 1.0);
        while (e->testRing().free() > BLOCK * 4 && ptr < static_cast<size_t>(n)) {
            const size_t k = std::min<size_t>(BLOCK * 4, n - ptr);
            e->testRing().write(&src[ptr * 2], static_cast<int>(k));
            ptr += k;
        }
        std::vector<float> o(BLOCK * 2, 0.0f);
        e->testCallback(o.data(), BLOCK);
        lastPeak = 0;
        for (int j = 300; j < BLOCK; ++j) lastPeak = std::max(lastPeak, std::fabs(o[2 * j]));
    }
    CHECK_NEAR(lastPeak, 0.5, 0.005);
    CHECK(e->testPhase() == 0.0);
}
TEST(audio_engine_varispeed_consumes_proportionally) {
    auto e = makeEngine();
    e->setSpeed(2.0);
    const auto src = sine(0.3, 2.0);
    e->testRing().clear();
    e->testRing().write(src.data(), 20000);
    std::vector<float> o(BLOCK * 2);
    e->testCallback(o.data(), BLOCK);
    CHECK(e->testRing().available() == 20000 - 2 * BLOCK);
}
TEST(audio_engine_zero_fade_cuts_immediately) {
    auto e = makeEngine(1.0, 0.0);
    const auto d = drive(*e, sine(0.5), 30, [&](int i) { if (i == 10) e->testSetDesired(false); });
    CHECK(blockEnv(d.out, 30)[12] == 0.0f);
}
TEST(audio_engine_meter_reacts_to_beats) {
    std::mt19937 rng(0);
    std::normal_distribution<float> nd(0.0f, 0.22f);
    std::vector<float> bed(static_cast<size_t>(SR) * 5 * 2);
    for (auto& v : bed) v = nd(rng);
    auto beats = bed;
    for (int k = 0; k < 10; ++k) {
        const int start = static_cast<int>(k * 0.5 * SR), n = static_cast<int>(0.12 * SR);
        for (int i = 0; i < n; ++i) {
            const double tt = static_cast<double>(i) / SR;
            const float hit = static_cast<float>(0.55 * std::sin(2 * kPi * 60 * tt) * std::exp(-tt * 25));
            beats[2 * (start + i)] += hit;
            beats[2 * (start + i) + 1] += hit;
        }
    }
    for (auto& v : beats) v = std::max(-0.98f, std::min(0.98f, v));
    const int blocks = SR * 5 / BLOCK - 6;
    auto e1 = makeEngine(), e2 = makeEngine();
    const auto flat = drive(*e1, bed, blocks), hits = drive(*e2, beats, blocks);
    float fmax = 0, hmax = 0, hmin = 1;
    for (size_t i = 60; i < flat.levels.size(); ++i) {
        fmax = std::max(fmax, flat.levels[i]);
        hmax = std::max(hmax, hits.levels[i]);
        hmin = std::min(hmin, hits.levels[i]);
    }
    CHECK(fmax < 0.5f);
    CHECK(hmax > 0.6f);
    CHECK(hmax - hmin > 0.35f);
}
TEST(audio_engine_meter_zero_for_silence) {
    auto e = makeEngine();
    const auto d = drive(*e, std::vector<float>(static_cast<size_t>(SR) * 4, 0.0f), 30);
    float m = 0;
    for (float v : d.levels) m = std::max(m, v);
    CHECK(m == 0.0f);
}
TEST(audio_engine_no_device_start_is_safe) {
    AudioEngine e(1.0, 0.8, QJsonObject{}, QJsonObject{}, 180);
    e.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    e.poll();
    const QJsonObject t = e.snapshotTransport();
    CHECK(t.contains("status") && t.contains("device") && t.contains("desired_play"));
    e.outputChoices();
    e.close();
}

// ---------------------------------------------------------------- output devices
static QList<OutputDeviceInfo> testDevices() {
    auto mk = [](int i, const char* n, const char* api, double rate) {
        OutputDeviceInfo d;
        d.index = i; d.name = n; d.hostapi = api; d.maxOutputChannels = 2; d.defaultSamplerate = rate;
        return d;
    };
    return {mk(3, "Speakers (Realtek)", "MME", 44100), mk(7, "Headphones (JBL Tune)", "Windows DirectSound", 48000),
            mk(11, "Headphones (JBL Tune)", "Windows WASAPI", 44100), mk(12, "Speakers (Realtek)", "Windows WASAPI", 48000)};
}
TEST(audio_devices_hint_prefers_wasapi_and_keeps_key) {
    detail::rankWindowsOverride() = true;
    DefaultOutput hint{"Headphones (JBL Tune)", "{endpoint-1}", "coreaudio"};
    const auto c = selectCandidates(testDevices(), hint, 3, QString());
    CHECK(c.size() == 4);
    CHECK(c[0].index == 11);
    CHECK(c[0].hostapi == "Windows WASAPI");
    CHECK(c[0].defaultKey == hint.key());
    CHECK(c[1].index == 3);
    detail::rankWindowsOverride().reset();
}
TEST(audio_devices_override_and_unknown_hint) {
    detail::rankWindowsOverride() = true;
    const auto devices = testDevices();
    const auto o = selectCandidates(devices, std::nullopt, std::nullopt, QStringLiteral("12"));
    CHECK(o.size() == 1 && o[0].index == 12);
    const auto m = selectCandidates(devices, DefaultOutput{"USB DAC", "", ""}, 3, QString());
    CHECK(m.size() == devices.size());
    CHECK(m[0].index == 3);
    detail::rankWindowsOverride().reset();
}
TEST(audio_devices_no_devices_empty) {
    CHECK(selectCandidates({}, DefaultOutput{"Any", "", ""}, std::nullopt, QString()).isEmpty());
}

// ---------------------------------------------------------------- decoder
namespace {
struct DecFixture {
    AudioRingBuffer ring{48000 * 3, 2};
    EventQueue events;
    DecoderWorker dec{ring, events, 48000};
    DecFixture() { dec.start(); }
    ~DecFixture() { dec.stop(); dec.join(); }
};
TrackInfo fakeInfo(const QString& p) {
    TrackInfo t;
    t.path = p;
    t.title = QStringLiteral("t");
    return t;
}
}  // namespace

TEST(audio_decoder_streams_wav_into_ring) {
    QTemporaryDir tmp;
    const QString path = makeWav(tmp.filePath("stream.wav"), 1.5);
    DecFixture f;
    f.dec.setInfoReader(fakeInfo);
    f.dec.requestLoad(path, 48000, 0.0, 7);
    std::map<QString, EngineEvent> got;
    CHECK(waitEvents(f.events, 7, got, {"loaded", "ready"}, 5000));
    CHECK(got.count("loaded") && got["loaded"].info);
    CHECK(f.ring.available() > 0);
    std::vector<float> dest(4096);
    const int n = f.ring.readInto(dest.data(), 2048);
    CHECK(n > 0);
    CHECK(maxAbs(dest) > 0.01f);
    // EOF arrives after the resampler flush; total length ~1.5 s at 48 kHz
    CHECK(waitEvents(f.events, 7, got, {"eof"}, 5000));
    const int total = n + f.ring.available();
    CHECK(std::abs(total - 72000) < 400);
}
TEST(audio_decoder_seek_trims_to_target) {
    QTemporaryDir tmp;
    const QString path = makeWav(tmp.filePath("seek.wav"), 2.0);
    DecFixture f;
    f.dec.setInfoReader(fakeInfo);
    f.dec.requestLoad(path, 48000, 0.0, 1);
    std::map<QString, EngineEvent> got;
    CHECK(waitEvents(f.events, 1, got, {"ready"}, 5000));
    f.dec.requestSeek(1.5, 2);
    CHECK(waitEvents(f.events, 2, got, {"eof"}, 5000));
    CHECK(std::abs(f.ring.available() - 24000) < 600);
}
TEST(audio_decoder_start_offset_and_release) {
    QTemporaryDir tmp;
    const QString path = makeWav(tmp.filePath("start.wav"), 2.0);
    DecFixture f;
    f.dec.setInfoReader(fakeInfo);
    f.dec.requestLoad(path, 48000, 1.0, 5);
    std::map<QString, EngineEvent> got;
    CHECK(waitEvents(f.events, 5, got, {"eof"}, 5000));
    CHECK(std::abs(f.ring.available() - 48000) < 600);
    auto h = f.dec.requestRelease();
    CHECK(h->wait(2.0));
    CHECK(f.ring.available() == 0);
    CHECK(f.dec.currentPath().isEmpty());
}
TEST(audio_decoder_corrupt_file_reports_error) {
    QTemporaryDir tmp;
    const QString path = tmp.filePath("corrupt.wav");
    QFile f0(path);
    f0.open(QIODevice::WriteOnly);
    f0.write(QByteArray(1024, '\0'));
    f0.close();
    DecFixture f;
    f.dec.setInfoReader(fakeInfo);
    f.dec.requestLoad(path, 48000, 0.0, 3);
    std::map<QString, EngineEvent> got;
    CHECK(waitEvents(f.events, 3, got, {"error"}, 5000));
    CHECK(got["error"].token == 3);
    CHECK(!got["error"].data.value("message").toString().isEmpty());
}
TEST(audio_decoder_missing_file_friendly_error) {
    DecFixture f;
    f.dec.setInfoReader(fakeInfo);
    f.dec.requestLoad(QStringLiteral("/nonexistent/dir/nofile.mp3"), 48000, 0.0, 4);
    std::map<QString, EngineEvent> got;
    CHECK(waitEvents(f.events, 4, got, {"error"}, 5000));
    CHECK(got["error"].data.value("message").toString().contains(QStringLiteral("nofile.mp3")));
}
