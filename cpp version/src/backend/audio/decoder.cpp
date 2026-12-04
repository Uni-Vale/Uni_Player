#include "audio/decoder.h"

#include <QDebug>
#include <QFileInfo>
#include <QRegularExpression>
#include <cmath>
#include <cstring>
#include <vector>

#include "common/i18n.h"
#include "media/metadata.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace uni {
namespace {

constexpr double kPrebufferSeconds = 0.30;
constexpr int kFullWaitMs = 20;
constexpr int kIdleWaitMs = 200;
constexpr int kChunkReserveFrames = 16384;
constexpr int kMaxBadPackets = 200;

enum class OpenFail { None, NoAudio, Av };

QString baseName(const QString& path) {
    if (path.isEmpty()) return {};
    const QStringList parts = path.split(QRegularExpression(QStringLiteral("[\\\\/]")));
    return parts.isEmpty() ? QString() : parts.last();
}

QString avText(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof buf);
    return QString::fromUtf8(buf);
}

QString friendlyError(int err, OpenFail kind, const QString& path) {
    using i18n::tr;
    if (kind == OpenFail::NoAudio) return tr(QStringLiteral("В файле нет аудиодорожки"));
    if (err == AVERROR(ENOENT)) {
        const QString name = baseName(path);
        return name.isEmpty() ? tr(QStringLiteral("Файл не найден"))
                              : tr(QStringLiteral("Файл не найден: {name}"), {{"name", name}});
    }
    if (err == AVERROR(EACCES) || err == AVERROR(EPERM)) {
        const QString name = baseName(path);
        return name.isEmpty() ? tr(QStringLiteral("Нет доступа к файлу"))
                              : tr(QStringLiteral("Нет доступа к файлу: {name}"), {{"name", name}});
    }
    QString text = avText(err);
    if (text.isEmpty()) text = QStringLiteral("AVError %1").arg(err);
    const QString lower = text.toLower();
    if (err == AVERROR_INVALIDDATA || lower.contains(QStringLiteral("invalid")) || lower.contains(QStringLiteral("decoder")))
        return tr(QStringLiteral("Файл повреждён или формат не поддерживается"));
    return tr(QStringLiteral("Не удалось открыть файл: {error}"), {{"error", text}});
}

struct Cmd {
    enum Type { Load, Seek, Stop, Release } type = Stop;
    QString path;
    int rate = 48000;
    double pos = 0.0;
    int token = 0;
    std::shared_ptr<ReleaseHandle> handle;
};

}  // namespace

struct DecoderWorker::Impl {
    AudioRingBuffer& ring;
    EventQueue& events;
    int sampleRate;
    int prebuffer;

    std::mutex cmdM;
    std::condition_variable cv;
    std::deque<Cmd> cmds;
    std::atomic<bool> stopFlag{false};
    std::atomic<bool> cmdPending{false};
    std::thread th;

    mutable std::mutex pathM;
    QString currentPath;
    std::atomic<bool> eof{true};
    std::mutex infoM;
    std::function<TrackInfo(const QString&)> infoReader;

    AVFormatContext* fmt = nullptr;
    AVCodecContext* cctx = nullptr;
    AVStream* stream = nullptr;
    SwrContext* swr = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;
    int swrFormat = -1, swrRate = 0, swrChannels = 0;
    std::vector<float> outbuf;

    bool readySent = false, eofSent = false;
    bool hasSeekTarget = false;
    double seekTarget = 0.0;
    double pendingStart = 0.0;
    int token = 0;
    qint64 trimRemaining = 0;
    int badPackets = 0;

    Impl(AudioRingBuffer& r, EventQueue& e, int sr)
        : ring(r), events(e), sampleRate(sr), prebuffer(std::max(1, static_cast<int>(sr * kPrebufferSeconds))) {}

