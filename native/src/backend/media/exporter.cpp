#include "media/exporter.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryFile>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <vector>

#include "audio/effects.h"
#include "audio/limiter.h"
#include "common/i18n.h"
#include "common/json_util.h"
#include "media/covers.h"
#include "media/library.h"
#include "media/media_util.h"

namespace uni::exporter {

using uni::i18n::tr;

namespace {

constexpr double kChunkSeconds = 2.0;

[[noreturn]] void fail(const QString& m) { throw std::runtime_error(m.toStdString()); }

struct FormatInfo { const char* codec; const char* muxer; int64_t bitrate; };

bool formatFor(const QString& suffix, FormatInfo& fi) {
    const QString s = suffix.toLower();
    if (s == u".mp3") { fi = {"libmp3lame", "mp3", 320000}; return true; }
    if (s == u".flac") { fi = {"flac", "flac", 0}; return true; }
    if (s == u".wav") { fi = {"pcm_s16le", "wav", 0}; return true; }
    return false;
}

QString suffixOf(const QString& path) {   // Path.suffix incl. dot
    const QString n = media::baseName(path);
    qsizetype lead = 0;
    while (lead < n.size() && n[lead] == u'.') ++lead;
    const qsizetype dot = n.lastIndexOf(u'.');
    if (dot < lead || dot <= 0 || dot == n.size() - 1) return {};
    return n.mid(dot);
}

QString stemOf(const QString& path) {
    const QString n = media::baseName(path);
    const QString s = suffixOf(path);
    return s.isEmpty() ? n : n.left(n.size() - s.size());
}

double tailSeconds(const QJsonObject& reverb, const QJsonObject& echo) {
    double tail = 0.0;
    if (json::getBool(reverb, "enabled")) tail = std::max(tail, 1.5 + 4.0 * json::getDouble(reverb, "room_size", 0.5));
    if (json::getBool(echo, "enabled")) {
        const double feedback = std::min(0.95, std::max(0.05, json::getDouble(echo, "feedback", 0.3)));
        const double repeats = std::ceil(std::log(1e-3) / std::log(feedback));
        tail = std::max(tail, std::min(10.0, json::getDouble(echo, "delay_seconds", 0.28) * repeats));
    }
    return tail;
}

// Streaming linear-interpolation resampler with a carried phase (port of _VariSpeed).  Interleaved stereo.
class VariSpeed {
public:
    explicit VariSpeed(double speed) : m_speed(speed) {}
    std::vector<float> push(const float* block, int64_t frames) {
        if (frames > 0) m_buf.insert(m_buf.end(), block, block + frames * 2);
        const int64_t nIn = static_cast<int64_t>(m_buf.size() / 2);
        std::vector<float> out;
        if (nIn < 2) return out;
        const int64_t count = static_cast<int64_t>((nIn - 1 - m_phase) / m_speed) + 1;
        if (count <= 0) return out;
        out.resize(static_cast<size_t>(count) * 2);
        for (int64_t k = 0; k < count; ++k) {
            const double pos = m_phase + static_cast<double>(k) * m_speed;
            int64_t idx = static_cast<int64_t>(pos);
            idx = std::clamp<int64_t>(idx, 0, nIn - 1);
            const float frac = static_cast<float>(pos - static_cast<double>(idx));
            const int64_t nxt = std::min(idx + 1, nIn - 1);
            for (int c = 0; c < 2; ++c) {
                const float a = m_buf[idx * 2 + c], b = m_buf[nxt * 2 + c];
                out[k * 2 + c] = a + (b - a) * frac;
            }
        }
        const int64_t consumed = std::min<int64_t>(nIn, static_cast<int64_t>(m_phase + static_cast<double>(count) * m_speed));
        m_phase = m_phase + static_cast<double>(count) * m_speed - static_cast<double>(consumed);
        m_buf.erase(m_buf.begin(), m_buf.begin() + consumed * 2);
        return out;
    }
private:
    double m_speed;
    std::vector<float> m_buf;
    double m_phase = 0.0;
};

struct FrameDel { void operator()(AVFrame* f) const { av_frame_free(&f); } };
struct PktDel { void operator()(AVPacket* p) const { av_packet_free(&p); } };
struct CodecDel { void operator()(AVCodecContext* c) const { avcodec_free_context(&c); } };
struct SwrDel { void operator()(SwrContext* s) const { swr_free(&s); } };
struct FifoDel { void operator()(AVAudioFifo* f) const { if (f) av_audio_fifo_free(f); } };
using FramePtr = std::unique_ptr<AVFrame, FrameDel>;
using PktPtr = std::unique_ptr<AVPacket, PktDel>;
using CodecPtr = std::unique_ptr<AVCodecContext, CodecDel>;
using SwrPtr = std::unique_ptr<SwrContext, SwrDel>;
using FifoPtr = std::unique_ptr<AVAudioFifo, FifoDel>;

struct OutCtx {
    AVFormatContext* ctx = nullptr;
    bool ioOpen = false;
    ~OutCtx() {
        if (!ctx) return;
        if (ioOpen) avio_closep(&ctx->pb);
        avformat_free_context(ctx);
    }
};

AVSampleFormat firstSampleFormat(const AVCodec* codec) {
    const AVSampleFormat* fmts = nullptr;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    int n = 0;
    if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0,
                                     reinterpret_cast<const void**>(&fmts), &n) < 0) fmts = nullptr;
#else
    fmts = codec->sample_fmts;
#endif
    return fmts ? fmts[0] : AV_SAMPLE_FMT_FLTP;
}

