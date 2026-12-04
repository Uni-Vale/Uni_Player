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
#include <functional>

namespace uni {
namespace {

constexpr auto kService = "org.mpris.MediaPlayer2.uni_audio";
constexpr auto kPath = "/org/mpris/MediaPlayer2";
constexpr auto kRootIface = "org.mpris.MediaPlayer2";
constexpr auto kPlayerIface = "org.mpris.MediaPlayer2.Player";
constexpr int kSourceMpris = 3;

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

struct MediaKeys::Impl {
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
    if (!d || !d->registered) return;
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
