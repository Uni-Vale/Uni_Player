#include "media/stream_server.h"

#include <QByteArray>
#include <QDebug>
#include <QHostAddress>
#include <QJsonDocument>
#include <QMutex>
#include <QTcpServer>
#include <QTcpSocket>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/limiter.h"
#include "media/media_util.h"

namespace uni {

namespace {

constexpr int kMinPort = 1024;
constexpr int kMaxPort = 65535;
constexpr int kMaxListeners = 10;
constexpr int kBitrates[] = {96, 128, 160, 192, 256, 320};
constexpr int kDefaultBitrate = 192;
constexpr int kFrame = 1152;           // samples per MP3 frame
constexpr size_t kListenerQueue = 400; // chunks (~10 s) before a slow client is dropped
constexpr double kSilenceAfter = 0.12; // s without audio before silence is generated
constexpr int kMaxClientThreads = 64;
constexpr int kRingSlots = 64;
constexpr int kSlotFrames = 8192;

const char kPage[] = R"UNIPAGE(<!doctype html><html lang="en"><meta charset="utf-8"><title>UNI Audio</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>body{font:16px system-ui;background:#14121c;color:#eee;display:grid;place-items:center;height:100vh;margin:0}
main{text-align:center;max-width:90vw}h1{font-size:20px;margin:0 0 6px}#t{opacity:.75;margin-bottom:18px;min-height:1.3em}
audio{width:min(420px,90vw)}</style>
<main><h1>UNI Audio</h1><div id="t">&nbsp;</div><audio controls autoplay src="/stream"></audio></main>
<script>async function u(){try{const r=await fetch('/status');const j=await r.json();
document.getElementById('t').textContent=j.title||'';}catch(e){}}u();setInterval(u,3000);</script></html>)UNIPAGE";

int clampBitrate(int v) {
    for (int b : kBitrates) if (b == v) return v;
    return kDefaultBitrate;
}
int clampPort(int v) { return (v >= kMinPort && v <= kMaxPort) ? v : kDefaultStreamPort; }

double nowSeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Listener {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::shared_ptr<const QByteArray>> q;
    bool wake = false;
    std::atomic<bool> dropped{false};
};

struct AvCodecDel { void operator()(AVCodecContext* c) const { avcodec_free_context(&c); } };
struct AvFrameDel { void operator()(AVFrame* f) const { av_frame_free(&f); } };
struct AvPktDel { void operator()(AVPacket* p) const { av_packet_free(&p); } };
struct AvSwrDel { void operator()(SwrContext* s) const { swr_free(&s); } };
struct AvFifoDel { void operator()(AVAudioFifo* f) const { if (f) av_audio_fifo_free(f); } };

// Raw MP3 encoder: float32 interleaved stereo blocks in, MP3 byte chunks out (libmp3lame through FFmpeg).
class Mp3Encoder {
public:
    Mp3Encoder(int rate, int bitrate) : m_inRate(rate) {
        m_outRate = (rate == 32000 || rate == 44100 || rate == 48000) ? rate : (rate % 44100 == 0 ? 44100 : 48000);
        const AVCodec* codec = avcodec_find_encoder_by_name("libmp3lame");
        if (!codec) throw std::runtime_error("libmp3lame not available");
        m_ctx.reset(avcodec_alloc_context3(codec));
        m_ctx->sample_rate = m_outRate;
        av_channel_layout_default(&m_ctx->ch_layout, 2);
        m_ctx->sample_fmt = AV_SAMPLE_FMT_S16P;
        m_ctx->bit_rate = static_cast<int64_t>(bitrate) * 1000;
        m_ctx->time_base = AVRational{1, m_outRate};
        if (avcodec_open2(m_ctx.get(), codec, nullptr) < 0) throw std::runtime_error("cannot open libmp3lame");
        AVChannelLayout st;
        av_channel_layout_default(&st, 2);
        SwrContext* s = nullptr;
        if (swr_alloc_set_opts2(&s, &st, AV_SAMPLE_FMT_S16P, m_outRate, &st, AV_SAMPLE_FMT_S16, m_inRate, 0, nullptr) < 0)
            throw std::runtime_error("swr alloc failed");
        m_swr.reset(s);
        if (swr_init(m_swr.get()) < 0) throw std::runtime_error("swr init failed");
        m_fifo.reset(av_audio_fifo_alloc(AV_SAMPLE_FMT_S16P, 2, 1));
        m_frameSize = m_ctx->frame_size > 0 ? m_ctx->frame_size : kFrame;
        m_pcm.reserve(8192);
    }