void checkAv(int err, const char* what) {
    if (err < 0) fail(QStringLiteral("%1: %2").arg(QString::fromLatin1(what), media::avErrorText(err)));
}

// All the encode-side plumbing: float stereo in -> sample format conversion -> fifo -> fixed frames -> muxer.
class Encoder {
public:
    Encoder(AVFormatContext* fmt, const FormatInfo& info, int rate) : m_fmt(fmt), m_rate(rate) {
        const AVCodec* codec = avcodec_find_encoder_by_name(info.codec);
        if (!codec) fail(QStringLiteral("encoder %1 not available").arg(QString::fromLatin1(info.codec)));
        m_st = avformat_new_stream(fmt, nullptr);
        if (!m_st) fail(QStringLiteral("cannot create stream"));
        m_enc.reset(avcodec_alloc_context3(codec));
        m_enc->sample_rate = rate;
        av_channel_layout_default(&m_enc->ch_layout, 2);
        m_enc->sample_fmt = firstSampleFormat(codec);
        m_enc->time_base = AVRational{1, rate};
        if (info.bitrate) m_enc->bit_rate = info.bitrate;
        if (fmt->oformat->flags & AVFMT_GLOBALHEADER) m_enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        checkAv(avcodec_open2(m_enc.get(), codec, nullptr), "open encoder");
        checkAv(avcodec_parameters_from_context(m_st->codecpar, m_enc.get()), "codec parameters");
        m_st->time_base = m_enc->time_base;
        AVChannelLayout st;
        av_channel_layout_default(&st, 2);
        SwrContext* s = nullptr;
        checkAv(swr_alloc_set_opts2(&s, &m_enc->ch_layout, m_enc->sample_fmt, rate, &st, AV_SAMPLE_FMT_FLT, rate, 0, nullptr),
                "swr alloc");
        m_swr.reset(s);
        checkAv(swr_init(m_swr.get()), "swr init");
        m_fifo.reset(av_audio_fifo_alloc(m_enc->sample_fmt, 2, 1));
        m_chunk = m_enc->frame_size > 0 ? m_enc->frame_size : 4096;
    }
    void writeHeader() { checkAv(avformat_write_header(m_fmt, nullptr), "write header"); }

