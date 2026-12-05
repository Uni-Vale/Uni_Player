// MPRIS 2 implementation of MediaKeys (Linux).  See media_keys.h.
// The Python X11 XGrabKey fallback is intentionally not ported (see header comment).
#include "media_keys.h"

#include "common/paths.h"

#include <QCryptographicHash>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QDir>
#include <QFile>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>
#include <QDebug>
#include <dlfcn.h>

#include <atomic>
#include <functional>
#include <thread>
#include <vector>

namespace uni {
namespace {

constexpr auto kService = "org.mpris.MediaPlayer2.uni_audio";
constexpr auto kPath = "/org/mpris/MediaPlayer2";
constexpr auto kRootIface = "org.mpris.MediaPlayer2";
constexpr auto kPlayerIface = "org.mpris.MediaPlayer2.Player";
constexpr int kSourceMpris = 3;
constexpr int kSourceX11 = 4;

// Shared mutable state read by the adaptors' properties.
struct MprisState {
    QString status = QStringLiteral("Stopped");
    QString title, artist, album, artUrl;
    qint64 lengthUs = 0;
    qint64 positionUs = 0;
    quint64 trackSerial = 0;
};

class MprisPlayerAdaptor;

class MprisHost : public QObject {
    Q_OBJECT
public:
    explicit MprisHost(QObject* parent = nullptr) : QObject(parent) {}
};

class MprisRootAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2")
    Q_PROPERTY(bool CanQuit READ canQuit)
    Q_PROPERTY(bool CanRaise READ canRaise)
    Q_PROPERTY(bool HasTrackList READ hasTrackList)
    Q_PROPERTY(QString Identity READ identity)
    Q_PROPERTY(QString DesktopEntry READ desktopEntry)
    Q_PROPERTY(QStringList SupportedUriSchemes READ schemes)
    Q_PROPERTY(QStringList SupportedMimeTypes READ mimeTypes)
public:
    explicit MprisRootAdaptor(QObject* parent) : QDBusAbstractAdaptor(parent) {}
    bool canQuit() const { return false; }
    bool canRaise() const { return true; }   // hint only; the backend does not own a window
    bool hasTrackList() const { return false; }
    QString identity() const { return QStringLiteral("UNI Audio"); }
    QString desktopEntry() const { return QStringLiteral("uni_audio"); }
    QStringList schemes() const { return {QStringLiteral("file")}; }
    QStringList mimeTypes() const {
        return {QStringLiteral("audio/mpeg"), QStringLiteral("audio/flac"), QStringLiteral("audio/ogg"),
                QStringLiteral("audio/wav"), QStringLiteral("audio/mp4")};
    }
public slots:
    void Raise() {}
    void Quit() {}
};

class MprisPlayerAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QString PlaybackStatus READ playbackStatus)
    Q_PROPERTY(QString LoopStatus READ loopStatus)
    Q_PROPERTY(double Rate READ rate)
    Q_PROPERTY(bool Shuffle READ shuffle)
    Q_PROPERTY(QVariantMap Metadata READ metadata)
    Q_PROPERTY(double Volume READ volume)
    Q_PROPERTY(qlonglong Position READ position)
    Q_PROPERTY(double MinimumRate READ minRate)
    Q_PROPERTY(double MaximumRate READ maxRate)
    Q_PROPERTY(bool CanGoNext READ yes)
    Q_PROPERTY(bool CanGoPrevious READ yes)
    Q_PROPERTY(bool CanPlay READ yes)
    Q_PROPERTY(bool CanPause READ yes)
    Q_PROPERTY(bool CanSeek READ no)
    Q_PROPERTY(bool CanControl READ yes)