    // ---------------- commands ----------------
    void post(Cmd c) {
        {
            std::lock_guard<std::mutex> l(cmdM);
            cmds.push_back(std::move(c));
            cmdPending = true;
        }
        cv.notify_all();
    }
    bool popCmd(Cmd& out) {
        std::lock_guard<std::mutex> l(cmdM);
        if (cmds.empty()) { cmdPending = false; return false; }
        out = std::move(cmds.front());
        cmds.pop_front();
        cmdPending = !cmds.empty();
        return true;
    }
    // Sleep up to `ms`, returning early when a command arrives or stop is requested.
    void sleepFor(int ms) {
        std::unique_lock<std::mutex> l(cmdM);
        cv.wait_for(l, std::chrono::milliseconds(ms), [&] { return !cmds.empty() || stopFlag.load(); });
    }

    void run() {
        qDebug() << "Decoder worker started at" << sampleRate << "Hz";
        try {
            while (!stopFlag) {
                if (!fmt) {
                    sleepFor(kIdleWaitMs);
                    Cmd c;
                    if (popCmd(c)) handle(c);
                    continue;
                }
                drainCommands();
                if (!fmt) continue;
                pump();
            }
        } catch (const std::exception& ex) {
            qWarning() << "Unhandled decoder error:" << ex.what();
            EngineEvent e;
            e.kind = QStringLiteral("error");
            e.data = QJsonObject{{"message", i18n::tr(QStringLiteral("Внутренняя ошибка декодера"))}};
            e.token = token;
            events.push(std::move(e));
        }
        closeStream();
        qDebug() << "Decoder worker stopped";
    }

    void drainCommands() {
        while (!stopFlag) {
            Cmd c;
            if (!popCmd(c)) return;
            handle(c);
            if (!fmt) return;
        }
    }

    void handle(const Cmd& c) {
        switch (c.type) {
        case Cmd::Load: load(c); break;
        case Cmd::Seek:
            if (fmt) {
                if (!seekTo(c.pos, c.token)) fail(i18n::tr(QStringLiteral("Не удалось перемотать: {error}"), {{"error", QStringLiteral("seek")}}));
            } else {
                pendingStart = c.pos;
                token = c.token;
            }
            break;
        case Cmd::Stop: closeStream(); ring.clear(); break;
        case Cmd::Release:
            closeStream();
            ring.clear();
            if (c.handle) c.handle->signal();
            break;
        }
    }

    void push(const QString& kind, const QJsonObject& data = {}, std::shared_ptr<TrackInfo> info = nullptr) {
        EngineEvent e;
        e.kind = kind;
        e.data = data;
        e.info = std::move(info);
        e.token = token;
        events.push(std::move(e));
    }

    // ---------------- open / close ----------------
    void closeStream() {
        if (swr) swr_free(&swr);
        swrFormat = -1;
        if (frame) av_frame_free(&frame);
        if (pkt) av_packet_free(&pkt);
        if (cctx) avcodec_free_context(&cctx);
        if (fmt) avformat_close_input(&fmt);
        stream = nullptr;
        { std::lock_guard<std::mutex> l(pathM); currentPath.clear(); }
        eof = true;
    }