    void push(const float* data, int frames) {
        if (frames <= 0) return;
        uint8_t** buf = nullptr;
        int linesize = 0;
        checkAv(av_samples_alloc_array_and_samples(&buf, &linesize, 2, frames, m_enc->sample_fmt, 0), "alloc samples");
        const uint8_t* in[1] = {reinterpret_cast<const uint8_t*>(data)};
        const int n = swr_convert(m_swr.get(), buf, frames, in, frames);
        int err = n < 0 ? n : av_audio_fifo_write(m_fifo.get(), reinterpret_cast<void**>(buf), n);
        av_freep(&buf[0]);
        av_freep(&buf);
        checkAv(err < 0 ? err : 0, "convert/queue samples");
        drain(false);
    }
    void finish() {
        drain(true);
        sendFrame(nullptr);
        checkAv(av_write_trailer(m_fmt), "write trailer");
    }

private:
    void drain(bool all) {
        while (av_audio_fifo_size(m_fifo.get()) >= m_chunk || (all && av_audio_fifo_size(m_fifo.get()) > 0)) {
            const int n = std::min(m_chunk, av_audio_fifo_size(m_fifo.get()));
            FramePtr f(av_frame_alloc());
            f->nb_samples = n;
            f->format = m_enc->sample_fmt;
            av_channel_layout_copy(&f->ch_layout, &m_enc->ch_layout);
            f->sample_rate = m_rate;
            checkAv(av_frame_get_buffer(f.get(), 0), "frame buffer");
            checkAv(av_audio_fifo_read(m_fifo.get(), reinterpret_cast<void**>(f->data), n), "fifo read");
            f->pts = m_pts;
            m_pts += n;
            sendFrame(f.get());
        }
    }
    void sendFrame(AVFrame* f) {
        checkAv(avcodec_send_frame(m_enc.get(), f), "encode");
        PktPtr pkt(av_packet_alloc());
        for (;;) {
            const int r = avcodec_receive_packet(m_enc.get(), pkt.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
            checkAv(r, "encode");
            av_packet_rescale_ts(pkt.get(), m_enc->time_base, m_st->time_base);
            pkt->stream_index = m_st->index;
            checkAv(av_interleaved_write_frame(m_fmt, pkt.get()), "write packet");
        }
    }
    AVFormatContext* m_fmt;
    AVStream* m_st = nullptr;
    int m_rate;
    CodecPtr m_enc;
    SwrPtr m_swr;
    FifoPtr m_fifo;
    int m_chunk = 4096;
    int64_t m_pts = 0;
};

QString makeTempOutput(const QString& suffix) {
    QTemporaryFile tf(QDir::temp().filePath(QStringLiteral("uni_audio_export_XXXXXX") + suffix));
    tf.setAutoRemove(false);
    if (!tf.open()) fail(tr("Не удалось записать {dest} ({reason}, код {code}). Выберите другую папку или запустите scripts/doctor.py",
                            {{"dest", tf.fileName()}, {"reason", tf.errorString()}, {"code", 0}}));
    const QString name = tf.fileName();
    tf.close();
    return name;
}

void publish(const QString& tmp, const QString& dest) {
    std::error_code ec;
    std::filesystem::copy_file(media::fsPath(tmp), media::fsPath(dest), std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        fail(tr("Не удалось записать {dest} ({reason}, код {code}). Выберите другую папку или запустите scripts/doctor.py",
                {{"dest", dest}, {"reason", QString::fromStdString(ec.message())}, {"code", ec.value()}}));
}

void embedCover(const QString& source, const QString& rendered) {
    try {
        const auto found = covers::originalCover(source);
        if (found) covers::writeEmbedded(rendered, found->first);
    } catch (const std::exception& e) {   // a missing cover must never fail the export
        qWarning().noquote() << "Could not embed the cover into the export:" << e.what();
    }
}

}  // namespace

bool isSupportedFormat(const QString& suffixWithDot) {
    FormatInfo fi;
    return formatFor(suffixWithDot, fi);
}

QString suggestedSuffix(double speed, const QJsonObject& reverb, const QJsonObject& echo) {
    QStringList parts;
    if (speed < 0.995) parts << QStringLiteral("slowed");
    else if (speed > 1.005) parts << QStringLiteral("sped up");
    if (json::getBool(reverb, "enabled")) parts << QStringLiteral("reverb");
    if (json::getBool(echo, "enabled")) parts << QStringLiteral("echo");
    return parts.join(QStringLiteral(" + "));
}

QString exportAudio(const QString& source, const QString& destination, double speed, const QJsonObject& reverb,
                    const QJsonObject& echo, const QString& titleSuffix, bool embedCoverFlag,
                    std::function<void(double)> progress, const std::atomic<bool>* cancel) {
    FormatInfo fi;
    const QString destSuffix = suffixOf(destination);
    if (!formatFor(destSuffix, fi)) fail(tr("Поддерживаются форматы MP3, FLAC и WAV"));
    if (pathKey(destination) == pathKey(source)) fail(tr("Нельзя перезаписать исходный файл"));
    speed = std::max(kMinSpeed, std::min(kMaxSpeed, speed));
    auto cancelled = [&] { return cancel && cancel->load(); };

    const QString tmp = makeTempOutput(destSuffix);
    auto cleanup = [&] { QFile::remove(tmp); };
    try {
        media::FormatCtx src;
        const int oerr = src.open(source);
        if (oerr < 0) fail(media::friendlyOpenError(oerr, source));
        avformat_find_stream_info(src.ctx, nullptr);
        int aidx = -1;
        for (unsigned i = 0; i < src.ctx->nb_streams; ++i) {
            if (aidx < 0 && src.ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) aidx = static_cast<int>(i);
            else src.ctx->streams[i]->discard = AVDISCARD_ALL;
        }
        if (aidx < 0) fail(tr("В файле нет аудиодорожки"));
        AVStream* sin = src.ctx->streams[aidx];
        int rate = sin->codecpar->sample_rate > 0 ? sin->codecpar->sample_rate : 44100;
        double duration = 0.0;
        if (sin->duration != AV_NOPTS_VALUE && sin->duration > 0) duration = static_cast<double>(sin->duration) * av_q2d(sin->time_base);
        if (duration <= 0 && src.ctx->duration > 0 && src.ctx->duration != AV_NOPTS_VALUE)
            duration = static_cast<double>(src.ctx->duration) / AV_TIME_BASE;

        // decoder
        const AVCodec* dcodec = avcodec_find_decoder(sin->codecpar->codec_id);
        if (!dcodec) fail(tr("Файл повреждён или формат не поддерживается"));
        CodecPtr dec(avcodec_alloc_context3(dcodec));
        avcodec_parameters_to_context(dec.get(), sin->codecpar);
        dec->pkt_timebase = sin->time_base;
        checkAv(avcodec_open2(dec.get(), dcodec, nullptr), "open decoder");

        DspChain chain(rate, reverb, echo);
        VariSpeed vary(speed);
        LookaheadLimiter limiter(rate);
        int skip = limiter.latency();

        // output
        OutCtx out;
        checkAv(avformat_alloc_output_context2(&out.ctx, nullptr, fi.muxer, media::ffPath(tmp).c_str()), "output context");
        // metadata
        {
            const AVDictionary* md = src.ctx->metadata;
            auto lookup = [&](const char* key) -> QString {
                const AVDictionaryEntry* e = md ? av_dict_get(md, key, nullptr, 0) : nullptr;   // case-insensitive
                return e && e->value ? QString::fromUtf8(e->value) : QString();
            };
            QString baseTitle = lookup("title");
            if (baseTitle.isEmpty()) baseTitle = stemOf(source);
            for (const char* key : {"artist", "album", "date", "genre"}) {
                const QString v = lookup(key);
                if (!v.isEmpty()) av_dict_set(&out.ctx->metadata, key, v.toUtf8().constData(), 0);
            }
            const QString title = titleSuffix.isEmpty() ? baseTitle : QStringLiteral("%1 (%2)").arg(baseTitle, titleSuffix);
            av_dict_set(&out.ctx->metadata, "title", title.toUtf8().constData(), 0);
        }
        checkAv(avio_open(&out.ctx->pb, media::ffPath(tmp).c_str(), AVIO_FLAG_WRITE), "open output");
        out.ioOpen = true;
        Encoder enc(out.ctx, fi, rate);
        enc.writeHeader();

        auto emitBlock = [&](std::vector<float>& block) {
            int64_t frames = static_cast<int64_t>(block.size() / 2);
            const float* p = block.data();
            if (skip) {
                const int cut = static_cast<int>(std::min<int64_t>(skip, frames));
                p += cut * 2;
                frames -= cut;
                skip -= cut;
            }
            if (frames <= 0) return;
            std::vector<float> clipped(p, p + frames * 2);
            for (float& v : clipped) v = std::min(1.0f, std::max(-1.0f, v));   // safety net
            enc.push(clipped.data(), static_cast<int>(frames));
        };
        auto write = [&](std::vector<float>& block) {
            if (block.empty()) return;
            const int frames = static_cast<int>(block.size() / 2);
            if (chain.enabled()) chain.process(block.data(), frames);
            limiter.process(block.data(), block.data(), frames);
            emitBlock(block);
        };

        // decode -> float stereo @rate
        SwrPtr swr;
        int64_t decodedFrames = 0;
        double lastProgress = -1.0;
        FramePtr frame(av_frame_alloc());
        PktPtr pkt(av_packet_alloc());
        auto handleBlock = [&](std::vector<float>& chunk) {
            if (chunk.empty()) return;
            if (cancelled()) throw ExportCancelled();
            decodedFrames += static_cast<int64_t>(chunk.size() / 2);
            std::vector<float> v = vary.push(chunk.data(), static_cast<int64_t>(chunk.size() / 2));
            write(v);
            if (progress && duration > 0) {
                const double p = std::min(0.92, static_cast<double>(decodedFrames) / rate / duration * 0.92);
                if (p - lastProgress >= 0.001) { lastProgress = p; progress(p); }
            }
        };
        auto convertFrame = [&](AVFrame* f) {
            if (!swr) {
                AVChannelLayout in;
                if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || f->ch_layout.nb_channels == 0)
                    av_channel_layout_default(&in, f->ch_layout.nb_channels > 0 ? f->ch_layout.nb_channels : 2);
                else
                    av_channel_layout_copy(&in, &f->ch_layout);
                AVChannelLayout st;
                av_channel_layout_default(&st, 2);
                SwrContext* s = nullptr;
                const int e = swr_alloc_set_opts2(&s, &st, AV_SAMPLE_FMT_FLT, rate, &in, static_cast<AVSampleFormat>(f->format),
                                                  f->sample_rate, 0, nullptr);
                av_channel_layout_uninit(&in);
                checkAv(e, "swr alloc");
                swr.reset(s);
                checkAv(swr_init(swr.get()), "swr init");
            }
            const int cap = swr_get_out_samples(swr.get(), f ? f->nb_samples : 0) + 256;
            std::vector<float> buf(static_cast<size_t>(cap) * 2);
            uint8_t* o[1] = {reinterpret_cast<uint8_t*>(buf.data())};
            const int n = swr_convert(swr.get(), o, cap, f ? const_cast<const uint8_t**>(f->extended_data) : nullptr,
                                      f ? f->nb_samples : 0);
            if (n <= 0) return;
            buf.resize(static_cast<size_t>(n) * 2);
            handleBlock(buf);
        };
        auto receiveAll = [&] {
            for (;;) {
                const int r = avcodec_receive_frame(dec.get(), frame.get());
                if (r < 0) break;
                convertFrame(frame.get());
                av_frame_unref(frame.get());
            }
        };
        while (av_read_frame(src.ctx, pkt.get()) >= 0) {
            if (pkt->stream_index == aidx) {
                if (cancelled()) { av_packet_unref(pkt.get()); throw ExportCancelled(); }
                if (avcodec_send_packet(dec.get(), pkt.get()) >= 0) receiveAll();
            }
            av_packet_unref(pkt.get());
        }
        avcodec_send_packet(dec.get(), nullptr);
        receiveAll();
        if (swr) {   // resampler flush
            for (;;) {
                std::vector<float> buf(4096 * 2);
                uint8_t* o[1] = {reinterpret_cast<uint8_t*>(buf.data())};
                const int n = swr_convert(swr.get(), o, 4096, nullptr, 0);
                if (n <= 0) break;
                buf.resize(static_cast<size_t>(n) * 2);
                handleBlock(buf);
            }
        }
        {
            std::vector<float> v = vary.push(nullptr, 0);
            write(v);
        }

        const double tail = chain.enabled() ? tailSeconds(reverb, echo) : 0.0;
        int64_t remaining = static_cast<int64_t>(tail * rate);
        const int64_t step = static_cast<int64_t>(kChunkSeconds * rate);
        const double totalTail = static_cast<double>(std::max<int64_t>(1, remaining));
        while (remaining > 0) {
            if (cancelled()) throw ExportCancelled();
            const int64_t n = std::min(step, remaining);
            std::vector<float> z(static_cast<size_t>(n) * 2, 0.0f);
            write(z);
            remaining -= n;
            if (progress) progress(0.92 + 0.07 * (1.0 - static_cast<double>(remaining) / totalTail));
        }
        {
            std::vector<float> tailBlock;
            limiter.flush(tailBlock);
            emitBlock(tailBlock);
        }
        enc.finish();
        // close the muxer's file before touching it again
        avio_closep(&out.ctx->pb);
        out.ioOpen = false;

        if (embedCoverFlag) embedCover(source, tmp);
        publish(tmp, destination);
        cleanup();
        if (progress) progress(1.0);
        return destination;
    } catch (...) {
        cleanup();
        throw;
    }
}

}  // namespace uni::exporter