public:
    MprisPlayerAdaptor(QObject* parent, MprisState* st, std::function<void(const QString&)> post)
        : QDBusAbstractAdaptor(parent), m_st(st), m_post(std::move(post)) {}

    QString playbackStatus() const { return m_st->status; }
    QString loopStatus() const { return QStringLiteral("None"); }
    double rate() const { return 1.0; }
    bool shuffle() const { return false; }
    double volume() const { return 1.0; }
    qlonglong position() const { return m_st->positionUs; }
    double minRate() const { return 1.0; }
    double maxRate() const { return 1.0; }
    bool yes() const { return true; }
    bool no() const { return false; }
    QVariantMap metadata() const {
        QVariantMap m;
        m.insert(QStringLiteral("mpris:trackid"),
                 QVariant::fromValue(QDBusObjectPath(QStringLiteral("/org/uni_audio/track/%1").arg(m_st->trackSerial))));
        m.insert(QStringLiteral("xesam:title"), m_st->title.isEmpty() ? QStringLiteral("UNI Audio") : m_st->title);
        m.insert(QStringLiteral("xesam:artist"),
                 m_st->artist.isEmpty() ? QStringList() : QStringList{m_st->artist});
        m.insert(QStringLiteral("xesam:album"), m_st->album);
        if (m_st->lengthUs > 0) m.insert(QStringLiteral("mpris:length"), QVariant::fromValue<qlonglong>(m_st->lengthUs));
        if (!m_st->artUrl.isEmpty()) m.insert(QStringLiteral("mpris:artUrl"), m_st->artUrl);
        return m;
    }

    // Emits org.freedesktop.DBus.Properties.PropertiesChanged for the given property names.
    void notify(const QStringList& names) {
        QVariantMap changed;
        for (const QString& n : names) {
            if (n == QLatin1String("PlaybackStatus")) changed.insert(n, playbackStatus());
            else if (n == QLatin1String("Metadata")) changed.insert(n, metadata());
            else if (n == QLatin1String("Position")) changed.insert(n, QVariant::fromValue<qlonglong>(position()));
        }
        if (changed.isEmpty()) return;
        QDBusMessage sig = QDBusMessage::createSignal(QString::fromLatin1(kPath),
                                                      QStringLiteral("org.freedesktop.DBus.Properties"),
                                                      QStringLiteral("PropertiesChanged"));
        sig << QString::fromLatin1(kPlayerIface) << changed << QStringList();
        QDBusConnection::sessionBus().send(sig);
    }

public slots:
    void Play() { m_post(QStringLiteral("play")); }
    void Pause() { m_post(QStringLiteral("pause")); }
    void PlayPause() { m_post(QStringLiteral("toggle")); }
    void Stop() { m_post(QStringLiteral("stop")); }
    void Next() { m_post(QStringLiteral("next")); }
    void Previous() { m_post(QStringLiteral("previous")); }
    void Seek(qlonglong) {}                                  // CanSeek = false
    void SetPosition(const QDBusObjectPath&, qlonglong) {}   // CanSeek = false
    void OpenUri(const QString&) {}

signals:
    void Seeked(qlonglong position);

private:
    MprisState* m_st;
    std::function<void(const QString&)> m_post;
};

}  // namespace


// ---------------------------------------------------------------------------------------------------
// X11 XGrabKey fallback (port of _X11MediaKeyThread): used only when MPRIS cannot be registered.
// libX11 is loaded with dlopen and the few needed structures are declared here, so neither the X11
// headers nor a link dependency are required.
struct XKeyEv {
    int type; unsigned long serial; int send_event; void* display; unsigned long window, root, subwindow, time;
    int x, y, x_root, y_root; unsigned state; unsigned keycode; int same_screen;
};
union XEv { int type; XKeyEv key; long pad[24]; };

extern "C" int uniX11IgnoreError(void*, void*) { return 0; }   // never let Xlib's default handler exit() us

