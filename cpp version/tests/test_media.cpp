// Media tests (port of test_library.py, test_export_covers.py and the stream/tags/crop parts of
// test_stream_i18n_state.py).  All files are generated in a temp dir.
#include <QBuffer>
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>
#include <QTcpServer>
#include <QTemporaryDir>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include "common/i18n.h"
#include "media/covers.h"
#include "media/exporter.h"
#include "media/library.h"
#include "media/media_util.h"
#include "media/metadata.h"
#include "media/stream_server.h"
#include "media/tags.h"
#include "test_harness.h"

using namespace uni;

namespace {

constexpr double kPi = 3.14159265358979323846;

QString touch(const QString& path, const QByteArray& data = "x") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    f.open(QIODevice::WriteOnly | QIODevice::Truncate);
    f.write(data);
    f.close();
    return path;
}

QString fname(const QString& p) { return QFileInfo(p).fileName(); }

struct Sandbox {
    QTemporaryDir tmp;
    Sandbox() { qputenv("UNI_AUDIO_CONFIG_DIR", QDir(tmp.path()).filePath("cfg").toUtf8()); }
    QString p(const QString& rel) const { return QDir(tmp.path()).filePath(rel); }
};

// ---- FFmpeg based test-media helpers ---------------------------------------------------------------------------

void writeAudio(const QString& path, const char* muxer, const char* codecName, int rate, const std::vector<float>& stereo) {
    AVFormatContext* oc = nullptr;
    const std::string ff = media::ffPath(path);
    if (avformat_alloc_output_context2(&oc, nullptr, muxer, ff.c_str()) < 0) throw std::runtime_error("muxer");
    const AVCodec* codec = avcodec_find_encoder_by_name(codecName);
    if (!codec) throw std::runtime_error("encoder missing");
    AVStream* st = avformat_new_stream(oc, nullptr);
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    AVSampleFormat fmt = AV_SAMPLE_FMT_S16;
    if (std::string(codecName) == "pcm_f32le") fmt = AV_SAMPLE_FMT_FLT;
    else if (std::string(codecName) == "libmp3lame") fmt = AV_SAMPLE_FMT_FLTP;
    ctx->sample_rate = rate;
    ctx->sample_fmt = fmt;
    av_channel_layout_default(&ctx->ch_layout, 2);
    ctx->time_base = AVRational{1, rate};
    if (oc->oformat->flags & AVFMT_GLOBALHEADER) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
        // libmp3lame may only offer s16p / s32p
        avcodec_free_context(&ctx);
        ctx = avcodec_alloc_context3(codec);
        ctx->sample_rate = rate;
        ctx->sample_fmt = fmt = AV_SAMPLE_FMT_S16P;
        av_channel_layout_default(&ctx->ch_layout, 2);
        ctx->time_base = AVRational{1, rate};
        if (avcodec_open2(ctx, codec, nullptr) < 0) throw std::runtime_error("open encoder");
    }
    avcodec_parameters_from_context(st->codecpar, ctx);
    st->time_base = ctx->time_base;
    if (avio_open(&oc->pb, ff.c_str(), AVIO_FLAG_WRITE) < 0) throw std::runtime_error("open output");
    if (avformat_write_header(oc, nullptr) < 0) throw std::runtime_error("header");

    AVChannelLayout lay;
    av_channel_layout_default(&lay, 2);
    SwrContext* swr = nullptr;
    swr_alloc_set_opts2(&swr, &lay, fmt, rate, &lay, AV_SAMPLE_FMT_FLT, rate, 0, nullptr);
    swr_init(swr);
    const int chunk = ctx->frame_size > 0 ? ctx->frame_size : 4096;
    const int total = static_cast<int>(stereo.size() / 2);
    int64_t pts = 0;
    AVPacket* pkt = av_packet_alloc();
    auto send = [&](AVFrame* f) {
        avcodec_send_frame(ctx, f);
        while (avcodec_receive_packet(ctx, pkt) == 0) {
            av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
            pkt->stream_index = st->index;
            av_interleaved_write_frame(oc, pkt);
        }
    };
    for (int pos = 0; pos < total; pos += chunk) {
        const int n = std::min(chunk, total - pos);
        uint8_t** buf = nullptr;
        int ls = 0;
        av_samples_alloc_array_and_samples(&buf, &ls, 2, n, fmt, 0);
        const uint8_t* in[1] = {reinterpret_cast<const uint8_t*>(stereo.data() + static_cast<size_t>(pos) * 2)};
        swr_convert(swr, buf, n, in, n);
        AVFrame* f = av_frame_alloc();
        f->nb_samples = n;
        f->format = fmt;
        av_channel_layout_copy(&f->ch_layout, &lay);
        f->sample_rate = rate;
        av_frame_get_buffer(f, 0);
        av_samples_copy(f->data, buf, 0, 0, n, 2, fmt);
        f->pts = pts;
        pts += n;
        send(f);
        av_frame_free(&f);
        av_freep(&buf[0]);
        av_freep(&buf);
    }
    send(nullptr);
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    av_packet_free(&pkt);
    swr_free(&swr);
    avcodec_free_context(&ctx);
    avformat_free_context(oc);
    av_channel_layout_uninit(&lay);
}

