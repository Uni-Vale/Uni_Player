#include "bridge.h"

#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QJSValue>
#include <QUrl>
#include <QtDebug>
#include <algorithm>
#include <chrono>
#include <cmath>

#include "backend/media/tags.h"
#include "backend_control.h"
#include "common/constants.h"
#include "common/i18n.h"
#include "common/icons.h"
#include "common/paths.h"
#include "common/protocol.h"
#include "common/settings.h"
#include "common/styles.h"
#include "fs_browser.h"
#include "ipc_client.h"

namespace uni {

using i18n::tr;

namespace {

double monotonicSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double num(const QJsonValue& v, double def) { return v.isDouble() ? v.toDouble() : def; }
QJsonValue nullIfMissing(const QJsonValue& v) { return v.isUndefined() ? QJsonValue(QJsonValue::Null) : v; }
double clampd(double v, double lo, double hi) { return std::max(lo, std::min(hi, v)); }

QString sanitizeName(const QString& in) {
    QString out;
    for (QChar ch : in) {
        const bool bad = QStringLiteral("<>:\"/\\|?*").contains(ch) || ch.unicode() < 32;
        out.append(bad ? QChar('_') : ch);
    }
    int b = 0, e = static_cast<int>(out.size());
    while (b < e && (out[b] == ' ' || out[b] == '.')) ++b;
    while (e > b && (out[e - 1] == ' ' || out[e - 1] == '.')) --e;
    return out.mid(b, e - b);
}

// pathlib.Path(...).stem / .suffix
void splitStem(const QString& path, QString& stem, QString& ext) {
    QString name = QFileInfo(path).fileName();
    const qsizetype dot = name.lastIndexOf('.');
    if (dot <= 0 || dot == name.size() - 1) {
        stem = name;
        ext.clear();
        return;
    }
    stem = name.left(dot);
    ext = name.mid(dot);
}

}  // namespace

UiBridge::UiBridge(UiIpcClient* ipc, bool autostartBackend, QObject* parent) : QObject(parent), m_ipc(ipc) {
    m_queue.setParent(this);
    const QString noAuto = qEnvironmentVariable("UNI_AUDIO_NO_AUTOSTART", "0").trimmed().toLower();
    m_autostartEnabled = autostartBackend && !(noAuto == "1" || noAuto == "true" || noAuto == "yes");
    const QString noPulse = qEnvironmentVariable("UNI_AUDIO_NO_PULSE", "0").trimmed().toLower();
    m_pulseEnabled = !(noPulse == "1" || noPulse == "true" || noPulse == "yes");
    m_exportInfo = {{"state", "idle"}, {"progress", 0.0}};

    const QJsonObject defaults = protocol::initialSettings();
    QJsonObject saved = defaults;
    try {
        saved = SettingsStore().load();
    } catch (...) {
        saved = defaults;
    }
    m_language = i18n::setLanguage(saved.value("language").toString());
    const QJsonObject dirs = saved.value("last_dirs").toObject();
    for (auto it = dirs.begin(); it != dirs.end(); ++it) m_lastDirs[it.key()] = it.value().toString();
    m_exportDir = m_lastDirs.value("export");

    QJsonObject stream = saved.value("stream").isObject() ? saved.value("stream").toObject()
                                                          : defaults.value("stream").toObject();
    stream["running"] = false;
    stream["listeners"] = 0;
    stream["error"] = "";
    const QJsonObject app = appState(saved.value("app").isObject() ? saved.value("app") : defaults.value("app"));
    QJsonObject player{
        {"status", "idle"},
        {"position", 0.0},
        {"duration", 0.0},
        {"buffering", false},
        {"speed", kDefaultSpeed},
        {"volume", kDefaultVolume},
        {"fade_ms", kDefaultFadeMs},
        {"language", m_language},
        {"app", app},
        {"stream", stream},
        {"repeat", "off"},
        {"shuffle", false},
        {"reverb", defaults.value("reverb")},
        {"echo", defaults.value("echo")},
        {"track", QJsonValue::Null},
        {"queue_index", -1},
        {"device", QJsonValue::Null},
        {"outputs", QJsonArray()},
        {"output_lost", QJsonValue::Null},
        {"scanning", false},
        {"error", QJsonValue::Null},
        {"engine_status", "idle"},
    };
    m_player = player.toVariantMap();

    connect(m_ipc, &UiIpcClient::messageReceived, this, [this](const QJsonObject& m) { m_incoming.push_back(m); });

    m_openTimer.setSingleShot(true);
    m_openTimer.setInterval(350);
    connect(&m_openTimer, &QTimer::timeout, this, &UiBridge::flushPendingOpen);
    m_timer.setInterval(25);
    connect(&m_timer, &QTimer::timeout, this, &UiBridge::poll);
    m_timer.start();

    m_autostartTimer.setInterval(1000);
    connect(&m_autostartTimer, &QTimer::timeout, this, &UiBridge::maybeAutostartBackend);
    m_autostartTimer.start();
    // Give the first IPC dial a moment to find an already-running backend before spawning one.
    QTimer::singleShot(450, this, &UiBridge::maybeAutostartBackend);
}

UiBridge::~UiBridge() = default;

void UiBridge::send(const QString& cmd, const QJsonObject& data) { m_ipc->sendCommand(cmd, data); }

// ---------------------------------------------------------------------------
// Properties
// ---------------------------------------------------------------------------
QVariantMap UiBridge::aboutInfo() const {
    if (!m_aboutLoaded) {
        m_aboutLoaded = true;
        QString iconUrl;
        try {
            iconUrl = QUrl::fromLocalFile(icons::appIconPath()).toString();
        } catch (...) {
            qDebug() << "About icon unavailable";
        }
        m_aboutCache = about::aboutInfo(iconUrl).toVariantMap();
    }
    return m_aboutCache;
}

QString UiBridge::grainSource() const {
    try {
        const QString path = textures::grainPath();
        return (!path.isEmpty() && QFileInfo::exists(path)) ? QUrl::fromLocalFile(path).toString() : QString();
    } catch (...) {
        qDebug() << "Grain texture unavailable";
        return {};
    }
}

QVariantList UiBridge::uiStyles() const { return styles::stylesPayload().toVariantList(); }
QVariantMap UiBridge::translations() const { return i18n::translations(); }

void UiBridge::setGraphicsInfo(const QString& graphics, const QString& blur) {
    m_graphicsInfo = graphics;
    m_blurInfo = blur;
    emit graphicsChanged();
}

// ---------------------------------------------------------------------------
// Incoming messages
// ---------------------------------------------------------------------------
void UiBridge::poll() {
    int processed = 0;
    while (processed < 200 && !m_incoming.empty()) {
        QJsonObject message = std::move(m_incoming.front());
        m_incoming.pop_front();
        ++processed;
        handleMessage(message);
    }
    const bool connected = m_ipc->connected();
    if (connected != m_connected) setConnected(connected);
    const int epoch = m_ipc->connectionEpoch();
    if (epoch != m_connectionEpoch) {
        m_connectionEpoch = epoch;
        emit connectionEpochChanged();
    }
}

void UiBridge::setConnected(bool connected) {
    if (connected == m_connected) return;
    m_connected = connected;
    emit connectedChanged();
    if (connected) {
        m_backendLaunchCount = 0;
        m_lastBackendLaunch = -1e9;
        setBackendStarting(false);
        m_lastBackendError.clear();
        if (!m_error.isEmpty()) {
            m_error.clear();
            emit errorChanged();
        }
        flushPendingOpen();
    } else {
        m_noticeSeenValid = false;
        if (m_level != 0.0) {
            m_level = 0.0;
            emit levelChanged();
        }
    }
}

void UiBridge::setBackendStarting(bool starting) {
    if (starting == m_backendStarting) return;
    m_backendStarting = starting;
    emit backendStartingChanged();
}

// A status transition, not a notification: normal startup never produces a toast.  Only a real
// failure to launch is surfaced as an error.
void UiBridge::maybeAutostartBackend() {
    if (!m_autostartEnabled || m_connected) return;
    if (backendctl::backendRunning()) {
        setBackendStarting(true);
        return;
    }
    const double now = monotonicSeconds();
    if (m_backendStarting) {
        // Allow the process to publish its endpoint; after a timeout treat the launch as failed.
        if (now - m_lastBackendLaunch < 8.0) return;
        setBackendStarting(false);
    }
    if (m_backendLaunchCount >= 3) return;
    if (now - m_lastBackendLaunch < 5.0) return;
    m_lastBackendLaunch = now;
    ++m_backendLaunchCount;
    const auto [started, error] = backendctl::launchBackend();
    if (started) {
        setBackendStarting(true);
        qInfo() << "Backend not running; started it automatically";
    } else {
        setBackendStarting(false);
        setError(error.isEmpty() ? tr("Не удалось запустить backend") : error);
    }
}

void UiBridge::handleMessage(const QJsonObject& message) {
    const QString kind = message.value("kind").toString();
    const QJsonValue dataV = message.value("data");
    const bool isDict = dataV.isObject();
    const QJsonObject data = dataV.toObject();
    if (kind == "connection") {
        setConnected(isDict && data.value("connected").toBool(false));
        return;
    }
    if (kind == "state" && isDict) {
        applyState(data);
        return;
    }
    if (kind == "progress" && isDict) {
        applyProgress(data);
        return;
    }
    if (kind == "level" && isDict) {
        const double value = clampd(num(data.value("level"), 0.0), 0.0, 1.0);
        if (std::abs(value - m_level) > 1e-3) {
            m_level = value;
            emit levelChanged();
        }
        return;
    }
    if (kind == "ack") {
        if (isDict && !data.value("ok").toBool(true)) {
            const QString m = data.value("message").toString();
            setError(m.isEmpty() ? tr("Команда отклонена backend-ом") : m);
        }
        return;
    }
    if (kind == "error" && isDict) {
        const QString m = data.value("message").toString();
        setError(m.isEmpty() ? tr("Ошибка IPC") : m);
        return;
    }
    if (kind == "event" && isDict && data.value("event").toString() == "backend_exit") {
        // Deliberate exit (tray menu / quit button): follow it, do not relaunch.
        m_autostartEnabled = false;
        m_autostartTimer.stop();
        emit quitRequested();
        return;
    }
    if (kind == "event" && isDict) {
        // The backend only sends notifications for failures.  Never turn a normal
        // "track changed"/"backend started" event into an error toast.
        QString severity = data.value("severity").toString();
        if (severity.isEmpty()) severity = data.value("level").toString();
        if (severity.isEmpty()) severity = "info";
        severity = severity.toLower();
        const QString text = data.value("message").toString();
        if (!text.isEmpty() && (severity == "error" || severity == "critical" || severity == "fatal"))
            setError(text);
        else if (!text.isEmpty())
            qInfo().noquote() << "Backend event" << (data.value("event").toString().isEmpty() ? "event" : data.value("event").toString()) << ":" << text;
    }
}

QJsonObject UiBridge::streamState(const QJsonValue& raw) {
    QJsonObject base = protocol::initialSettings().value("stream").toObject();
    base["running"] = false;
    base["listeners"] = 0;
    base["error"] = "";
    if (raw.isObject()) {
        const QJsonObject r = raw.toObject();
        for (auto it = r.begin(); it != r.end(); ++it)
            if (base.contains(it.key())) base[it.key()] = it.value();
    }
    return base;
}

QJsonObject UiBridge::appState(const QJsonValue& raw) const {
    QJsonObject base = protocol::initialSettings().value("app").toObject();
    if (raw.isObject()) {
        const QJsonObject r = raw.toObject();
        for (auto it = r.begin(); it != r.end(); ++it)
            if (base.contains(it.key())) base[it.key()] = it.value();
    }
    // The UI only ever sees the values of the active style (locked view settings applied).
    return styles::effectiveApp(base);
}

void UiBridge::applyState(const QJsonObject& state) {
    m_stateVersion = state.value("state_version").isDouble() ? static_cast<qint64>(state.value("state_version").toDouble()) : 0;
    const QJsonValue trackV = state.value("track");
    setExport(state.value("export"));
    applyNotice(state.value("notice"));

    const QJsonObject defaults = protocol::initialSettings();
    QJsonObject reverb = defaults.value("reverb").toObject();
    if (state.value("reverb").isObject()) {
        const QJsonObject r = state.value("reverb").toObject();
        for (auto it = r.begin(); it != r.end(); ++it) reverb[it.key()] = it.value();
    }
    QJsonObject echo = defaults.value("echo").toObject();
    if (state.value("echo").isObject()) {
        const QJsonObject r = state.value("echo").toObject();
        for (auto it = r.begin(); it != r.end(); ++it) echo[it.key()] = it.value();
    }
    QJsonArray outputs;
    for (const QJsonValue& o : state.value("outputs").toArray())
        if (o.isObject()) outputs.append(o);

    const double speed = num(state.value("speed"), kDefaultSpeed);
    const QString status = state.value("status").isString() ? state.value("status").toString() : "idle";
    const QJsonValue repeat = state.value("repeat").isUndefined() ? QJsonValue("off") : state.value("repeat");
    const QString lang = i18n::normalize(state.value("language").isUndefined() ? m_language
                                                                              : state.value("language").toString());
    QJsonObject player{
        {"status", status},
        {"position", num(state.value("position"), 0.0)},
        {"duration", num(state.value("duration"), 0.0)},
        {"buffering", state.value("buffering").toBool(false)},
        {"speed", speed == 0.0 ? kDefaultSpeed : speed},
        {"volume", num(state.value("volume"), kDefaultVolume)},
        {"fade_ms", static_cast<int>(num(state.value("fade_ms"), kDefaultFadeMs))},
        {"language", lang},
        {"app", appState(state.value("app"))},
        {"stream", streamState(state.value("stream"))},
        {"repeat", repeat},
        {"shuffle", state.value("shuffle").toBool(false)},
        {"reverb", reverb},
        {"echo", echo},
        {"track", trackV.isObject() ? trackV : QJsonValue(QJsonValue::Null)},
        {"queue_index", static_cast<int>(num(state.value("queue_index"), -1))},
        {"device", state.value("device").isObject() ? state.value("device") : QJsonValue(QJsonValue::Null)},
        {"outputs", outputs},
        {"output_lost", state.value("output_lost").isString() ? state.value("output_lost") : QJsonValue(QJsonValue::Null)},
        {"scanning", state.value("scanning").toBool(false)},
        {"error", nullIfMissing(state.value("error"))},
        {"engine_status", status},
    };
    m_player = player.toVariantMap();
    if (lang != m_language) {
        m_language = i18n::setLanguage(lang);
        emit languageChanged();
    }
    if (state.value("last_dirs").isObject()) {
        const QJsonObject dirs = state.value("last_dirs").toObject();
        for (auto it = dirs.begin(); it != dirs.end(); ++it)
            if (it.value().isString()) m_lastDirs[it.key()] = it.value().toString();
    }
    emit playerChanged();

    const QString cover = state.value("cover").toString();
    if (state.value("cover").isUndefined() || state.value("cover").isString() || state.value("cover").isNull()) {
        if (cover != m_cover) {
            m_cover = cover;
            emit coverChanged();
        }
    }

    QJsonArray queue;
    for (const QJsonValue& item : state.value("queue").toArray())
        if (item.isObject()) queue.append(item);
    m_queue.replace(queue);

    const QString backendError = state.value("error").isString() ? state.value("error").toString() : QString();
    if (!backendError.isEmpty()) {
        // A repeated snapshot of the same persistent error must not re-open a dismissed toast.
        if (backendError != m_lastBackendError) {
            m_lastBackendError = backendError;
            setError(backendError);
        }
    } else if (!m_error.isEmpty()) {
        // A successful full state without an error means the previous one was resolved.
        m_lastBackendError.clear();
        m_error.clear();
        emit errorChanged();
    }
}

void UiBridge::setExport(const QJsonValue& info) {
    if (!info.isObject()) return;
    const QJsonObject o = info.toObject();
    QVariantMap clean{{"state", o.value("state").isUndefined() ? QStringLiteral("idle") : o.value("state").toString()},
                      {"progress", num(o.value("progress"), 0.0)}};
    if (clean != m_exportInfo) {
        m_exportInfo = clean;
        emit exportChanged();
    }
}

void UiBridge::applyNotice(const QJsonValue& notice) {
    if (!notice.isObject()) return;
    const QJsonObject n = notice.toObject();
    if (!n.value("id").isDouble() && !n.value("id").isUndefined()) return;
    const qint64 id = static_cast<qint64>(num(n.value("id"), 0));
    if (!m_noticeSeenValid) {
        // First snapshot after (re)connecting: an old notice is not news.
        m_noticeSeenValid = true;
        m_noticeSeen = id;
        return;
    }
    if (id > m_noticeSeen) {
        m_noticeSeen = id;
        const QString text = n.value("text").toString();
        if (!text.isEmpty()) {
            m_notice = text;
            emit noticeChanged();
        }
    }
}

void UiBridge::applyProgress(const QJsonObject& progress) {
    const qint64 version = progress.value("state_version").isDouble()
                               ? static_cast<qint64>(progress.value("state_version").toDouble())
                               : m_stateVersion;
    QVariantMap player = m_player;
    auto pick = [&](const char* key, const QVariant& cur) {
        const QJsonValue v = progress.value(key);
        return v.isUndefined() ? cur : v.toVariant();
    };
    player["status"] = pick("status", player.value("status"));
    player["position"] = progress.contains("position") ? num(progress.value("position"), 0.0) : player.value("position").toDouble();
    player["duration"] = progress.contains("duration") ? num(progress.value("duration"), 0.0) : player.value("duration").toDouble();
    player["buffering"] = progress.contains("buffering") ? progress.value("buffering").toBool(false) : player.value("buffering").toBool();
    const QString deviceName = progress.value("device_name").toString();
    if (player.value("device").toMap().isEmpty() && !deviceName.isEmpty())
        player["device"] = QVariantMap{{"name", deviceName}};
    setExport(progress.value("export"));
    m_player = player;
    emit playerChanged();
    if (version > m_stateVersion) {
        // A full state was missed (e.g. reconnect).  Ask once per new version.
        m_stateVersion = version;
        send("request_state");
    }
}

void UiBridge::reportError(const QString& messageIn) {
    const QString message = messageIn.trimmed();
    if (message.isEmpty()) return;
    m_error = message;
    m_lastBackendError = message;
    emit errorChanged();
    qWarning().noquote() << "UI error:" << message;
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
void UiBridge::togglePlay() { send("toggle"); }
void UiBridge::play() { send("play"); }
void UiBridge::pause() { send("pause"); }

void UiBridge::seekTo(double seconds) {
    const double duration = m_player.value("duration").toDouble();
    double value = std::max(0.0, seconds);
    if (duration > 0) value = std::min(value, duration);
    send("seek", {{"position", value}});
}

void UiBridge::setVolume(double value) { send("set_volume", {{"value", clampd(value, 0.0, 1.0)}}); }
void UiBridge::setSpeed(double value) { send("set_speed", {{"value", clampd(value, 0.25, 4.0)}}); }
void UiBridge::setAppFlag(const QString& key, bool value) { send("set_app", {{key, value}}); }

void UiBridge::openExternal(const QString& url) {
    // Only the links configured in about.py can be opened from QML.
    if (about::allowedLinks().contains(url)) QDesktopServices::openUrl(QUrl(url));
}

void UiBridge::copyToClipboard(const QString& text) {
    if (QClipboard* cb = QGuiApplication::clipboard()) cb->setText(text);
}

void UiBridge::setStyleParam(const QString& key, double value) {
    if (styles::params().contains(key)) send("set_app", {{key, styles::clampParam(key, value)}});
}

void UiBridge::setUiStyle(const QString& styleId) {
    if (styles::styleIds().contains(styleId)) send("set_app", {{"ui_style", styleId}});
}

void UiBridge::setOutputDevice(const QString& key) { send("set_app", {{"output_device", key}}); }
void UiBridge::refreshOutputs() { send("refresh_outputs"); }
void UiBridge::setGlassOpacity(double value) { send("set_app", {{"glass_opacity", value}}); }
void UiBridge::setStreamBitrate(int kbps) { send("set_stream", {{"bitrate", kbps}}); }

void UiBridge::setLanguage(const QString& langIn) {
    const QString lang = i18n::normalize(langIn);
    if (lang == m_language) return;
    // Apply locally right away so the UI switches without waiting for the backend round trip.
    m_language = i18n::setLanguage(lang);
    emit languageChanged();
    send("set_language", {{"lang", lang}});
}

void UiBridge::setStreamEnabled(bool enabled) { send("set_stream", {{"enabled", enabled}}); }
void UiBridge::setStreamVolume(double value) { send("set_stream", {{"volume", clampd(value, 0.0, 1.0)}}); }
void UiBridge::setStreamLan(bool enabled) { send("set_stream", {{"lan", enabled}}); }

void UiBridge::setStreamPort(int port) {
    if (port >= 1024 && port <= 65535)
        send("set_stream", {{"port", port}});
    else
        setError(tr("Порт должен быть от 1024 до 65535"));
}

QString UiBridge::lastDir(const QString& kind) {
    const QString path = m_lastDirs.value(kind);
    return (!path.isEmpty() && QFileInfo(path).isDir()) ? path : QString();
}

void UiBridge::rememberDir(const QString& kind, const QString& path) {
    if (!path.isEmpty() && m_lastDirs.value(kind) != path) {
        m_lastDirs[kind] = path;
        send("set_last_dir", {{"kind", kind}, {"path", path}});
    }
}

void UiBridge::setFade(double ms) {
    const int v = static_cast<int>(std::nearbyint(ms));   // Python round(): half to even
    send("set_fade", {{"ms", std::max(0, std::min(kMaxFadeMs, v))}});
}

void UiBridge::setReverb(bool enabled, double room, double damping, double wet) {
    QJsonObject reverb = QJsonObject::fromVariantMap(m_player.value("reverb").toMap());
    if (reverb.isEmpty()) reverb = protocol::initialSettings().value("reverb").toObject();
    reverb["enabled"] = enabled;
    reverb["room_size"] = clampd(room, 0.0, 1.0);
    reverb["damping"] = clampd(damping, 0.0, 1.0);
    reverb["wet_level"] = clampd(wet, 0.0, 1.0);
    reverb["dry_level"] = clampd(0.9 - wet * 0.4, 0.0, 1.0);
    reverb["width"] = num(reverb.value("width"), 1.0);
    send("set_reverb", reverb);
}

void UiBridge::setEcho(bool enabled, double delay, double feedback, double mix) {
    QJsonObject echo = QJsonObject::fromVariantMap(m_player.value("echo").toMap());
    if (echo.isEmpty()) echo = protocol::initialSettings().value("echo").toObject();
    echo["enabled"] = enabled;
    echo["delay_seconds"] = clampd(delay, 0.01, 2.0);
    echo["feedback"] = clampd(feedback, 0.0, 0.95);
    echo["mix"] = clampd(mix, 0.0, 1.0);
    send("set_echo", echo);
}

void UiBridge::stopPlayback() { send("stop"); }
void UiBridge::nextTrack() { send("next"); }
void UiBridge::previousTrack() { send("previous"); }

void UiBridge::cycleRepeat() {
    const QString current = m_player.value("repeat").toString();
    QString next = "off";
    if (current == "off") next = "all";
    else if (current == "all") next = "one";
    send("set_repeat", {{"mode", next}});
}

void UiBridge::toggleShuffle() { send("set_shuffle", {{"enabled", !m_player.value("shuffle").toBool()}}); }

void UiBridge::playQueueIndex(int index) {
    if (index >= 0 && index < m_queue.rowCount()) send("play_index", {{"index", index}});
}

void UiBridge::clearQueue() { send("clear_queue"); }

namespace {
// A dropped item may arrive as QUrl, QString, QJSValue or a one-element map depending on the Qt build/platform.
QString dropItemToPath(const QVariant& raw) {
    QVariant v = raw;
    if (v.metaType().id() == qMetaTypeId<QJSValue>()) v = v.value<QJSValue>().toVariant();
    QString text;
    if (v.metaType().id() == QMetaType::QUrl) {
        const QUrl u = v.toUrl();
        return u.isLocalFile() ? u.toLocalFile() : u.toString();
    }
    if (v.metaType().id() == QMetaType::QVariantMap) {
        const QVariantMap m = v.toMap();
        for (const char* key : {"url", "path", "file"})
            if (m.contains(QLatin1String(key))) return dropItemToPath(m.value(QLatin1String(key)));
        return {};
    }
    text = v.toString();
    if (text.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
        const QUrl u(text);
        if (u.isLocalFile()) return u.toLocalFile();
    }
    return text;
}
}  // namespace

void UiBridge::openPaths(const QVariantList& urls) {
    if (!m_connected) {
        setError(tr("Backend недоступен. Запустите backend и повторите."));
        return;
    }
    QStringList paths;
    for (const QVariant& raw : urls) {
        const QString p = dropItemToPath(raw);
        qInfo().noquote() << QStringLiteral("openPaths item type=%1 -> '%2'").arg(QString::fromLatin1(raw.typeName()), p);
        if (!p.isEmpty()) paths << p;
    }
    if (!paths.isEmpty()) {
        const QString first = paths.first();
        rememberDir("queue", QFileInfo(first).isDir() ? first : fsutil::pyDirname(first));
        send("open_paths", {{"paths", QJsonArray::fromStringList(paths)}});
    }
}

QString UiBridge::urlToPath(const QVariant& value) {
    if (value.metaType().id() == QMetaType::QUrl) {
        const QUrl u = value.toUrl();
        return u.isLocalFile() ? u.toLocalFile() : u.toString();
    }
    const QString text = value.toString();
    if (text.startsWith(QLatin1String("file:"))) return QUrl(text).toLocalFile();
    return text;
}

QString UiBridge::exportSuggestion() {
    const QVariantMap track = m_player.value("track").toMap();
    const QString source = track.value("path").toString();
    QString title = track.value("title").toString();
    if (title.isEmpty()) title = "track";
    QStringList parts;
    double speed = m_player.value("speed", 1.0).toDouble();
    if (speed == 0.0) speed = 1.0;
    if (speed < 0.995) parts << "slowed";
    else if (speed > 1.005) parts << "sped up";
    if (m_player.value("reverb").toMap().value("enabled").toBool()) parts << "reverb";
    if (m_player.value("echo").toMap().value("enabled").toBool()) parts << "echo";
    QString name = title + (parts.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(parts.join(" + ")));
    name = sanitizeName(name);
    if (name.isEmpty()) name = "track";
    // Last used export folder, else the user's Music folder, else the source folder / home.
    QString folder = m_exportDir;
    if (folder.isEmpty() || !QFileInfo(folder).isDir())
        folder = QStandardPaths::writableLocation(QStandardPaths::MusicLocation);
    if (folder.isEmpty() || !QFileInfo(folder).isDir())
        folder = source.isEmpty() ? QDir::homePath() : fsutil::pyDirname(source);
    return QUrl::fromLocalFile(QDir(folder).filePath(name + ".mp3")).toString();
}

void UiBridge::exportAudio(const QVariant& url, const QString& extension) {
    QString path = urlToPath(url);
    QString ext = extension.isEmpty() ? QStringLiteral("mp3") : extension;
    while (ext.startsWith('.')) ext.remove(0, 1);
    ext = "." + ext.toLower();
    static const QStringList ok{".mp3", ".flac", ".wav"};
    if (!ok.contains(ext)) ext = ".mp3";
    QString stem, cur;
    splitStem(path, stem, cur);
    if (!ok.contains(cur.toLower())) path += ext;
    if (!path.isEmpty()) {
        m_exportDir = fsutil::pyDirname(path);
        rememberDir("export", m_exportDir);
        send("export_audio", {{"path", path}});
    }
}

void UiBridge::cancelExport() { send("cancel_export"); }

QString UiBridge::coverSuggestion() {
    const QVariantMap track = m_player.value("track").toMap();
    const QString source = track.value("path").toString();
    QString title = track.value("title").toString();
    if (title.isEmpty()) title = "cover";
    QString name = sanitizeName(title);
    if (name.isEmpty()) name = "cover";
    QString folder = lastDir("cover");
    if (folder.isEmpty()) folder = source.isEmpty() ? QDir::homePath() : fsutil::pyDirname(source);
    return QUrl::fromLocalFile(QDir(folder).filePath(name)).toString();
}

void UiBridge::exportCover(const QVariant& url) {
    const QString path = urlToPath(url);
    if (!path.isEmpty()) {
        rememberDir("cover", fsutil::pyDirname(path));
        send("export_cover", {{"path", path}});
    }
}

void UiBridge::setCover(const QVariant& url) { setCoverCropped(url, QVariantList{}); }

void UiBridge::setCoverCropped(const QVariant& url, const QVariant& crop) {
    const QString path = urlToPath(url);
    if (path.isEmpty()) return;
    rememberDir("cover", fsutil::pyDirname(path));
    QJsonObject payload{{"path", path}};
    QVariantList list = crop.toList();
    if (list.isEmpty() && crop.metaType().id() == QMetaType::QStringList) {
        for (const QString& s : crop.toStringList()) list << s;
    }
    QJsonArray values;
    bool ok = true;
    for (const QVariant& v : list) {
        bool good = false;
        const double d = v.toDouble(&good);
        if (!good) { ok = false; break; }
        values.append(d);
    }
    if (ok && values.size() == 4) payload["crop"] = values;
    send("set_cover", payload);
}

QVariant UiBridge::trackProps() {
    // Fields shown in the track properties dialog (read straight from the file).
    const QVariantMap track = m_player.value("track").toMap();
    const QString path = track.value("path").toString();
    if (path.isEmpty()) return QVariantMap{};
    QVariantMap values = tags::readEditable(path).toVariantMap();
    QString stem, ext;
    splitStem(path, stem, ext);
    values["filename"] = stem;
    values["ext"] = ext;
    return values;
}

void UiBridge::editTrack(const QString& filename, const QString& title, const QString& artist, const QString& album) {
    send("edit_track", {{"filename", filename}, {"title", title}, {"artist", artist}, {"album", album}});
}

void UiBridge::removeCover() { send("remove_cover"); }
void UiBridge::resetCover() { send("reset_cover"); }

void UiBridge::clearNotice() {
    if (!m_notice.isEmpty()) {
        m_notice.clear();
        emit noticeChanged();
    }
}

void UiBridge::queueOpenPaths(const QStringList& paths) {
    bool any = false;
    for (const QString& p : paths) {
        if (p.trimmed().isEmpty()) continue;
        any = true;
        if (!m_pendingOpen.contains(p)) m_pendingOpen << p;
    }
    // Explorer starts one process per selected file: requests within a short window are merged.
    if (any) m_openTimer.start();
}

void UiBridge::flushPendingOpen() {
    if (!m_pendingOpen.isEmpty() && m_connected) {
        const QStringList paths = m_pendingOpen;
        m_pendingOpen.clear();
        send("open_paths", {{"paths", QJsonArray::fromStringList(paths)}});
    }
}

void UiBridge::requestState() { send("request_state"); }

void UiBridge::clearError() {
    if (!m_error.isEmpty()) {
        m_error.clear();
        emit errorChanged();
    }
}

void UiBridge::launchBackend() {
    if (backendctl::backendRunning()) {
        setBackendStarting(true);
        requestState();
        return;
    }
    const auto [started, error] = backendctl::launchBackend();
    if (started) {
        m_lastBackendLaunch = monotonicSeconds();
        m_backendLaunchCount = std::max(m_backendLaunchCount, 1);
        setBackendStarting(true);
    } else {
        setError(error.isEmpty() ? tr("Не удалось запустить backend") : error);
    }
}

void UiBridge::shutdownBackend() { send("shutdown"); }

void UiBridge::closeWindow() {
    if (m_window) m_window->close();
}

void UiBridge::minimizeWindow() {
    if (m_window) m_window->showMinimized();
}

void UiBridge::startWindowMove() {
    if (m_window) m_window->startSystemMove();
}

void UiBridge::startWindowResize(const QString& edges) {
    if (!m_window) return;
    Qt::Edges edge;
    if (edges == "left") edge = Qt::LeftEdge;
    else if (edges == "right") edge = Qt::RightEdge;
    else if (edges == "top") edge = Qt::TopEdge;
    else if (edges == "bottom") edge = Qt::BottomEdge;
    else if (edges == "topLeft") edge = Qt::TopEdge | Qt::LeftEdge;
    else if (edges == "topRight") edge = Qt::TopEdge | Qt::RightEdge;
    else if (edges == "bottomLeft") edge = Qt::BottomEdge | Qt::LeftEdge;
    else if (edges == "bottomRight") edge = Qt::BottomEdge | Qt::RightEdge;
    else return;
    m_window->startSystemResize(edge);
}

void UiBridge::shutdown() {
    m_timer.stop();
    m_autostartTimer.stop();
    m_ipc->stop();
}

}  // namespace uni