    // Returns 0 on success; on failure sets kind/err.
    int openStream(const QString& path, OpenFail& kind) {
        kind = OpenFail::Av;
        const QByteArray utf8 = path.toUtf8();
        int r = avformat_open_input(&fmt, utf8.constData(), nullptr, nullptr);
        if (r < 0) { fmt = nullptr; return r; }
        r = avformat_find_stream_info(fmt, nullptr);
        if (r < 0) return r;
        int idx = -1;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO &&
                !(fmt->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC)) { idx = static_cast<int>(i); break; }
        }
        if (idx < 0) { kind = OpenFail::NoAudio; return AVERROR_STREAM_NOT_FOUND; }
        for (unsigned i = 0; i < fmt->nb_streams; ++i)
            if (static_cast<int>(i) != idx) fmt->streams[i]->discard = AVDISCARD_ALL;
        stream = fmt->streams[idx];
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!codec) return AVERROR_DECODER_NOT_FOUND;
        cctx = avcodec_alloc_context3(codec);
        if (!cctx) return AVERROR(ENOMEM);
        r = avcodec_parameters_to_context(cctx, stream->codecpar);
        if (r < 0) return r;
        cctx->pkt_timebase = stream->time_base;
        r = avcodec_open2(cctx, codec, nullptr);
        if (r < 0) return r;
        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        if (!pkt || !frame) return AVERROR(ENOMEM);
        { std::lock_guard<std::mutex> l(pathM); currentPath = path; }
        kind = OpenFail::None;
        return 0;
    }

    void load(const Cmd& cmd) {
        closeStream();
        ring.clear();
        eof = false;
        readySent = eofSent = false;
        hasSeekTarget = false;
        pendingStart = std::max(0.0, cmd.pos);
        token = cmd.token;
        badPackets = 0;
        trimRemaining = 0;

        std::shared_ptr<TrackInfo> info;
        try {
            std::function<TrackInfo(const QString&)> reader;
            { std::lock_guard<std::mutex> l(infoM); reader = infoReader; }
            info = std::make_shared<TrackInfo>(reader ? reader(cmd.path) : readTrackInfo(cmd.path, true));
        } catch (const std::exception& ex) {
            qWarning() << "Cannot read media metadata for" << cmd.path << ":" << ex.what();
        } catch (...) {}

        OpenFail kind = OpenFail::None;
        const int r = openStream(cmd.path, kind);
        if (r < 0) {
            qWarning() << "Cannot open media" << cmd.path << ":" << avText(r);
            fail(friendlyError(r, kind, cmd.path));
            return;
        }
        sampleRate = cmd.rate;
        prebuffer = std::max(1, static_cast<int>(sampleRate * kPrebufferSeconds));
        eof = false;
        if (pendingStart > 0.001) {
            if (!seekTo(pendingStart, token)) {
                fail(i18n::tr(QStringLiteral("Не удалось перемотать: {error}"), {{"error", QStringLiteral("seek")}}));
                return;
            }
        } else {
            hasSeekTarget = false;
        }
        if (!info) {
            info = std::make_shared<TrackInfo>();
            info->path = cmd.path;
            info->title = QFileInfo(cmd.path).completeBaseName();
        }
        qInfo().noquote() << "Decoding" << baseName(cmd.path) << "|" << info->codec << info->sampleRate << "Hz"
                          << info->channels << "ch" << info->container;
        push(QStringLiteral("loaded"), {}, info);
    }

    void resetDecoding() {
        if (swr) swr_free(&swr);
        swrFormat = -1;
        trimRemaining = 0;
        badPackets = 0;
        if (cctx) avcodec_flush_buffers(cctx);
    }

    bool seekTo(double position, int tok) {
        position = std::max(0.0, position);
        token = tok;
        ring.clear();
        eof = false;
        eofSent = false;
        readySent = false;
        hasSeekTarget = true;
        seekTarget = position;
        pendingStart = position;
        const int64_t ts = static_cast<int64_t>(position * AV_TIME_BASE);
        if (av_seek_frame(fmt, -1, ts, AVSEEK_FLAG_BACKWARD) < 0) {
            // Some streams reject a seek; decode from the start and trim up to the target instead.
            qDebug() << "Container seek failed; reopening";
            const QString path = [&] { std::lock_guard<std::mutex> l(pathM); return currentPath; }();
            closeStream();
            OpenFail kind;
            if (path.isEmpty() || openStream(path, kind) < 0) return false;
            eof = false;
            resetDecoding();
            return true;
        }
        resetDecoding();
        qDebug("Seek to %.3f s", position);
        return true;
    }

    // ---------------- decoding ----------------
    void pump() {
        if (!fmt) return;
        if (eof) {
            if (!readySent) { readySent = true; push(QStringLiteral("ready")); }
            if (!eofSent) { eofSent = true; push(QStringLiteral("eof")); }
            sleepFor(kIdleWaitMs);
            Cmd c;
            if (popCmd(c)) handle(c);
            return;
        }
        if (!readySent && ring.available() >= prebuffer) { readySent = true; push(QStringLiteral("ready")); }
        if (ring.free() < kChunkReserveFrames) { sleepFor(kFullWaitMs); return; }

        int r;
        for (;;) {
            r = av_read_frame(fmt, pkt);
            if (r < 0) break;
            if (pkt->stream_index == stream->index) break;
            av_packet_unref(pkt);
        }
        if (r == AVERROR_EOF) { finishStream(); return; }
        if (r < 0) {
            qWarning() << "Demux error:" << avText(r);
            fail(i18n::tr(QStringLiteral("Ошибка чтения файла: {error}"), {{"error", avText(r)}}));
            return;
        }
        r = avcodec_send_packet(cctx, pkt);
        av_packet_unref(pkt);
        if (r < 0 && r != AVERROR(EAGAIN)) {
            if (r == AVERROR_EOF) { finishStream(); return; }
            if (++badPackets > kMaxBadPackets || r != AVERROR_INVALIDDATA) {
                qWarning() << "Decode error:" << avText(r);
                fail(i18n::tr(QStringLiteral("Ошибка декодирования: {error}"), {{"error", avText(r)}}));
                return;
            }
            return;  // skip a damaged packet
        }
        badPackets = 0;
        receiveFrames();
        if (!hasSeekTarget && !readySent && ring.available() >= prebuffer) {
            readySent = true;
            push(QStringLiteral("ready"));
        }
    }

    void receiveFrames() {
        while (!stopFlag) {
            const int r = avcodec_receive_frame(cctx, frame);
            if (r < 0) break;
            consume(frame);
            av_frame_unref(frame);
            if (cmdPending) break;
        }
    }

    bool ensureResampler(const AVFrame* f) {
        const int channels = f->ch_layout.nb_channels;
        if (swr && swrFormat == f->format && swrRate == f->sample_rate && swrChannels == channels) return true;
        if (swr) swr_free(&swr);
        AVChannelLayout in{}, out{};
        if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || !av_channel_layout_check(&f->ch_layout))
            av_channel_layout_default(&in, std::max(1, channels));
        else
            av_channel_layout_copy(&in, &f->ch_layout);
        av_channel_layout_from_mask(&out, AV_CH_LAYOUT_STEREO);
        int r = swr_alloc_set_opts2(&swr, &out, AV_SAMPLE_FMT_FLT, sampleRate, &in, static_cast<AVSampleFormat>(f->format),
                                    f->sample_rate, 0, nullptr);
        if (r >= 0) r = swr_init(swr);
        av_channel_layout_uninit(&in);
        av_channel_layout_uninit(&out);
        if (r < 0) {
            qWarning() << "Resampler init failed:" << avText(r);
            if (swr) swr_free(&swr);
            return false;
        }
        swrFormat = f->format;
        swrRate = f->sample_rate;
        swrChannels = channels;
        return true;
    }

    void consume(const AVFrame* f) {
        if (f->nb_samples <= 0) return;
        if (hasSeekTarget) {
            const int64_t ts = f->best_effort_timestamp;
            if (ts == AV_NOPTS_VALUE) {
                hasSeekTarget = false;
            } else {
                const double ft = static_cast<double>(ts) * av_q2d(stream->time_base);
                const double end = ft + static_cast<double>(f->nb_samples) / std::max(1, f->sample_rate);
                if (end <= seekTarget + 1e-4) return;
                if (ft < seekTarget) trimRemaining = std::llround((seekTarget - ft) * sampleRate);
                hasSeekTarget = false;
            }
        }
        if (!ensureResampler(f)) return;
        const int maxOut = std::max(swr_get_out_samples(swr, f->nb_samples), 0) + 64;
        if (outbuf.size() < static_cast<size_t>(maxOut) * 2) outbuf.resize(static_cast<size_t>(maxOut) * 2);
        uint8_t* outp = reinterpret_cast<uint8_t*>(outbuf.data());
        const int n = swr_convert(swr, &outp, maxOut, const_cast<const uint8_t**>(f->extended_data), f->nb_samples);
        if (n <= 0) return;
        pushSamples(outbuf.data(), n);
    }

    void pushSamples(const float* samples, int total) {
        if (trimRemaining > 0) {
            const int skip = static_cast<int>(std::min<qint64>(trimRemaining, total));
            trimRemaining -= skip;
            samples += static_cast<size_t>(skip) * 2;
            total -= skip;
        }
        int offset = 0;
        while (offset < total && !stopFlag) {
            const int w = ring.write(samples + static_cast<size_t>(offset) * 2, total - offset);
            if (w <= 0) {
                sleepFor(kFullWaitMs);
                if (cmdPending) return;  // a seek/stop/release interrupted our write: drop the rest
                continue;
            }
            offset += w;
        }
    }

    void flushResampler() {
        if (!swr) return;
        for (int guard = 0; guard < 64 && !stopFlag; ++guard) {
            const int maxOut = std::max(swr_get_out_samples(swr, 0), 0) + 4096;
            if (outbuf.size() < static_cast<size_t>(maxOut) * 2) outbuf.resize(static_cast<size_t>(maxOut) * 2);
            uint8_t* outp = reinterpret_cast<uint8_t*>(outbuf.data());
            const int n = swr_convert(swr, &outp, maxOut, nullptr, 0);
            if (n <= 0) break;
            pushSamples(outbuf.data(), n);
        }
    }

    void finishStream() {
        if (cctx) {
            avcodec_send_packet(cctx, nullptr);
            receiveFrames();
        }
        flushResampler();
        eof = true;
        if (!readySent) { readySent = true; push(QStringLiteral("ready")); }
        if (!eofSent) { eofSent = true; push(QStringLiteral("eof")); }
    }

    void fail(const QString& message) {
        closeStream();
        ring.clear();
        eof = true;
        readySent = true;
        eofSent = true;
        push(QStringLiteral("error"), QJsonObject{{"message", message}});
    }
};