std::vector<float> sineStereo(int rate, double seconds, double amp, double freq = 440.0) {
    const int n = static_cast<int>(rate * seconds);
    std::vector<float> v(static_cast<size_t>(n) * 2);
    for (int i = 0; i < n; ++i) v[2 * i] = v[2 * i + 1] = static_cast<float>(amp * std::sin(2 * kPi * freq * i / rate));
    return v;
}

QString makeFlac(const QString& path, double seconds = 2.0) {
    writeAudio(path, "flac", "flac", 44100, sineStereo(44100, seconds, 0.3));
    return path;
}

// decode a file to float stereo (native rate)
std::vector<float> decodeAll(const QString& path) {
    std::vector<float> out;
    media::FormatCtx fc;
    if (fc.open(path) < 0) return out;
    avformat_find_stream_info(fc.ctx, nullptr);
    int idx = av_find_best_stream(fc.ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (idx < 0) return out;
    AVStream* st = fc.ctx->streams[idx];
    const AVCodec* c = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext* dec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(dec, st->codecpar);
    avcodec_open2(dec, c, nullptr);
    SwrContext* swr = nullptr;
    AVChannelLayout stereo;
    av_channel_layout_default(&stereo, 2);
    AVFrame* fr = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    auto drain = [&] {
        while (avcodec_receive_frame(dec, fr) == 0) {
            if (!swr) {
                AVChannelLayout in;
                if (fr->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&in, fr->ch_layout.nb_channels);
                else av_channel_layout_copy(&in, &fr->ch_layout);
                swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_FLT, fr->sample_rate, &in,
                                    static_cast<AVSampleFormat>(fr->format), fr->sample_rate, 0, nullptr);
                swr_init(swr);
            }
            std::vector<float> buf(static_cast<size_t>(fr->nb_samples + 4096) * 2);
            uint8_t* o[1] = {reinterpret_cast<uint8_t*>(buf.data())};
            const int n = swr_convert(swr, o, fr->nb_samples + 4096, const_cast<const uint8_t**>(fr->extended_data), fr->nb_samples);
            if (n > 0) out.insert(out.end(), buf.begin(), buf.begin() + static_cast<size_t>(n) * 2);
            av_frame_unref(fr);
        }
    };
    while (av_read_frame(fc.ctx, pkt) >= 0) {
        if (pkt->stream_index == idx && avcodec_send_packet(dec, pkt) >= 0) drain();
        av_packet_unref(pkt);
    }
    avcodec_send_packet(dec, nullptr);
    drain();
    av_packet_free(&pkt);
    av_frame_free(&fr);
    swr_free(&swr);
    avcodec_free_context(&dec);
    av_channel_layout_uninit(&stereo);
    return out;
}

double durationOf(const QString& path) {
    media::FormatCtx fc;
    if (fc.open(path) < 0) return -1;
    avformat_find_stream_info(fc.ctx, nullptr);
    return static_cast<double>(fc.ctx->duration) / AV_TIME_BASE;
}

QByteArray pngBytes(int w, int h, QColor c) {
    QImage img(w, h, QImage::Format_RGB32);
    img.fill(c);
    QByteArray b;
    QBuffer buf(&b);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return b;
}