class X11KeyThread {
public:
    X11KeyThread(std::shared_ptr<detail::ActionSink> sink, MediaKeys* owner) : m_sink(std::move(sink)), m_owner(owner) {}
    ~X11KeyThread() { stop(); }
    bool start() {
        void* lib = dlopen("libX11.so.6", RTLD_NOW);
        if (!lib) { qInfo() << "libX11 not available; X11 media-key fallback disabled"; return false; }
        m_lib = lib;
        m_thread = std::thread([this] { run(); });
        // wait for the grab result
        for (int i = 0; i < 100 && !m_ready.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return m_active.load();
    }
    void stop() {
        m_stop = true;
        if (m_thread.joinable()) m_thread.join();
        if (m_lib) { dlclose(m_lib); m_lib = nullptr; }
        m_active = false;
    }
private:
    struct Key { unsigned long sym; const char* action; };
    void run() {
        using OpenFn = void* (*)(const char*);
        using RootFn = unsigned long (*)(void*);
        using KeycodeFn = unsigned char (*)(void*, unsigned long);
        using GrabFn = int (*)(void*, int, unsigned, unsigned long, int, int, int);
        using UngrabFn = int (*)(void*, int, unsigned, unsigned long);
        using SelectFn = int (*)(void*, unsigned long, long);
        using PendingFn = int (*)(void*);
        using NextFn = int (*)(void*, XEv*);
        using VoidFn = int (*)(void*);
        using ErrFn = void* (*)(int (*)(void*, void*));
        using SyncFn = int (*)(void*, int);
        auto sym = [this](const char* n) { return dlsym(m_lib, n); };
        auto xOpen = reinterpret_cast<OpenFn>(sym("XOpenDisplay"));
        auto xRoot = reinterpret_cast<RootFn>(sym("XDefaultRootWindow"));
        auto xKeycode = reinterpret_cast<KeycodeFn>(sym("XKeysymToKeycode"));
        auto xGrab = reinterpret_cast<GrabFn>(sym("XGrabKey"));
        auto xUngrab = reinterpret_cast<UngrabFn>(sym("XUngrabKey"));
        auto xSelect = reinterpret_cast<SelectFn>(sym("XSelectInput"));
        auto xPending = reinterpret_cast<PendingFn>(sym("XPending"));
        auto xNext = reinterpret_cast<NextFn>(sym("XNextEvent"));
        auto xFlush = reinterpret_cast<VoidFn>(sym("XFlush"));
        auto xSync = reinterpret_cast<SyncFn>(sym("XSync"));
        auto xClose = reinterpret_cast<VoidFn>(sym("XCloseDisplay"));
        auto xErr = reinterpret_cast<ErrFn>(sym("XSetErrorHandler"));
        if (!xOpen || !xRoot || !xKeycode || !xGrab || !xUngrab || !xSelect || !xPending || !xNext || !xFlush || !xClose) {
            m_ready = true; return;
        }
        if (xErr) xErr(&uniX11IgnoreError);
        void* display = xOpen(nullptr);
        if (!display) {
            qInfo() << "X11 display unavailable; X11 media-key fallback disabled";
            m_ready = true; return;
        }
        const unsigned long root = xRoot(display);
        xSelect(display, root, 1);   // KeyPressMask
        static const Key keys[] = {
            {0x1008FF14, "toggle"},    // XF86AudioPlay
            {0x1008FF31, "pause"},     // XF86AudioPause
            {0x1008FF15, "stop"},      // XF86AudioStop
            {0x1008FF16, "previous"},  // XF86AudioPrev
            {0x1008FF17, "next"},      // XF86AudioNext
        };
        std::vector<std::pair<int, const char*>> grabbed;
        for (const Key& k : keys) {
            const int code = xKeycode(display, k.sym);
            if (!code) continue;
            xGrab(display, code, 0x8000 /*AnyModifier: Num/Caps Lock do not block*/, root, 1, 1, 1);
            grabbed.emplace_back(code, k.action);
        }
        xFlush(display);
        if (xSync) xSync(display, 0);
        qInfo() << "X11 media-key listener active (" << int(grabbed.size()) << "keys )";
        m_active = !grabbed.empty();
        m_ready = true;

        XEv ev;
        while (!m_stop.load()) {
            while (xPending(display)) {
                xNext(display, &ev);
                if (ev.type != 2) continue;   // KeyPress
                for (const auto& g : grabbed) {
                    if (static_cast<int>(ev.key.keycode) != g.first) continue;
                    const QString act = QString::fromLatin1(g.second);
                    m_sink->post(act, kSourceX11, [this](const QString& a) { emit m_owner->action(a); });
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        for (const auto& g : grabbed) xUngrab(display, g.first, 0x8000, root);
        xClose(display);
    }

    std::shared_ptr<detail::ActionSink> m_sink;
    MediaKeys* m_owner;
    void* m_lib = nullptr;
    std::thread m_thread;
    std::atomic<bool> m_stop{false}, m_ready{false}, m_active{false};
};

struct MediaKeys::Impl {
    std::unique_ptr<X11KeyThread> x11;
    std::shared_ptr<detail::ActionSink> sink;
    MprisState st;
    std::unique_ptr<MprisHost> host;
    MprisPlayerAdaptor* player = nullptr;   // owned by host
    bool registered = false;
    QString lastArtKey;
    QString lastArtUrl;
};

MediaKeys::MediaKeys(QObject* parent) : QObject(parent), d(new Impl) {
    d->sink = std::make_shared<detail::ActionSink>(this);
}

MediaKeys::~MediaKeys() { stop(); if (d && d->sink) d->sink->detach(); }

bool MediaKeys::start() {
    if (d->registered || d->x11) return true;
    if (startMpris()) return true;
    // MPRIS unavailable (no session bus / name taken): X11 XGrabKey fallback, like the Python version.
    try {
        d->sink->attach(this);
        auto t = std::make_unique<X11KeyThread>(d->sink, this);
        if (t->start()) { d->x11 = std::move(t); qInfo() << "Headset media keys enabled (X11 fallback)"; return true; }
    } catch (const std::exception& e) {
        qWarning() << "X11 media-key fallback failed:" << e.what();
    }
    return false;
}

bool MediaKeys::startMpris() {
    if (d->registered) return true;
    try {
        QDBusConnection bus = QDBusConnection::sessionBus();
        if (!bus.isConnected()) {
            qInfo() << "No D-Bus session bus; MPRIS media keys are unavailable";
            return false;
        }
        d->host = std::make_unique<MprisHost>();
        new MprisRootAdaptor(d->host.get());
        auto sink = d->sink;
        d->player = new MprisPlayerAdaptor(d->host.get(), &d->st, [this, sink](const QString& a) {
            sink->post(a, kSourceMpris, [this](const QString& act) { emit action(act); });
        });
        if (!bus.registerService(QString::fromLatin1(kService))) {
            qInfo() << "MPRIS service name is already taken; media keys disabled";
            d->host.reset(); d->player = nullptr;
            return false;
        }
        if (!bus.registerObject(QString::fromLatin1(kPath), d->host.get(), QDBusConnection::ExportAdaptors)) {
            qWarning() << "MPRIS object registration failed";
            bus.unregisterService(QString::fromLatin1(kService));
            d->host.reset(); d->player = nullptr;
            return false;
        }
        d->registered = true;
        qInfo() << "MPRIS media-key service registered as" << kService;
        return true;
    } catch (const std::exception& e) {
        qWarning() << "MPRIS registration failed:" << e.what();
        return false;
    }
}

void MediaKeys::stop() {
    if (!d) return;
    d->x11.reset();
    if (!d->registered) return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    bus.unregisterObject(QString::fromLatin1(kPath));
    bus.unregisterService(QString::fromLatin1(kService));
    d->player = nullptr;
    d->host.reset();
    d->registered = false;
}

void MediaKeys::setMetadata(const QString& title, const QString& artist, const QString& album, const QByteArray& coverPng) {
    d->st.title = title; d->st.artist = artist; d->st.album = album;
    d->st.lengthUs = 0;
    d->st.trackSerial++;
    // Cover -> file:// PNG in the cache dir (content-addressed, so identical covers are reused).
    QString url;
    if (!coverPng.isEmpty()) {
        const QString key = QString::fromLatin1(QCryptographicHash::hash(coverPng, QCryptographicHash::Sha1).toHex());
        if (key == d->lastArtKey) {
            url = d->lastArtUrl;
        } else {
            const QString path = QDir(uni::paths::cacheDir()).filePath(QStringLiteral("mpris_cover_%1.png").arg(key.left(16)));
            bool ok = QFile::exists(path);
            if (!ok) {
                QFile f(path);
                ok = f.open(QIODevice::WriteOnly) && f.write(coverPng) == coverPng.size();
                if (!ok) qWarning() << "Could not write MPRIS cover" << path;
            }
            if (ok) url = QUrl::fromLocalFile(path).toString();
            d->lastArtKey = key; d->lastArtUrl = url;
        }
    }
    d->st.artUrl = url;
    if (d->player) d->player->notify({QStringLiteral("Metadata")});
}

void MediaKeys::setCoverStyle(bool, int) {}

void MediaKeys::setStatus(const QString& status) {
    const QString s = status == QLatin1String("playing") ? QStringLiteral("Playing")
                    : status == QLatin1String("paused")  ? QStringLiteral("Paused")
                                                         : QStringLiteral("Stopped");
    if (s == d->st.status) return;
    d->st.status = s;
    if (d->player) d->player->notify({QStringLiteral("PlaybackStatus")});
}

void MediaKeys::setPosition(double pos, double duration) {
    d->st.positionUs = qint64(qMax(0.0, pos) * 1e6);
    const qint64 len = duration > 0 ? qint64(duration * 1e6) : 0;
    const bool lenChanged = len != d->st.lengthUs;
    d->st.lengthUs = len;
    // Position is polled by clients (no PropertiesChanged per MPRIS); length lives in Metadata.
    if (lenChanged && d->player) d->player->notify({QStringLiteral("Metadata")});
}

}  // namespace uni

#include "media_keys_linux.moc"