    void encode(const float* block, int frames, std::vector<std::shared_ptr<const QByteArray>>& out) {
        if (frames <= 0) return;
        m_pcm.resize(static_cast<size_t>(frames) * 2);
        for (int i = 0; i < frames * 2; ++i) {
            const float v = std::min(1.0f, std::max(-1.0f, block[i]));
            m_pcm[static_cast<size_t>(i)] = static_cast<int16_t>(v * 32767.0f);
        }
        const int cap = static_cast<int>(av_rescale_rnd(swr_get_delay(m_swr.get(), m_inRate) + frames, m_outRate, m_inRate,
                                                        AV_ROUND_UP)) + 32;
        uint8_t** buf = nullptr;
        int linesize = 0;
        if (av_samples_alloc_array_and_samples(&buf, &linesize, 2, cap, AV_SAMPLE_FMT_S16P, 0) < 0)
            throw std::runtime_error("alloc failed");
        const uint8_t* in[1] = {reinterpret_cast<const uint8_t*>(m_pcm.data())};
        const int n = swr_convert(m_swr.get(), buf, cap, in, frames);
        if (n > 0) av_audio_fifo_write(m_fifo.get(), reinterpret_cast<void**>(buf), n);
        av_freep(&buf[0]);
        av_freep(&buf);
        while (av_audio_fifo_size(m_fifo.get()) >= m_frameSize) {
            std::unique_ptr<AVFrame, AvFrameDel> f(av_frame_alloc());
            f->nb_samples = m_frameSize;
            f->format = AV_SAMPLE_FMT_S16P;
            av_channel_layout_copy(&f->ch_layout, &m_ctx->ch_layout);
            f->sample_rate = m_outRate;
            if (av_frame_get_buffer(f.get(), 0) < 0) throw std::runtime_error("frame alloc failed");
            av_audio_fifo_read(m_fifo.get(), reinterpret_cast<void**>(f->data), m_frameSize);
            f->pts = m_pts;
            m_pts += m_frameSize;
            if (avcodec_send_frame(m_ctx.get(), f.get()) < 0) throw std::runtime_error("encode failed");
            std::unique_ptr<AVPacket, AvPktDel> pkt(av_packet_alloc());
            while (avcodec_receive_packet(m_ctx.get(), pkt.get()) == 0) {
                out.push_back(std::make_shared<const QByteArray>(reinterpret_cast<const char*>(pkt->data), pkt->size));
                av_packet_unref(pkt.get());
            }
        }
    }

private:
    int m_inRate, m_outRate, m_frameSize = kFrame;
    std::unique_ptr<AVCodecContext, AvCodecDel> m_ctx;
    std::unique_ptr<SwrContext, AvSwrDel> m_swr;
    std::unique_ptr<AVAudioFifo, AvFifoDel> m_fifo;
    std::vector<int16_t> m_pcm;
    int64_t m_pts = 0;
};

// QTcpServer that only hands the raw descriptor out (the connection is served by its own thread).
class AcceptServer : public QTcpServer {
public:
    std::function<void(qintptr)> onConnection;
protected:
    void incomingConnection(qintptr fd) override {
        if (onConnection) onConnection(fd);
    }
};

}  // namespace

struct StreamHub::Impl {
    explicit Impl(StreamHub* o) : owner(o) {}
    StreamHub* owner;

    std::atomic<int> port{kDefaultStreamPort};
    std::atomic<double> volume{kDefaultStreamVolume};
    std::atomic<bool> allowLan{false};
    std::atomic<int> bitrate{kDefaultBitrate};
    std::function<void()> onChange;
    std::atomic<bool> running{false};
    std::atomic<bool> playing{false};
    mutable std::mutex textMutex;
    QString error, title;

    std::mutex lifeMutex;   // serialises start/stop/configure
    std::atomic<bool> stopFlag{false};