QString makePng(const QString& path, int w, int h, QColor c) {
    touch(path, pngBytes(w, h, c));
    return path;
}

// color at (100,100) of the cover of a track; invalid when no cover
QColor coverColor(const QString& path, TrackInfo* infoOut) {
    TrackInfo info = readTrackInfo(path, true);
    if (infoOut) *infoOut = info;
    if (info.coverDataUrl.isEmpty()) return QColor();
    const QByteArray raw = QByteArray::fromBase64(info.coverDataUrl.mid(info.coverDataUrl.indexOf(',') + 1).toLatin1());
    QImage img;
    img.loadFromData(raw);
    return QColor(img.convertToFormat(QImage::Format_RGB32).pixel(100, 100));
}

int freePort() {
    QTcpServer s;
    s.listen(QHostAddress::LocalHost, 0);
    return s.serverPort();
}

std::vector<float> tone(int n, int start, int rate = 48000, double amp = 0.5) {
    std::vector<float> v(static_cast<size_t>(n) * 2);
    for (int i = 0; i < n; ++i) v[2 * i] = v[2 * i + 1] = static_cast<float>(amp * std::sin(2 * kPi * 440 * (i + start) / rate));
    return v;
}

QByteArray readStream(StreamHub& hub, int port, double seconds = 1.6) {
    QTcpSocket sock;
    sock.connectToHost("127.0.0.1", static_cast<quint16>(port));
    if (!sock.waitForConnected(2000)) return {};
    sock.write("GET /stream HTTP/1.0\r\n\r\n");
    sock.flush();
    QByteArray data;
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    int pos = 0;
    while (std::chrono::steady_clock::now() < end) {
        const auto t = tone(1024, pos);
        hub.push(t.data(), 1024, 48000);
        pos += 1024;
        std::this_thread::sleep_for(std::chrono::microseconds(1024 * 1000000LL / 48000));
        sock.waitForReadyRead(0);
        data += sock.readAll();
    }
    sock.abort();
    return data;
}

QByteArray httpGet(int port, const QByteArray& path) {
    QTcpSocket sock;
    sock.connectToHost("127.0.0.1", static_cast<quint16>(port));
    if (!sock.waitForConnected(2000)) return {};
    sock.write("GET " + path + " HTTP/1.0\r\n\r\n");
    QByteArray data;
    while (sock.state() == QAbstractSocket::ConnectedState || sock.bytesAvailable()) {
        if (!sock.waitForReadyRead(2000)) break;
        data += sock.readAll();
    }
    data += sock.readAll();
    return data;
}

double rmsOfMp3(const QByteArray& payload, const QString& tmpDir) {
    const int i = payload.indexOf("\r\n\r\n");
    if (i < 0) return -1;
    const QString f = touch(QDir(tmpDir).filePath("rms.mp3"), payload.mid(i + 4));
    const auto s = decodeAll(f);
    if (s.size() < 6) return -1;
    double acc = 0;
    size_t from = s.size() / 3, cnt = 0;
    for (size_t k = from; k < s.size(); ++k) { acc += static_cast<double>(s[k]) * s[k]; ++cnt; }
    return std::sqrt(acc / static_cast<double>(cnt));
}

const QJsonObject kOff{{"enabled", false}};

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// library
// ---------------------------------------------------------------------------------------------------------------

namespace {
struct LibFixture : Sandbox {
    QString root;
    LibFixture() {
        root = p("Music");
        for (const char* rel : {"b_root.mp3", "a_root.mp3", "Rock/z.mp3", "Rock/a.flac", "Rock/Live/l.mp3", "Ambient/x.wav"})
            touch(root + "/" + rel);
        touch(root + "/notes.txt");
    }
};
}  // namespace

TEST(library_root_files_first_then_subfolders_with_short_names) {
    LibFixture f;
    const auto tracks = walkFolder(f.root);
    QStringList got;
    for (const auto& t : tracks) got << fname(t.path) + "|" + t.group();
    const QStringList want = {"a_root.mp3|", "b_root.mp3|", "x.wav|Ambient", "a.flac|Rock", "z.mp3|Rock", "l.mp3|Live"};
    CHECK(got == want);
    for (const auto& t : tracks) {
        CHECK(!t.group().contains('/'));
        CHECK(!t.group().contains('\\'));
    }
}