DecoderWorker::DecoderWorker(AudioRingBuffer& ring, EventQueue& events, int sampleRate)
    : d(std::make_unique<Impl>(ring, events, sampleRate)) {}

DecoderWorker::~DecoderWorker() {
    stop();
    join();
}

void DecoderWorker::start() {
    if (d->th.joinable()) return;
    d->th = std::thread([this] { d->run(); });
}

void DecoderWorker::stop() {
    d->stopFlag = true;
    d->cv.notify_all();
    requestStop();
}

void DecoderWorker::join(int) {
    if (d->th.joinable() && d->th.get_id() != std::this_thread::get_id()) d->th.join();
}

void DecoderWorker::requestLoad(const QString& path, int sampleRate, double start, int token) {
    Cmd c;
    c.type = Cmd::Load;
    c.path = path;
    c.rate = sampleRate;
    c.pos = std::max(0.0, start);
    c.token = token;
    d->post(std::move(c));
}

void DecoderWorker::requestSeek(double position, int token) {
    Cmd c;
    c.type = Cmd::Seek;
    c.pos = std::max(0.0, position);
    c.token = token;
    d->post(std::move(c));
}

void DecoderWorker::requestStop() {
    Cmd c;
    c.type = Cmd::Stop;
    d->post(std::move(c));
}

std::shared_ptr<ReleaseHandle> DecoderWorker::requestRelease() {
    Cmd c;
    c.type = Cmd::Release;
    c.handle = std::make_shared<ReleaseHandle>();
    auto h = c.handle;
    d->post(std::move(c));
    return h;
}

QString DecoderWorker::currentPath() const {
    std::lock_guard<std::mutex> l(d->pathM);
    return d->currentPath;
}

bool DecoderWorker::eof() const { return d->eof; }

void DecoderWorker::setInfoReader(std::function<TrackInfo(const QString&)> fn) {
    std::lock_guard<std::mutex> l(d->infoM);
    d->infoReader = std::move(fn);
}

}  // namespace uni