    mutable std::mutex lmutex;
    std::vector<std::shared_ptr<Listener>> listeners;
    std::atomic<int> listenerCount{0};

    // SPSC ring (audio thread -> encoder thread)
    struct Slot { std::unique_ptr<float[]> data; int frames = 0; int rate = 0; };
    std::vector<Slot> ringSlots;
    std::atomic<uint64_t> head{0}, tail{0};

    std::thread acceptor, encoderThread;
    struct Client { std::thread t; std::atomic<bool> done{false}; };
    std::mutex clientMutex;
    std::list<std::unique_ptr<Client>> clients;

    void changed() {
        if (!onChange) return;
        try { onChange(); } catch (...) { qDebug() << "stream on_change failed"; }
    }

    // ---- ring -------------------------------------------------------------------------------------------------
    void drainBlocks() { tail.store(head.load(std::memory_order_acquire), std::memory_order_release); }
    bool popBlock(Slot*& s) {
        const uint64_t t = tail.load(std::memory_order_relaxed);
        if (t == head.load(std::memory_order_acquire)) return false;
        s = &ringSlots[t % kRingSlots];
        return true;
    }
    void releaseBlock() { tail.store(tail.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

    // ---- listeners --------------------------------------------------------------------------------------------
    std::shared_ptr<Listener> addListener() {
        std::shared_ptr<Listener> l;
        {
            std::lock_guard<std::mutex> g(lmutex);
            if (static_cast<int>(listeners.size()) >= kMaxListeners) return nullptr;
            l = std::make_shared<Listener>();
            listeners.push_back(l);
            listenerCount.store(static_cast<int>(listeners.size()));
        }
        changed();
        return l;
    }
    void removeListener(const std::shared_ptr<Listener>& l) {
        {
            std::lock_guard<std::mutex> g(lmutex);
            listeners.erase(std::remove(listeners.begin(), listeners.end(), l), listeners.end());
            listenerCount.store(static_cast<int>(listeners.size()));
        }
        changed();
    }
    static void wakeListener(Listener& l) {
        { std::lock_guard<std::mutex> g(l.m); l.wake = true; }
        l.cv.notify_all();
    }
    void broadcast(const std::vector<std::shared_ptr<const QByteArray>>& chunks) {
        std::vector<std::shared_ptr<Listener>> copy;
        { std::lock_guard<std::mutex> g(lmutex); copy = listeners; }
        for (auto& l : copy) {
            bool full = false;
            {
                std::lock_guard<std::mutex> g(l->m);
                for (const auto& c : chunks) {
                    if (l->q.size() >= kListenerQueue) { full = true; break; }
                    l->q.push_back(c);
                }
            }
            if (full) { l->dropped = true; wakeListener(*l); }
            else l->cv.notify_all();
        }
    }

    // ---- encoder thread ---------------------------------------------------------------------------------------
    void encodeLoop() {
        std::unique_ptr<Mp3Encoder> enc;
        std::unique_ptr<LookaheadLimiter> limiter;
        int rate = 0;
        int encBitrate = bitrate.load();
        double gain = volume.load();
        double lastAudio = 0.0, silenceClock = 0.0;
        std::vector<float> block;
        std::vector<std::shared_ptr<const QByteArray>> chunks;
        while (!stopFlag.load()) {
            bool have = false;
            int rateIn = 0;
            // wait up to 40 ms for a block
            const double deadline = nowSeconds() + 0.04;
            for (;;) {
                Slot* s = nullptr;
                if (popBlock(s)) {
                    block.assign(s->data.get(), s->data.get() + static_cast<size_t>(s->frames) * 2);
                    rateIn = s->rate;
                    releaseBlock();
                    have = true;
                    break;
                }
                if (stopFlag.load() || nowSeconds() >= deadline) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (stopFlag.load()) break;
            if (listenerCount.load() == 0) {
                enc.reset();   // restart cleanly when someone connects again
                limiter.reset();
                drainBlocks();
                continue;
            }
            const double now = nowSeconds();
            if (have) {
                lastAudio = now;
                silenceClock = now;
            } else {
                if (now - lastAudio < kSilenceAfter) continue;
                rateIn = rate == 0 ? 48000 : rate;
                const double elapsed = std::min(0.2, std::max(0.0, now - std::max(silenceClock, lastAudio + kSilenceAfter - 0.04)));
                silenceClock = now;
                const int frames = static_cast<int>(elapsed * rateIn);
                if (frames <= 0) continue;
                block.assign(static_cast<size_t>(frames) * 2, 0.0f);
            }
            try {
                if (!enc || rateIn != rate || encBitrate != bitrate.load()) {
                    encBitrate = bitrate.load();
                    enc = std::make_unique<Mp3Encoder>(rateIn, encBitrate);
                    limiter = std::make_unique<LookaheadLimiter>(rateIn);
                    rate = rateIn;
                }
                const int n = static_cast<int>(block.size() / 2);
                const double target = volume.load();
                if (std::fabs(target - gain) > 1e-5) {
                    for (int i = 0; i < n; ++i) {
                        const float g = static_cast<float>(gain + (target - gain) * static_cast<double>(i) / n);
                        block[2 * i] *= g;
                        block[2 * i + 1] *= g;
                    }
                    gain = target;
                } else if (target != 1.0) {
                    const float g = static_cast<float>(target);
                    for (float& v : block) v *= g;
                }
                limiter->process(block.data(), block.data(), n);
                chunks.clear();
                enc->encode(block.data(), n, chunks);
            } catch (const std::exception& e) {
                qWarning() << "Stream encoder failure:" << e.what();
                enc.reset();
                continue;
            }
            if (!chunks.empty()) broadcast(chunks);
        }
    }

    // ---- HTTP -------------------------------------------------------------------------------------------------
    static void sendResponse(QTcpSocket& sock, int code, const QByteArray& body, const QByteArray& type) {
        const char* text = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 503 ? "Service Unavailable"
                         : code == 501 ? "Not Implemented" : "Bad Request";
        QByteArray h = "HTTP/1.0 " + QByteArray::number(code) + " " + text + "\r\nServer: UNIAudio\r\nContent-Type: " + type +
                       "\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nCache-Control: no-store\r\n\r\n";
        sock.write(h + body);
        sock.waitForBytesWritten(5000);
    }

    bool writeAll(QTcpSocket& sock, const QByteArray& data) {
        sock.write(data);
        while (sock.bytesToWrite() > 0) {
            if (stopFlag.load()) return false;
            if (!sock.waitForBytesWritten(5000)) return false;   // client too slow / gone
        }
        return sock.state() == QAbstractSocket::ConnectedState;
    }

    void serveStream(QTcpSocket& sock) {
        auto l = addListener();
        if (!l) { sendResponse(sock, 503, "Too many listeners", "text/plain; charset=utf-8"); return; }
        const QByteArray head = "HTTP/1.0 200 OK\r\nServer: UNIAudio\r\nContent-Type: audio/mpeg\r\nCache-Control: no-store\r\n"
                                "icy-name: UNI Audio\r\nConnection: close\r\n\r\n";
        bool ok = writeAll(sock, head);
        while (ok && running.load() && !l->dropped.load()) {
            std::shared_ptr<const QByteArray> chunk;
            {
                std::unique_lock<std::mutex> g(l->m);
                l->cv.wait_for(g, std::chrono::seconds(1), [&] { return !l->q.empty() || l->wake || stopFlag.load(); });
                if (!l->q.empty()) { chunk = l->q.front(); l->q.pop_front(); }
                else if (l->wake) break;
            }
            if (!chunk) {
                if (sock.state() != QAbstractSocket::ConnectedState) break;
                sock.waitForReadyRead(0);   // notice a closed peer
                continue;
            }
            ok = writeAll(sock, *chunk);
        }
        removeListener(l);
    }

    void serveClient(qintptr fd) {
        QTcpSocket sock;
        if (!sock.setSocketDescriptor(fd)) return;
        QByteArray req;
        const double deadline = nowSeconds() + 10.0;
        while (!stopFlag.load() && nowSeconds() < deadline && req.size() < 16384) {
            if (req.contains("\r\n\r\n") || req.contains("\n\n")) break;
            if (!sock.waitForReadyRead(200)) {
                if (sock.state() != QAbstractSocket::ConnectedState && sock.bytesAvailable() == 0) break;
                continue;
            }
            req += sock.readAll();
        }
        if (stopFlag.load()) return;
        const int eol = req.indexOf('\n');
        const QByteArray line = (eol < 0 ? req : req.left(eol)).trimmed();
        const QList<QByteArray> parts = line.split(' ');
        if (parts.size() < 2) { sendResponse(sock, 400, "Bad request", "text/plain; charset=utf-8"); return; }
        const QByteArray method = parts[0];
        QByteArray path = parts[1];
        const int q = path.indexOf('?');
        if (q >= 0) path = path.left(q);
        if (method == "HEAD") {
            sock.write("HTTP/1.0 200 OK\r\nServer: UNIAudio\r\nContent-Type: audio/mpeg\r\n\r\n");
            sock.waitForBytesWritten(2000);
            return;
        }
        if (method != "GET") { sendResponse(sock, 501, "Unsupported method", "text/plain; charset=utf-8"); return; }
        if (path == "/stream" || path == "/stream.mp3" || path == "/live") {
            serveStream(sock);
        } else if (path == "/" || path == "/index.html") {
            sendResponse(sock, 200, QByteArray(kPage), "text/html; charset=utf-8");
        } else if (path == "/status") {
            QString t;
            { std::lock_guard<std::mutex> g(textMutex); t = title; }
            QJsonObject o{{"title", t}, {"playing", playing.load()}, {"listeners", listenerCount.load()}};
            sendResponse(sock, 200, QJsonDocument(o).toJson(QJsonDocument::Compact), "application/json; charset=utf-8");
        } else {
            sendResponse(sock, 404, "Not found", "text/plain; charset=utf-8");
        }
        sock.disconnectFromHost();
        if (sock.state() != QAbstractSocket::UnconnectedState) sock.waitForDisconnected(1000);
    }

    void reapClients(bool all) {
        std::list<std::unique_ptr<Client>> dead;
        {
            std::lock_guard<std::mutex> g(clientMutex);
            for (auto it = clients.begin(); it != clients.end();) {
                if (all || (*it)->done.load()) { dead.push_back(std::move(*it)); it = clients.erase(it); }
                else ++it;
            }
        }
        for (auto& c : dead) if (c->t.joinable()) c->t.join();
    }

    void spawnClient(qintptr fd) {
        reapClients(false);
        auto c = std::make_unique<Client>();
        Client* raw = c.get();
        {
            std::lock_guard<std::mutex> g(clientMutex);
            if (static_cast<int>(clients.size()) >= kMaxClientThreads) {
                QTcpSocket s;
                if (s.setSocketDescriptor(fd)) s.abort();
                return;
            }
            clients.push_back(std::move(c));
        }
        raw->t = std::thread([this, raw, fd] {
            try { serveClient(fd); } catch (...) {}
            raw->done = true;
        });
    }
};

StreamHub::StreamHub(int port, double volume, bool allowLan, int bitrate, std::function<void()> onChange)
    : d(new Impl(this)) {
    d->port = clampPort(port);
    d->volume = std::max(0.0, std::min(1.0, volume));
    d->allowLan = allowLan;
    d->bitrate = clampBitrate(bitrate);
    d->onChange = std::move(onChange);
    d->ringSlots.resize(kRingSlots);
    for (auto& s : d->ringSlots) s.data.reset(new float[static_cast<size_t>(kSlotFrames) * 2]);
}

StreamHub::~StreamHub() { stop(); }

bool StreamHub::running() const { return d->running.load(); }
int StreamHub::listenerCount() const { return d->listenerCount.load(); }
int StreamHub::port() const { return d->port.load(); }
double StreamHub::volume() const { return d->volume.load(); }
bool StreamHub::allowLan() const { return d->allowLan.load(); }
int StreamHub::bitrate() const { return d->bitrate.load(); }

void StreamHub::setTitle(const QString& title) {
    std::lock_guard<std::mutex> g(d->textMutex);
    d->title = title;
}
void StreamHub::setPlaying(bool playing) { d->playing = playing; }

QJsonObject StreamHub::snapshot() const {
    QString err;
    { std::lock_guard<std::mutex> g(d->textMutex); err = d->error; }
    QJsonObject o;
    o["running"] = d->running.load();
    o["port"] = d->port.load();
    o["volume"] = std::round(d->volume.load() * 1000.0) / 1000.0;
    o["lan"] = d->allowLan.load();
    o["bitrate"] = d->bitrate.load();
    o["listeners"] = d->listenerCount.load();
    o["error"] = err;
    return o;
}

bool StreamHub::start() {
    std::unique_lock<std::mutex> life(d->lifeMutex);
    if (d->running.load()) return true;
    const bool lan = d->allowLan.load();
    const int port = d->port.load();
    d->stopFlag = false;

    std::mutex m;
    std::condition_variable cv;
    bool ready = false, ok = false;
    QString err;
    d->acceptor = std::thread([&, this] {
        AcceptServer server;
        server.onConnection = [this](qintptr fd) { d->spawnClient(fd); };
        const bool listening = server.listen(lan ? QHostAddress(QHostAddress::AnyIPv4) : QHostAddress(QHostAddress::LocalHost),
                                             static_cast<quint16>(port));
        {
            std::lock_guard<std::mutex> g(m);
            ok = listening;
            if (!listening) err = server.errorString();
            ready = true;
        }
        cv.notify_all();
        if (!listening) return;
        while (!d->stopFlag.load()) server.waitForNewConnection(200);
        server.close();
    });
    {
        std::unique_lock<std::mutex> g(m);
        cv.wait(g, [&] { return ready; });
    }
    if (!ok) {
        d->acceptor.join();
        {
            std::lock_guard<std::mutex> g(d->textMutex);
            d->error = QStringLiteral("bind:%1:%2").arg(port).arg(err);
        }
        qWarning().noquote() << "Stream server cannot bind" << port << ":" << err;
        life.unlock();
        d->changed();
        return false;
    }
    { std::lock_guard<std::mutex> g(d->textMutex); d->error.clear(); }
    d->drainBlocks();
    d->running = true;
    d->encoderThread = std::thread([this] { d->encodeLoop(); });
    qInfo().noquote() << "Stream server listening on" << (lan ? "0.0.0.0" : "127.0.0.1") << port;
    life.unlock();
    d->changed();
    return true;
}

void StreamHub::stop() {
    {
        std::lock_guard<std::mutex> life(d->lifeMutex);
        if (!d->running.load()) return;
        d->running = false;
        d->stopFlag = true;
        if (d->acceptor.joinable()) d->acceptor.join();
        std::vector<std::shared_ptr<Listener>> ls;
        {
            std::lock_guard<std::mutex> g(d->lmutex);
            ls.swap(d->listeners);
            d->listenerCount = 0;
        }
        for (auto& l : ls) Impl::wakeListener(*l);
        d->reapClients(true);
        if (d->encoderThread.joinable()) d->encoderThread.join();
        d->drainBlocks();
    }
    d->changed();
}

void StreamHub::configure(int port, int allowLan, double volume, int bitrate) {
    if (volume >= 0.0) d->volume = std::max(0.0, std::min(1.0, volume));
    if (bitrate >= 0) d->bitrate = clampBitrate(bitrate);   // picked up by the encoder thread
    bool restart = false;
    if (port >= 0 && clampPort(port) != d->port.load()) { d->port = clampPort(port); restart = true; }
    if (allowLan >= 0 && (allowLan != 0) != d->allowLan.load()) { d->allowLan = allowLan != 0; restart = true; }
    if (restart && d->running.load()) { stop(); start(); }
}

void StreamHub::push(const float* interleavedStereo, int frames, int rate) {
    if (!d->running.load(std::memory_order_relaxed) || d->listenerCount.load(std::memory_order_relaxed) == 0) return;
    while (frames > 0) {
        const uint64_t h = d->head.load(std::memory_order_relaxed);
        if (h - d->tail.load(std::memory_order_acquire) >= static_cast<uint64_t>(kRingSlots)) return;   // encoder behind: drop
        const int n = std::min(frames, kSlotFrames);
        auto& s = d->ringSlots[h % kRingSlots];
        std::copy(interleavedStereo, interleavedStereo + static_cast<size_t>(n) * 2, s.data.get());
        s.frames = n;
        s.rate = rate;
        d->head.store(h + 1, std::memory_order_release);
        interleavedStereo += static_cast<size_t>(n) * 2;
        frames -= n;
    }
}

}  // namespace uni