TEST(library_sort_key_matches_scan_order) {
    LibFixture f;
    const auto scanned = walkFolder(f.root);
    for (int i = 1; i < scanned.size(); ++i)
        CHECK(!sortLess(scanned[i].relDir, fname(scanned[i].path), scanned[i - 1].relDir, fname(scanned[i - 1].path)));
    CHECK(groupLabel("Rock/Live") == "Live");
    CHECK(groupLabel("") == "");
}

TEST(library_walk_limit_hidden_and_symlink_cycle) {
    Sandbox sb;
    const QString root = sb.p("lib");
    for (int i = 0; i < 6; ++i) touch(root + QString("/t%1.mp3").arg(i));
    touch(root + "/.hidden/x.mp3");
    touch(root + "/.dot.mp3");
    CHECK(walkFolder(root, 3).size() == 3);
    CHECK(walkFolder(root).size() == 6);
#ifndef _WIN32
    QFile::link(root, root + "/loop");   // symlink to the root itself: must not recurse
    CHECK(walkFolder(root).size() == 6);
#endif
    // depth limit (24 levels)
    QString deep = sb.p("deep");
    for (int i = 0; i < 30; ++i) deep += "/d";
    touch(deep + "/deep.mp3");
    touch(sb.p("deep/top.mp3"));
    CHECK(walkFolder(sb.p("deep")).size() == 1);
}

namespace {
struct WatchFixture : Sandbox {
    QString root;
    QSet<QString> known;
    QVector<FolderChange> out;
    std::unique_ptr<FolderWatcher> w;
    WatchFixture() {
        root = p("Music");
        touch(root + "/one.mp3");
        touch(root + "/Sub/two.mp3");
        w = std::make_unique<FolderWatcher>(
            QStringList{root}, walkFolder(root), [this](const FolderChange& c) { out.push_back(c); },
            [this](const QString& k) { return known.contains(k); });
    }
};
}  // namespace

TEST(watcher_new_file_reported_after_it_stopped_growing) {
    WatchFixture f;
    const QString nf = touch(f.root + "/Sub/new.mp3", "123");
    f.w->scanOnce();
    CHECK(f.out.isEmpty());
    touch(nf, "123456");
    f.w->scanOnce();
    CHECK(f.out.isEmpty());
    f.w->scanOnce();
    CHECK(f.out.size() == 1);
    if (f.out.size() == 1) {
        CHECK(f.out[0].added.size() == 1);
        CHECK(fname(f.out[0].added[0].path) == "new.mp3");
        CHECK(f.out[0].added[0].group() == "Sub");
    }
}

TEST(watcher_removed_file_needs_two_scans) {
    WatchFixture f;
    QFile::remove(f.root + "/one.mp3");
    f.w->scanOnce();
    CHECK(f.out.isEmpty());
    f.w->scanOnce();
    CHECK(f.out.size() == 1);
    if (f.out.size() == 1) CHECK(f.out[0].removed == QStringList{pathKey(f.root + "/one.mp3")});
}

TEST(watcher_own_files_and_tag_rewrites_are_ignored) {
    WatchFixture f;
    const QString own = f.root + "/export (slowed).flac";
    f.known.insert(pathKey(own));
    touch(own, "data");
    touch(f.root + "/one.mp3", "rewritten tags, different size");
    for (int i = 0; i < 4; ++i) f.w->scanOnce();
    CHECK(f.out.isEmpty());
}

TEST(watcher_missing_root_is_not_a_mass_deletion) {
    WatchFixture f;
    QDir(f.root).removeRecursively();
    for (int i = 0; i < 3; ++i) f.w->scanOnce();
    CHECK(f.out.isEmpty());
}

TEST(watcher_thread_reports_new_file) {
    Sandbox sb;
    const QString root = sb.p("Music");
    touch(root + "/one.mp3");
    std::mutex m;
    int added = 0;
    FolderWatcher w(QStringList{root}, walkFolder(root),
                    [&](const FolderChange& c) { std::lock_guard<std::mutex> g(m); added += c.added.size(); },
                    [](const QString&) { return false; }, 0.05);
    w.start();
    touch(root + "/two.mp3", "abc");
    for (int i = 0; i < 60; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::lock_guard<std::mutex> g(m);
        if (added) break;
    }
    w.stop();
    CHECK(added == 1);
}

// ---------------------------------------------------------------------------------------------------------------
// tags
// ---------------------------------------------------------------------------------------------------------------

TEST(tags_sanitize_stem) {
    CHECK(tags::sanitizeStem("new: name?") == "new_ name_");
    CHECK(tags::sanitizeStem("CON") == "_CON");
    CHECK(tags::sanitizeStem("lpt9") == "_lpt9");
    CHECK(tags::sanitizeStem("...") == "");
    CHECK(tags::sanitizeStem("a/b\\c") == "a_b_c");
    CHECK(tags::sanitizeStem(QString(300, 'x')).size() == 180);
}

TEST(tags_and_rename) {
    Sandbox sb;
    const QString path = sb.p("old.mp3");
    writeAudio(path, "mp3", "libmp3lame", 44100, sineStereo(44100, 1.0, 0.3));
    CHECK(tags::readEditable(path)["tags_supported"].toBool());
    tags::writeTags(path, QString("T"), QString("A"), QString("B"));
    const auto v = tags::readEditable(path);
    CHECK(v["title"].toString() == "T" && v["artist"].toString() == "A" && v["album"].toString() == "B");
    tags::writeTags(path, std::nullopt, QString(""), std::nullopt);   // empty value clears
    CHECK(tags::readEditable(path)["artist"].toString().isEmpty());
    CHECK(tags::readEditable(path)["title"].toString() == "T");

    const QString moved = tags::renameFile(path, "new: name?");
    CHECK(QFileInfo(moved).isFile());
    CHECK(fname(moved) == "new_ name_.mp3");
    touch(sb.p("taken.mp3"));
    bool threw = false;
    try { tags::renameFile(moved, "taken"); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { tags::renameFile(moved, "..."); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    CHECK(tags::renameFile(moved, "new_ name_") == moved);   // same name: no-op
}

TEST(tags_unsupported_container) {
    Sandbox sb;
    const QString junk = touch(sb.p("movie.mkv"), "not really a media file");
    CHECK(!tags::readEditable(junk)["tags_supported"].toBool());
    bool threw = false;
    try { tags::writeTags(junk, QString("x"), std::nullopt, std::nullopt); } catch (const tags::TagWriteError&) { threw = true; }
    CHECK(threw);
}

// ---------------------------------------------------------------------------------------------------------------
// covers
// ---------------------------------------------------------------------------------------------------------------

TEST(covers_crop_is_applied_to_a_copy_only) {
    Sandbox sb;
    QImage image(200, 100, QImage::Format_RGB32);
    image.fill(QColor(255, 0, 0));
    for (int y = 0; y < 100; ++y) for (int x = 100; x < 200; ++x) image.setPixelColor(x, y, QColor(0, 0, 255));
    const QString src = sb.p("pic.png");
    image.save(src);
    const QByteArray before = QFile(src).size() ? [&] { QFile f(src); f.open(QIODevice::ReadOnly); return f.readAll(); }() : QByteArray();
    const QByteArray data = covers::loadPicture(src, {0.5, 0.0, 0.5, 1.0});
    QImage cropped;
    cropped.loadFromData(data);
    CHECK(cropped.size() == QSize(100, 100));
    CHECK(QColor(cropped.pixel(50, 50)) == QColor(0, 0, 255));
    QFile f(src);
    f.open(QIODevice::ReadOnly);
    CHECK(f.readAll() == before);
    bool threw = false;
    try { covers::cropImageBytes(data, {0.1, 0.2}); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
}

TEST(covers_override_cycle) {
    Sandbox sb;
    const QString src = makeFlac(sb.p("in.flac"));
    const QString img = makePng(sb.p("c.png"), 64, 64, QColor(200, 0, 0));
    CHECK(readTrackInfo(src).coverOrigin == "");
    covers::setCustom(src, img);
    CHECK(readTrackInfo(src).coverOrigin == "custom");
    covers::remove(src);
    CHECK(readTrackInfo(src).coverDataUrl.isEmpty());
    CHECK(readTrackInfo(src).coverOrigin == "removed");
    covers::reset(src);
    CHECK(readTrackInfo(src).coverOrigin == "");
}

TEST(covers_written_into_the_audio_file_and_restored) {
    Sandbox sb;
    const QString src = makeFlac(sb.p("in.flac"));
    const QString blue = makePng(sb.p("blue.png"), 200, 200, QColor(0, 0, 200));
    covers::writeEmbedded(src, pngBytes(200, 200, QColor(200, 0, 0)));   // the file's own original cover

    CHECK(covers::applySet(src, blue).mode == "file");
    TrackInfo info;
    QColor c = coverColor(src, &info);
    CHECK(info.coverOrigin == "embedded");
    CHECK(c == QColor(0, 0, 200));
    CHECK(!covers::getOverride(src).has_value());
    CHECK(info.coverRestorable);

    CHECK(covers::applyRemove(src).mode == "file");
    c = coverColor(src, &info);
    CHECK(!c.isValid());
    CHECK(info.coverOrigin == "removed");
    CHECK(std::fabs(durationOf(src) - 2.0) < 0.1);   // the audio itself is intact

    CHECK(covers::applyReset(src).mode == "file");
    c = coverColor(src, &info);
    CHECK(info.coverOrigin == "embedded");
    CHECK(c == QColor(200, 0, 0));
    CHECK(!info.coverRestorable);
}

TEST(covers_unwritable_format_falls_back_to_player_override) {
    Sandbox sb;
    const QString junk = touch(sb.p("movie.mkv"), "not really a media file");
    const QString img = makePng(sb.p("c.png"), 64, 64, QColor(0, 200, 0));
    const auto r = covers::applySet(junk, img);
    CHECK(r.mode == "player");
    CHECK(!r.reason.isEmpty());
    const auto ov = covers::getOverride(junk);
    CHECK(ov.has_value() && ov->origin == "custom");
    CHECK(!covers::hasBackup(junk));
}

TEST(covers_embedded_roundtrip_mp3_and_export_cover) {
    Sandbox sb;
    const QString mp3 = sb.p("a.mp3");
    writeAudio(mp3, "mp3", "libmp3lame", 44100, sineStereo(44100, 1.0, 0.3));
    CHECK(covers::writeEmbedded(mp3, pngBytes(120, 120, QColor(10, 20, 200))));
    TrackInfo info;
    const QColor c = coverColor(mp3, &info);
    CHECK(info.coverOrigin == "embedded");
    CHECK(std::abs(c.blue() - 200) < 4);
    const QString dest = covers::exportCover(mp3, sb.p("out"));
    CHECK(dest.endsWith(".png"));
    CHECK(QFileInfo(dest).isFile());
    CHECK(covers::writeEmbedded(mp3, {}));   // removal
    CHECK(coverColor(mp3, &info).isValid() == false);
}

// ---------------------------------------------------------------------------------------------------------------
// export
// ---------------------------------------------------------------------------------------------------------------

TEST(export_speed_changes_duration_and_adds_tail) {
    Sandbox sb;
    const QString src = makeFlac(sb.p("in.flac"));
    const QString dest = sb.p("out.wav");
    std::vector<double> prog;
    exporter::exportAudio(src, dest, 0.5, kOff, kOff, {}, true, [&](double p) { prog.push_back(p); });
    CHECK(std::fabs(durationOf(dest) - 4.0) < 0.1);
    CHECK(!prog.empty() && prog.back() == 1.0);
    const QString dest2 = sb.p("out2.flac");
    exporter::exportAudio(src, dest2, 1.0, QJsonObject{{"enabled", true}, {"room_size", 0.5}}, kOff);
    CHECK(durationOf(dest2) > 2.5);
    // mp3 target works and carries the suffix in the title
    const QString dest3 = sb.p("out3.mp3");
    exporter::exportAudio(src, dest3, 1.0, kOff, kOff, "slowed");
    CHECK(durationOf(dest3) > 1.8);
    CHECK(tags::readEditable(dest3)["title"].toString() == "in (slowed)");
}

TEST(export_refuses_source_path_and_bad_format) {
    Sandbox sb;
    const QString src = makeFlac(sb.p("in.flac"));
    bool threw = false;
    try { exporter::exportAudio(src, src, 1.0, QJsonObject{}, QJsonObject{}); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { exporter::exportAudio(src, sb.p("x.ogg"), 1.0, kOff, kOff); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    CHECK(exporter::isSupportedFormat(".MP3") && exporter::isSupportedFormat(".flac") && !exporter::isSupportedFormat(".ogg"));
    CHECK(exporter::suggestedSuffix(0.8, QJsonObject{{"enabled", true}}, QJsonObject{{"enabled", true}}) == "slowed + reverb + echo");
    CHECK(exporter::suggestedSuffix(1.0, kOff, kOff).isEmpty());
    CHECK(exporter::suggestedSuffix(1.2, kOff, kOff) == "sped up");
}

TEST(export_cancel_removes_output) {
    Sandbox sb;
    const QString src = makeFlac(sb.p("in.flac"), 4.0);
    std::atomic<bool> cancel{true};
    bool cancelled = false;
    try { exporter::exportAudio(src, sb.p("c.flac"), 1.0, kOff, kOff, {}, true, {}, &cancel); }
    catch (const exporter::ExportCancelled&) { cancelled = true; }
    CHECK(cancelled);
    CHECK(!QFileInfo::exists(sb.p("c.flac")));
}

TEST(export_embeds_current_cover_and_respects_removal) {
    Sandbox sb;
    const QString src = makeFlac(sb.p("in.flac"));
    covers::applySet(src, makePng(sb.p("c.png"), 200, 200, QColor(0, 200, 0)));
    const QString dest = sb.p("render.flac");
    exporter::exportAudio(src, dest, 0.8, kOff, kOff);
    TrackInfo info;
    CHECK(coverColor(dest, &info) == QColor(0, 200, 0));
    CHECK(info.coverOrigin == "embedded");
    covers::applyRemove(src);
    const QString dest2 = sb.p("render2.flac");
    exporter::exportAudio(src, dest2, 1.0, kOff, kOff);
    CHECK(!coverColor(dest2, nullptr).isValid());
}

TEST(export_of_a_hot_track_stays_under_the_limiter_ceiling) {
    Sandbox sb;
    const int sr = 44100;
    std::vector<float> hot(static_cast<size_t>(sr) * 2);
    for (int i = 0; i < sr; ++i) {
        const float x = static_cast<float>(std::fmax(-1.0, std::fmin(1.0, 1.4 * std::sin(2 * kPi * 220 * i / sr))));
        hot[2 * i] = hot[2 * i + 1] = x;
    }
    const QString src = sb.p("hot.wav");
    writeAudio(src, "wav", "pcm_f32le", sr, hot);
    const QString dest = sb.p("hot_out.flac");
    exporter::exportAudio(src, dest, 1.0,
                          QJsonObject{{"enabled", true}, {"room_size", 0.5}, {"wet_level", 0.4}, {"dry_level", 0.9}}, kOff);
    const auto s = decodeAll(dest);
    float peak = 0;
    for (float v : s) peak = std::max(peak, std::fabs(v));
    CHECK(!s.empty());
    CHECK(peak <= 0.991f);
}

// ---------------------------------------------------------------------------------------------------------------
// stream
// ---------------------------------------------------------------------------------------------------------------

TEST(stream_serves_mp3_status_and_page) {
    Sandbox sb;
    const int port = freePort();
    StreamHub hub(port);
    CHECK(hub.start());
    hub.setTitle("Artist - Song");
    hub.setPlaying(true);
    const QByteArray st = httpGet(port, "/status");
    const QJsonObject js = QJsonDocument::fromJson(st.mid(st.indexOf("\r\n\r\n") + 4)).object();
    CHECK(js["title"].toString() == "Artist - Song");
    CHECK(js["playing"].toBool());
    const QByteArray page = httpGet(port, "/");
    CHECK(page.contains("/stream") && page.contains("<audio controls autoplay src=\"/stream\">"));
    CHECK(httpGet(port, "/nope").startsWith("HTTP/1.0 404"));
    const QByteArray payload = readStream(hub, port);
    const int i = payload.indexOf("\r\n\r\n");
    CHECK(i > 0 && payload.left(i).contains("audio/mpeg"));
    const QByteArray body = payload.mid(i + 4);
    CHECK(body.size() > 20000);
    CHECK(!body.isEmpty() && static_cast<unsigned char>(body[0]) == 0xFF);
    hub.stop();
    CHECK(!hub.running());
    CHECK(hub.snapshot()["running"].toBool() == false);
}

TEST(stream_volume_is_independent_and_scales) {
    Sandbox sb;
    double r1 = 0, r05 = 0;
    for (double vol : {1.0, 0.5}) {
        StreamHub hub(freePort(), vol);
        hub.start();
        const double r = rmsOfMp3(readStream(hub, hub.port()), sb.tmp.path());
        hub.stop();
        (vol == 1.0 ? r1 : r05) = r;
    }
    CHECK(r1 > 0.05);
    CHECK_NEAR(r05 / r1, 0.5, 0.06);
}

TEST(stream_silence_keeps_connection_alive_while_paused) {
    StreamHub hub(freePort());
    hub.start();
    QTcpSocket sock;
    sock.connectToHost("127.0.0.1", static_cast<quint16>(hub.port()));
    CHECK(sock.waitForConnected(2000));
    sock.write("GET /stream HTTP/1.0\r\n\r\n");
    qint64 got = 0;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
    while (std::chrono::steady_clock::now() < end) {
        sock.waitForReadyRead(100);
        got += sock.readAll().size();
    }
    CHECK(got > 5000);
    sock.abort();
    hub.stop();
}

TEST(stream_port_in_use_reports_error) {
    const int port = freePort();
    StreamHub first(port);
    CHECK(first.start());
    StreamHub second(port);
    CHECK(!second.start());
    CHECK(!second.snapshot()["error"].toString().isEmpty());
    CHECK(!second.running());
    first.stop();
}

TEST(stream_listener_limit) {
    StreamHub hub(freePort());
    hub.start();
    std::vector<std::unique_ptr<QTcpSocket>> socks;
    for (int i = 0; i < 10; ++i) {
        auto s = std::make_unique<QTcpSocket>();
        s->connectToHost("127.0.0.1", static_cast<quint16>(hub.port()));
        s->waitForConnected(2000);
        s->write("GET /stream HTTP/1.0\r\n\r\n");
        s->waitForBytesWritten(1000);
        socks.push_back(std::move(s));
    }
    for (int i = 0; i < 50 && hub.listenerCount() < 10; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(hub.listenerCount() == 10);
    CHECK(httpGet(hub.port(), "/stream").startsWith("HTTP/1.0 503"));
    for (auto& s : socks) s->abort();
    for (int i = 0; i < 100 && hub.listenerCount() > 0; ++i) {
        // dropped sockets are noticed on the next write (silence is generated, so within a second)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    CHECK(hub.listenerCount() == 0);
    hub.stop();
}

TEST(stream_bitrate_changes_stream_size) {
    qint64 sizes[2] = {0, 0};
    int k = 0;
    for (int kbps : {96, 320}) {
        StreamHub hub(freePort(), kDefaultStreamVolume, false, kbps);
        hub.start();
        sizes[k++] = readStream(hub, hub.port(), 1.8).size();
        hub.stop();
    }
    CHECK(sizes[1] > sizes[0] * 2);
}

TEST(stream_configure_while_running) {
    StreamHub hub(freePort(), kDefaultStreamVolume, false, 320);
    hub.start();
    hub.configure(-1, -1, -1.0, 128);
    CHECK(hub.snapshot()["bitrate"].toInt() == 128);
    CHECK(hub.running());
    hub.configure(-1, -1, -1.0, 123);   // invalid -> default
    CHECK(hub.bitrate() == 192);
    const int np = freePort();
    hub.configure(np);                   // port change restarts
    CHECK(hub.running() && hub.port() == np);
    hub.configure(-1, -1, 2.0);          // clamp to 1
    CHECK(hub.volume() == 1.0);
    hub.stop();
}
