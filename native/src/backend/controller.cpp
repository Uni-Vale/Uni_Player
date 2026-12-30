#include "controller.h"

#include <QDir>
#include <QUrl>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QVariantMap>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>

#include "common/constants.h"
#include "common/i18n.h"
#include "common/json_util.h"
#include "common/protocol.h"
#include "common/styles.h"
#include "media/covers.h"
#include "media/exporter.h"
#include "media/tags.h"

namespace uni {

using i18n::tr;

namespace {

double monotonicSeconds() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}

bool fileExists(const QString& path) {
    return QFileInfo(path).isFile();
}

QString expandUser(const QString& p0) {
    // Defensive: a client may hand over a file:// URL (drag & drop) instead of a local path.
    QString p = p0;
    if (p.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
        const QUrl u(p);
        if (u.isLocalFile()) p = u.toLocalFile();
    }
    if (p == QLatin1String("~")) return QDir::homePath();
    if (p.startsWith(QLatin1String("~/")) || p.startsWith(QLatin1String("~\\"))) return QDir::homePath() + p.mid(1);
    return p;
}

QString folderName(const QString& path) {
    QFileInfo fi(path);
    const QString dir = fi.absolutePath();
    QFileInfo parent(dir);
    const QString name = parent.fileName();
    return name.isEmpty() ? dir : name;
}

QString stem(const QString& path) { return QFileInfo(path).completeBaseName(); }

QJsonObject idleExport() { return {{"state", "idle"}, {"progress", 0.0}, {"path", ""}}; }

QString coverMessage(const QString& kind, const covers::CoverResult& r) {
    if (r.mode == QLatin1String("file")) {
        if (kind == QLatin1String("set")) return tr("Обложка записана в аудиофайл");
        if (kind == QLatin1String("remove")) return tr("Обложка удалена из аудиофайла");
        return tr("Исходная обложка восстановлена в файле");
    }
    if (kind == QLatin1String("reset"))
        return tr("Исходная обложка возвращена") +
               (r.reason.isEmpty() ? QString() : tr(" (в файле не изменена: {reason})", {{"reason", r.reason}}));
    const QString action = kind == QLatin1String("set") ? tr("применена") : tr("скрыта");
    return tr("Файл не изменён ({reason}); обложка {action} только в плеере", {{"reason", r.reason}, {"action", action}});
}

std::vector<double> cropVector(const QJsonValue& v) {
    std::vector<double> out;
    if (v.isArray()) for (const auto& x : v.toArray()) out.push_back(x.toDouble());
    return out;
}

QVector<ScannedTrack> scanPaths(const QStringList& raw) {
    QVector<ScannedTrack> found;
    QSet<QString> seen;
    auto add = [&](const ScannedTrack& t) {
        if (found.size() >= kMaxQueueItems) return;
        const QString key = pathKey(t.path);
        if (seen.contains(key)) return;
        seen.insert(key);
        found.push_back(t);
    };
    for (const QString& r : raw) {
        if (r.isEmpty()) continue;
        const QString p = expandUser(r);
        QFileInfo fi(p);
        if (fi.isDir()) {
            for (const auto& t : walkFolder(p, kMaxQueueItems - static_cast<int>(found.size()))) add(t);
        } else if (fi.isFile()) {
            ScannedTrack t;
            const QString canon = fi.canonicalFilePath();
            t.path = canon.isEmpty() ? fi.absoluteFilePath() : canon;
            add(t);
        }
        if (found.size() >= kMaxQueueItems) break;
    }
    return found;
}

QVector<QueueItem> sortedByRoot(const QVector<QueueItem>& items) {
    QVector<QueueItem> out;
    int i = 0;
    while (i < items.size()) {
        const QString root = items[i].root;
        int j = i;
        while (j < items.size() && items[j].root == root) ++j;
        QVector<QueueItem> block(items.begin() + i, items.begin() + j);
        if (!root.isEmpty())
            std::stable_sort(block.begin(), block.end(), [](const QueueItem& a, const QueueItem& b) {
                return sortLess(a.relDir, QFileInfo(a.path).fileName(), b.relDir, QFileInfo(b.path).fileName());
            });
        out += block;
        i = j;
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
QString QueueItem::group() const { return groupLabel(relDir); }

QJsonObject QueueItem::toJson(int index, int active) const {
    const QString t = json::truncateCodePoints(title.isEmpty() ? stem(path) : title, 120);
    return {{"index", index},
            {"title", t},
            {"artist", json::truncateCodePoints(artist, 80)},
            {"duration", std::round(duration * 100.0) / 100.0},
            {"active", index == active},
            {"group", json::truncateCodePoints(group(), 80)},
            {"missing", missing}};
}

int nextTarget(int count, int index, bool autoAdvance, const QString& repeat, bool shuffle,
               const std::function<int(int)>& pick) {
    if (count <= 0) return -1;
    int target;
    if (autoAdvance && repeat == QLatin1String("one")) {
        target = index;
    } else if (shuffle && count > 1) {
        const bool inRange = index >= 0 && index < count;
        const int n = inRange ? count - 1 : count;
        int k = pick ? pick(n) : static_cast<int>(QRandomGenerator::global()->bounded(n));
        k = std::clamp(k, 0, n - 1);
        target = (inRange && k >= index) ? k + 1 : k;
    } else {
        target = index + 1;
        if (target >= count) {
            if (autoAdvance && repeat != QLatin1String("all")) return -1;
            target = 0;
        }
    }
    if (target < 0) target = 0;
    return target;
}

int previousTarget(int count, int index) {
    if (count <= 0) return -1;
    int target = index - 1;
    if (target < 0) target = count - 1;
    return target;
}

struct BackendController::ScanJob {
    std::thread th;
    std::atomic<bool> done{false};
    QVector<ScannedTrack> tracks;
};
struct BackendController::CoverJob {
    std::thread th;
    std::atomic<bool> done{false};
    std::optional<TrackInfo> info;
};

// ---------------------------------------------------------------------------------------------------------------------
BackendController::BackendController(const QString& settingsPath) : m_settings(settingsPath) {
    const QJsonObject saved = m_settings.load();
    m_language = i18n::setLanguage(i18n::normalize(saved.value("language").toString()));
    m_speed = json::getDouble(saved, "speed", 1.0);
    m_volume = json::getDouble(saved, "volume", 0.8);
    m_fadeMs = json::getInt(saved, "fade_ms", kDefaultFadeMs);
    m_reverb = saved.value("reverb").toObject();
    m_echo = saved.value("echo").toObject();
    m_repeat = json::getString(saved, "repeat", "off");
    m_shuffle = json::getBool(saved, "shuffle", false);
    m_lastDirs = saved.value("last_dirs").toObject();
    for (const auto& v : saved.value("queue_sources").toArray()) m_sources << v.toString();
    m_lastTrack = json::getString(saved, "last_track");
    m_lastPosition = json::getDouble(saved, "last_position", 0.0);
    m_app = saved.value("app").toObject();
    const QJsonObject stream = saved.value("stream").toObject();
    m_streamEnabled = json::getBool(stream, "enabled", false);

    m_stream = std::make_unique<StreamHub>(json::getInt(stream, "port", 8765), json::getDouble(stream, "volume", 0.8),
                                           json::getBool(stream, "lan", false), json::getInt(stream, "bitrate", 192),
                                           [this] { if (!m_closed) touch(); });
    m_engine = std::make_unique<AudioEngine>(m_speed, m_volume, m_reverb, m_echo, m_fadeMs);
    m_export = idleExport();
    applyEngineApp();
    m_engine->setSpeed(m_speed);
    m_engine->setVolume(m_volume);
    StreamHub* hub = m_stream.get();
    m_engine->setTap([hub](const float* d, int frames, int rate) { hub->push(d, frames, rate); });
}

BackendController::~BackendController() { close(); }

void BackendController::start(bool autoplay) {
    m_engine->start();
    if (m_streamEnabled && !m_stream->start()) m_streamEnabled = false;
    restoreSession(autoplay);
}

void BackendController::restoreSession(bool autoplay) {
    QStringList sources;
    for (const QString& p : m_sources) if (QFileInfo::exists(p)) sources << p;
    if (sources.isEmpty()) return;
    m_restore = QJsonObject{{"track", m_lastTrack}, {"position", m_lastPosition}, {"autoplay", autoplay}};
    beginOpenPaths(sources, false);
}

void BackendController::close() {
    if (m_closed.exchange(true)) return;
    m_exportCancel = true;
    stopWatcher();
    // bounded joins of background jobs
    if (m_pendingScan && m_pendingScan->th.joinable()) m_pendingScan->th.join();
    for (auto& j : m_retiredScans) if (j->th.joinable()) j->th.join();
    m_retiredScans.clear();
    m_pendingScan.reset();
    if (m_pendingCover && m_pendingCover->th.joinable()) m_pendingCover->th.join();
    m_pendingCover.reset();
    reapWorkers(true);
    rememberPosition();
    m_stream->stop();
    m_engine->close();
    save();
}

std::pair<int, QJsonObject> BackendController::appSettings() const {
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    return {m_appVersion.load(), m_app};
}

int BackendController::version() const {
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    return m_version;
}

// ---------------------------------------------------------------------------------------------------------------------
void BackendController::enqueueCommand(const QString& cmd, const QJsonObject& data, const QString& requestId) {
    std::lock_guard<std::mutex> l(m_cmdMutex);
    m_commands.push_back({cmd, data, requestId});
}

std::vector<CommandResult> BackendController::processCommands() {
    std::vector<CommandResult> results;
    for (;;) {
        Cmd c;
        {
            std::lock_guard<std::mutex> l(m_cmdMutex);
            if (m_commands.empty()) break;
            c = std::move(m_commands.front());
            m_commands.pop_front();
        }
        try {
            execute(c.cmd, c.data);
            results.push_back({c.cmd, true, c.id, {}});
        } catch (const std::exception& e) {
            qWarning().noquote() << "Command" << c.cmd << "failed:" << e.what();
            QString message = QString::fromUtf8(e.what());
            if (message.isEmpty()) message = QStringLiteral("error");
            {
                std::lock_guard<std::recursive_mutex> l(m_mutex);
                m_error = message;
                touchLocked();
            }
            results.push_back({c.cmd, false, c.id, message});
        }
    }
    return results;
}

void BackendController::execute(const QString& cmd, const QJsonObject& data) {
    auto dbl = [&](const char* k) { return data.value(QLatin1String(k)).toDouble(); };
    if (cmd == "play") { m_engine->play(); touch(); }
    else if (cmd == "pause") { m_engine->pause(); touch(); }
    else if (cmd == "toggle") toggle();
    else if (cmd == "stop") stop();
    else if (cmd == "seek") { m_engine->seek(dbl("position")); touch(); }
    else if (cmd == "set_speed") { m_speed = dbl("value"); m_engine->setSpeed(m_speed); save(); touch(); }
    else if (cmd == "set_volume") { m_volume = dbl("value"); m_engine->setVolume(m_volume); save(); touch(); }
    else if (cmd == "set_reverb") { m_reverb = data; m_engine->setEffects(m_reverb, m_echo); save(); touch(); }
    else if (cmd == "set_echo") { m_echo = data; m_engine->setEffects(m_reverb, m_echo); save(); touch(); }
    else if (cmd == "set_fade") { m_fadeMs = static_cast<int>(dbl("ms")); m_engine->setFadeMs(m_fadeMs); save(); touch(); }
    else if (cmd == "set_stream") setStream(data);
    else if (cmd == "set_app") {
        {
            std::lock_guard<std::recursive_mutex> l(m_mutex);
            for (auto it = data.begin(); it != data.end(); ++it) m_app[it.key()] = it.value();
            ++m_appVersion;
        }
        applyEngineApp();
        save();
        touch();
    }
    else if (cmd == "refresh_outputs") { m_engine->invalidateOutputChoices(); touch(); }
    else if (cmd == "set_language") {
        m_language = i18n::setLanguage(data.value("lang").toString());
        save();
        touch();
    }
    else if (cmd == "set_last_dir") {
        const QString path = data.value("path").toString();
        if (!path.isEmpty()) {
            {
                std::lock_guard<std::recursive_mutex> l(m_mutex);
                m_lastDirs[data.value("kind").toString()] = path;
            }
            save();
            touch();
        }
    }
    else if (cmd == "open_paths") {
        QStringList paths;
        for (const auto& v : data.value("paths").toArray()) paths << v.toString();
        beginOpenPaths(paths);
    }
    else if (cmd == "play_index") playIndex(static_cast<int>(dbl("index")));
    else if (cmd == "remove_index") removeIndex(static_cast<int>(dbl("index")));
    else if (cmd == "clear_queue") clearQueue();
    else if (cmd == "next") next(false);
    else if (cmd == "previous") previous();
    else if (cmd == "set_repeat") { { std::lock_guard<std::recursive_mutex> l(m_mutex); m_repeat = data.value("mode").toString(); } save(); touch(); }
    else if (cmd == "set_shuffle") { { std::lock_guard<std::recursive_mutex> l(m_mutex); m_shuffle = data.value("enabled").toBool(); } save(); touch(); }
    else if (cmd == "export_audio") startExport(data.value("path").toString());
    else if (cmd == "cancel_export") m_exportCancel = true;
    else if (cmd == "export_cover") {
        const QString dest = data.value("path").toString();
        coverAction([dest](const QString& p) { return covers::exportCover(p, dest); }, tr("Обложка сохранена"));
    }
    else if (cmd == "set_cover") coverEdit("set", data.value("path").toString(), cropVector(data.value("crop")));
    else if (cmd == "edit_track") editTrack(data);
    else if (cmd == "remove_cover") coverEdit("remove");
    else if (cmd == "reset_cover") coverEdit("reset");
    else if (cmd == "request_state") touch();
    else if (cmd == "shutdown") m_shutdownRequested = true;
    else throw std::runtime_error(("unknown command: " + cmd).toStdString());
}

// ---------------------------------------------------------------------------------------------------------------------
void BackendController::toggle() { m_engine->toggle(); touch(); }
void BackendController::play() { m_engine->play(); touch(); }
void BackendController::pause() { m_engine->pause(); touch(); }
void BackendController::stop() { m_engine->stop(); touch(); }
void BackendController::seek(double position) { m_engine->seek(position); touch(); }

void BackendController::next(bool autoAdvance) {
    int target;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_queue.isEmpty()) return;
        target = nextTarget(static_cast<int>(m_queue.size()), m_index, autoAdvance, m_repeat, m_shuffle, m_pick);
        if (target < 0) {
            touchLocked();   // let the engine remain in the "ended" state
            return;
        }
    }
    playIndex(target, 1, autoAdvance);
}

void BackendController::previous() {
    int target;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_queue.isEmpty()) return;
        target = previousTarget(static_cast<int>(m_queue.size()), m_index);
    }
    playIndex(target, -1);
}

void BackendController::playIndex(int index, int direction, bool autoAdvance, bool autoplay, double start) {
    QStringList skipped;
    QString problem;
    std::optional<QueueItem> item;
    int count = 0;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (index < 0 || index >= m_queue.size()) throw std::runtime_error(tr("Нет трека с таким индексом").toStdString());
        count = static_cast<int>(m_queue.size());
        bool broke = false;
        for (int n = 0; n < count; ++n) {
            QueueItem& candidate = m_queue[index];
            if (fileExists(candidate.path)) {
                candidate.missing = false;
                item = candidate;
                broke = true;
                break;
            }
            candidate.missing = true;
            const QString name = QFileInfo(candidate.path).fileName();
            if (direction == 0) {
                problem = tr("Файл не найден: {name}", {{"name", name}});
                broke = true;
                break;
            }
            skipped << name;
            int nxt = index + direction;
            if (nxt < 0 || nxt >= count) {
                if (autoAdvance && m_repeat != QLatin1String("all")) {
                    problem = tr("Файл не найден: {name}", {{"name", name}});
                    broke = true;
                    break;
                }
                nxt = ((nxt % count) + count) % count;
            }
            index = nxt;
        }
        if (!broke) problem = tr("Файлы очереди не найдены на диске");
        if (!item) {
            touchLocked();
        } else {
            m_index = index;
            m_info.reset();
            m_cover.clear();
            m_error.clear();
            touchLocked();
        }
    }
    if (!item) {
        if (!problem.isEmpty()) notify(problem, true);
        return;
    }
    if (!skipped.isEmpty()) {
        const QString shown = skipped.size() == 1
                                  ? skipped[0]
                                  : tr("{first} и ещё {count}", {{"first", skipped[0]}, {"count", static_cast<int>(skipped.size()) - 1}});
        notify(tr("Пропущен отсутствующий файл: {name}", {{"name", shown}}));
    }
    m_engine->load(item->path, autoplay, start);
    m_lastTrack = item->path;
    m_lastPosition = start;
    if (autoplay || start == 0.0) save();
    qInfo().noquote() << QStringLiteral("Playing queue item %1/%2: %3").arg(index + 1).arg(count).arg(item->path);
}

void BackendController::clearQueue() {
    stopWatcher();
    m_restore.reset();
    m_sources.clear();
    m_lastTrack.clear();
    m_lastPosition = 0.0;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        m_queue.clear();
        m_index = -1;
        m_info.reset();
        m_cover.clear();
        m_error.clear();
        touchLocked();
    }
    m_engine->unload();
    save();
}

void BackendController::removeIndex(int index) {
    bool removedCurrent = false, empty = false;
    int newIndex = -1;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (index < 0 || index >= m_queue.size()) return;
        removedCurrent = index == m_index;
        m_queue.removeAt(index);
        if (m_queue.isEmpty()) {
            m_index = -1;
            m_info.reset();
            m_cover.clear();
            empty = true;
        } else if (index < m_index) {
            --m_index;
        } else if (index == m_index) {
            m_index = std::min(index, static_cast<int>(m_queue.size()) - 1);
        }
        newIndex = m_index;
        touchLocked();
    }
    if (empty) m_engine->unload();
    else if (removedCurrent) playIndex(newIndex);
}

// ---------------------------------------------------------------------------------------------------------------------
void BackendController::setStream(const QJsonObject& data) {
    StreamHub& hub = *m_stream;
    hub.configure(data.contains("port") ? data.value("port").toInt() : -1,
                  data.contains("lan") ? (data.value("lan").toBool() ? 1 : 0) : -1,
                  data.contains("volume") ? data.value("volume").toDouble() : -1.0,
                  data.contains("bitrate") ? data.value("bitrate").toInt() : -1);
    if (data.contains("enabled")) {
        m_streamEnabled = data.value("enabled").toBool();
        if (m_streamEnabled) {
            if (!hub.start()) m_streamEnabled = false;
        } else {
            hub.stop();
        }
    } else if (m_streamEnabled && !hub.running()) {
        if (!hub.start()) m_streamEnabled = false;
    }
    save();
    touch();
}

void BackendController::beginOpenPaths(const QStringList& raw, bool remember) {
    if (remember) {
        m_restore.reset();
        m_sources = raw.mid(0, 500);
        m_lastTrack.clear();
        m_lastPosition = 0.0;
    }
    int token;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        token = ++m_scanToken;
        m_scanning = true;
        m_error.clear();
        touchLocked();
    }
    auto job = std::make_shared<ScanJob>();
    ScanJob* raw_job = job.get();
    job->th = std::thread([raw_job, raw] {
        try { raw_job->tracks = scanPaths(raw); } catch (...) {}
        raw_job->done = true;
    });
    if (m_pendingScan) m_retiredScans.push_back(m_pendingScan);   // superseded: result ignored, joined later
    m_pendingScan = job;
    m_pendingToken = token;
    m_pendingRoots.clear();
    for (const QString& p : raw) if (!p.isEmpty() && QFileInfo(expandUser(p)).isDir()) m_pendingRoots << p;
    qInfo().noquote() << QStringLiteral("Scanning %1 dropped path(s) in background").arg(raw.size());
}

void BackendController::finishPendingScan() {
    for (auto it = m_retiredScans.begin(); it != m_retiredScans.end();) {
        if ((*it)->done) { if ((*it)->th.joinable()) (*it)->th.join(); it = m_retiredScans.erase(it); }
        else ++it;
    }
    auto pending = m_pendingScan;
    if (!pending || !pending->done) return;
    if (pending->th.joinable()) pending->th.join();
    m_pendingScan.reset();
    const QVector<ScannedTrack> tracks = pending->tracks;
    const QStringList roots = m_pendingRoots;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_pendingToken != m_scanToken) return;
        m_scanning = false;
        if (tracks.isEmpty()) {
            if (!m_restore) m_error = tr("Не найдено поддерживаемых аудиофайлов");
            m_restore.reset();
            touchLocked();
            return;
        }
        m_queue.clear();
        for (int i = 0; i < tracks.size() && i < kMaxQueueItems; ++i) {
            QueueItem it;
            it.path = tracks[i].path;
            it.title = stem(tracks[i].path);
            it.root = tracks[i].root;
            it.relDir = tracks[i].relDir;
            m_queue.push_back(it);
        }
        m_index = 0;
        m_info.reset();
        m_cover.clear();
        m_error.clear();
        touchLocked();
    }
    startWatcher(roots, tracks);
    auto restore = m_restore;
    m_restore.reset();
    if (restore) {
        const QString track = restore->value("track").toString();
        const QString wanted = track.isEmpty() ? QString() : pathKey(track);
        int found = -1;
        for (int i = 0; i < m_queue.size() && !wanted.isEmpty(); ++i)
            if (pathKey(m_queue[i].path) == wanted) { found = i; break; }
        const int target = found >= 0 ? found : 0;
        const double position = found >= 0 ? restore->value("position").toDouble() : 0.0;
        try { playIndex(target, 1, false, restore->value("autoplay").toBool(), position); }
        catch (const std::exception& e) { qWarning() << "Restore failed:" << e.what(); }
    } else {
        try { playIndex(0, 1); }
        catch (const std::exception& e) { qWarning() << "Autoplay failed:" << e.what(); }
    }
    qInfo().noquote() << QStringLiteral("Queue populated with %1 track(s)").arg(m_queue.size());
}

// ---------------------------------------------------------------------------------------------------------------------
void BackendController::startWatcher(const QStringList& roots, const QVector<ScannedTrack>& tracks) {
    stopWatcher();
    if (roots.isEmpty()) return;
    QVector<ScannedTrack> known;
    for (const auto& t : tracks) if (!t.root.isEmpty()) known.push_back(t);
    m_watcher = std::make_unique<FolderWatcher>(
        roots, known,
        [this](const FolderChange& c) { std::lock_guard<std::mutex> l(m_watchMutex); m_watchChanges.push_back(c); },
        [this](const QString& key) { std::lock_guard<std::mutex> l(m_ownMutex); return m_ownPaths.contains(key); });
    m_watcher->start();
    qInfo().noquote() << QStringLiteral("Watching %1 folder(s) for new/removed files").arg(roots.size());
}

void BackendController::stopWatcher() {
    auto w = std::move(m_watcher);
    if (w) w->stop();
    w.reset();
    std::lock_guard<std::mutex> l(m_watchMutex);
    m_watchChanges.clear();
}

void BackendController::applyFolderChanges() {
    for (;;) {
        FolderChange change;
        {
            std::lock_guard<std::mutex> l(m_watchMutex);
            if (m_watchChanges.empty()) return;
            change = std::move(m_watchChanges.front());
            m_watchChanges.pop_front();
        }
        if (!m_watcher) return;
        if (m_watcher->roots().contains(change.root)) applyFolderChange(change);
    }
}

void BackendController::applyFolderChange(const FolderChange& change) {
    int added = 0, removed = 0, restored = 0;
    bool unload = false;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        // identify the current item by path key (stable across re-sorting)
        QString currentKey;
        if (m_index >= 0 && m_index < m_queue.size()) currentKey = pathKey(m_queue[m_index].path);
        QHash<QString, int> byKey;
        for (int i = 0; i < m_queue.size(); ++i) byKey.insert(pathKey(m_queue[i].path), i);

        const QSet<QString> gone(change.removed.begin(), change.removed.end());
        if (!gone.isEmpty()) {
            QVector<QueueItem> kept;
            for (const QueueItem& item : std::as_const(m_queue)) {
                const QString key = pathKey(item.path);
                if (gone.contains(key) && item.root == change.root) {
                    ++removed;
                    if (!currentKey.isEmpty() && key == currentKey) {
                        QueueItem copy = item;
                        copy.missing = true;   // still playing from an open handle
                        kept.push_back(copy);
                    }
                    continue;
                }
                kept.push_back(item);
            }
            m_queue = kept;
            byKey.clear();
            for (int i = 0; i < m_queue.size(); ++i) byKey.insert(pathKey(m_queue[i].path), i);
        }
        for (const ScannedTrack& track : change.added) {
            const QString key = pathKey(track.path);
            auto it = byKey.find(key);
            if (it != byKey.end()) {
                QueueItem& existing = m_queue[it.value()];
                if (existing.missing) { existing.missing = false; ++restored; }
                continue;
            }
            if (m_queue.size() >= kMaxQueueItems) break;
            QueueItem q;
            q.path = track.path;
            q.title = stem(track.path);
            q.root = track.root;
            q.relDir = track.relDir;
            m_queue.push_back(q);
            byKey.insert(key, static_cast<int>(m_queue.size()) - 1);
            ++added;
        }
        if (added || removed) {
            m_queue = sortedByRoot(m_queue);
            if (m_queue.isEmpty()) {
                m_index = -1;
                m_info.reset();
                m_cover.clear();
                unload = true;
            } else if (!currentKey.isEmpty()) {
                int idx = -1;
                for (int i = 0; i < m_queue.size(); ++i) if (pathKey(m_queue[i].path) == currentKey) { idx = i; break; }
                m_index = idx < 0 ? 0 : idx;
            }
        }
        if (added || removed || restored) touchLocked();
    }
    if (unload) m_engine->unload();
    QStringList parts;
    if (added) parts << tr("добавлено файлов: {n}", {{"n", added}});
    if (removed) parts << tr("убрано отсутствующих: {n}", {{"n", removed}});
    if (!parts.isEmpty()) notify(tr("Папка изменилась — ") + parts.join(", "));
}

// ---------------------------------------------------------------------------------------------------------------------
bool BackendController::skipMissingCurrent() {
    QString path;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_index < 0 || m_index >= m_queue.size()) return false;
        QueueItem& item = m_queue[m_index];
        if (fileExists(item.path)) return false;
        item.missing = true;
        path = item.path;
        touchLocked();
    }
    notify(tr("Файл не найден: {name}", {{"name", QFileInfo(path).fileName()}}), true);
    next();
    return true;
}

QString BackendController::currentPathLocked() const {
    if (m_info) return m_info->path;
    if (m_index >= 0 && m_index < m_queue.size()) return m_queue[m_index].path;
    return {};
}

QString BackendController::currentPath() const {
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    return currentPathLocked();
}

void BackendController::notify(const QString& text, bool error) {
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    if (error) {
        m_error = text;
    } else {
        ++m_noticeId;
        m_notice = text;
    }
    touchLocked();
}

void BackendController::coverAction(const std::function<QString(const QString&)>& action, const QString& success) {
    const QString path = currentPath();
    if (path.isEmpty()) { notify(tr("Сначала выберите трек"), true); return; }
    QString result;
    try {
        result = action(path);
    } catch (const std::exception& e) {
        qWarning().noquote() << "Cover action failed:" << e.what();
        const QString m = QString::fromUtf8(e.what());
        notify(m.isEmpty() ? tr("Не удалось выполнить действие с обложкой") : m, true);
        return;
    }
    QString text = success;
    if (!result.isEmpty()) text = success + QStringLiteral(": ") + QFileInfo(result).fileName();
    notify(text);
}

void BackendController::spawn(std::function<void()> fn) {
    reapWorkers(false);
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread th([fn = std::move(fn), done] {
        try { fn(); } catch (...) {}
        *done = true;
    });
    std::lock_guard<std::mutex> l(m_workerMutex);
    m_workers.push_back({std::move(th), done});
}

void BackendController::reapWorkers(bool join) {
    std::vector<Worker> take;
    {
        std::lock_guard<std::mutex> l(m_workerMutex);
        for (auto it = m_workers.begin(); it != m_workers.end();) {
            if (join || *it->done) { take.push_back(std::move(*it)); it = m_workers.erase(it); }
            else ++it;
        }
    }
    for (auto& w : take) if (w.th.joinable()) w.th.join();
}

void BackendController::coverEdit(const QString& kind, const QString& image, const std::vector<double>& crop) {
    const QString path = currentPath();
    if (path.isEmpty()) { notify(tr("Сначала выберите трек"), true); return; }
    if (m_coverBusy) { notify(tr("Обложка ещё обновляется, подождите секунду"), true); return; }
    if (kind == QLatin1String("set")) {
        try {
            covers::loadPicture(image, crop);
        } catch (const std::exception& e) {
            notify(QString::fromUtf8(e.what()), true);
            return;
        }
    }
    m_coverBusy = true;
    spawn([this, kind, image, crop, path] {
        std::optional<FileSnapshot> snapshot;
        std::optional<covers::CoverResult> outcome;
        QString failure;
        try {
            snapshot = m_engine->releaseFile();
            if (kind == QLatin1String("set")) outcome = covers::applySet(path, image, crop);
            else if (kind == QLatin1String("remove")) outcome = covers::applyRemove(path);
            else outcome = covers::applyReset(path);
        } catch (const std::exception& e) {
            qWarning().noquote() << "Cover edit failed:" << e.what();
            failure = QString::fromUtf8(e.what());
            if (failure.isEmpty()) failure = tr("Не удалось изменить обложку");
        }
        try {
            if (snapshot) m_engine->restoreFile(*snapshot);
        } catch (...) {
            qWarning() << "Could not reopen the track after the cover edit";
        }
        m_coverBusy = false;
        refreshCover(path);
        if (!failure.isEmpty()) notify(failure, true);
        else if (outcome) notify(coverMessage(kind, *outcome));
    });
}

QJsonObject BackendController::trackTags() {
    const QString path = currentPath();
    if (path.isEmpty()) return {};
    QJsonObject values = tags::readEditable(path);
    values["filename"] = stem(path);
    const QString suffix = QFileInfo(path).suffix();
    values["ext"] = suffix.isEmpty() ? QString() : QStringLiteral(".") + suffix;
    return values;
}

void BackendController::editTrack(const QJsonObject& data) {
    const QString path = currentPath();
    if (path.isEmpty()) { notify(tr("Сначала выберите трек"), true); return; }
    if (m_coverBusy) { notify(tr("Файл сейчас обновляется, подождите секунду"), true); return; }
    m_coverBusy = true;
    spawn([this, data, path] {
        std::optional<FileSnapshot> snapshot;
        QString newPath = path;
        QStringList notes;
        QString failure;
        try {
            snapshot = m_engine->releaseFile();
            const char* keys[] = {"title", "artist", "album"};
            bool any = false;
            std::optional<QString> v[3];
            for (int i = 0; i < 3; ++i) {
                const QString k = QLatin1String(keys[i]);
                if (data.contains(k)) { v[i] = data.value(k).toString(); any = true; }
            }
            if (any) {
                try { tags::writeTags(path, v[0], v[1], v[2]); }
                catch (const tags::TagWriteError& e) { notes << QString::fromUtf8(e.what()); }
            }
            if (data.contains("filename") && !data.value("filename").isNull()) {
                const QString st = data.value("filename").toString();
                if (st != stem(path)) {
                    newPath = tags::renameFile(path, st);
                    std::lock_guard<std::mutex> l(m_ownMutex);
                    m_ownPaths.insert(pathKey(newPath));
                }
            }
        } catch (const std::exception& e) {
            qWarning().noquote() << "Track edit failed:" << e.what();
            failure = QString::fromUtf8(e.what());
            if (failure.isEmpty()) failure = tr("Не удалось изменить файл");
        }
        try {
            if (snapshot) {
                if (newPath != path) {
                    afterRename(path, newPath);
                    m_engine->load(newPath, snapshot->playing, snapshot->position);
                } else {
                    m_engine->restoreFile(*snapshot);
                }
            } else if (newPath != path) {
                afterRename(path, newPath);
            }
        } catch (...) {
            qWarning() << "Could not reopen the track after the edit";
        }
        m_coverBusy = false;
        refreshInfo(newPath);
        if (!failure.isEmpty()) notify(failure, true);
        else if (!notes.isEmpty()) notify(notes.join(" "), true);
        else notify(tr("Свойства трека сохранены"));
    });
}

void BackendController::afterRename(const QString& oldPath, const QString& newPath) {
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        for (QueueItem& item : m_queue)
            if (pathKey(item.path) == pathKey(oldPath)) { item.path = newPath; item.missing = false; }
        if (m_info && pathKey(m_info->path) == pathKey(oldPath)) m_info->path = newPath;
        touchLocked();
    }
    save();
}

void BackendController::refreshInfo(const QString& path) {
    TrackInfo info;
    try { info = readTrackInfo(path); }
    catch (...) { return; }
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    if (m_info && pathKey(m_info->path) != pathKey(path)) return;
    m_info = info;
    m_cover = info.coverDataUrl;
    for (QueueItem& item : m_queue)
        if (pathKey(item.path) == pathKey(path)) { item.title = info.title; item.artist = info.artist; }
    touchLocked();
}

void BackendController::refreshCover(const QString& path) {
    // Worker-thread callers: read the info right here (we are already off the main thread).
    TrackInfo info;
    try { info = readTrackInfo(path); }
    catch (...) { return; }
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    if (m_info && pathKey(m_info->path) == pathKey(info.path)) {
        m_info->coverDataUrl = info.coverDataUrl;
        m_info->coverOrigin = info.coverOrigin;
        m_info->coverRestorable = info.coverRestorable;
        m_cover = info.coverDataUrl;
        touchLocked();
    }
}

void BackendController::finishPendingCover() {}   // refreshCover() runs on the worker thread (see above)

void BackendController::startExport(const QString& destination) {
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_export.value("state").toString() == QLatin1String("running")) {
            m_error = tr("Экспорт уже выполняется");
            touchLocked();
            return;
        }
    }
    const QString source = currentPath();
    if (source.isEmpty()) { notify(tr("Сначала выберите трек"), true); return; }
    const QString ext = QFileInfo(destination).suffix().toLower();
    if (!exporter::isSupportedFormat(ext.isEmpty() ? QString() : QStringLiteral(".") + ext)) {
        notify(tr("Поддерживаются форматы MP3, FLAC и WAV"), true);
        return;
    }
    const double speed = m_engine->snapshotTransport().value("speed").toDouble(1.0);
    const QJsonObject reverb = m_reverb, echo = m_echo;
    const QString suffix = exporter::suggestedSuffix(speed, reverb, echo);
    m_exportCancel = false;
    {
        std::lock_guard<std::mutex> l(m_ownMutex);
        m_ownPaths.insert(pathKey(destination));   // the watcher must not queue our own export
    }
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        m_export = {{"state", "running"}, {"progress", 0.0}, {"path", destination}};
        touchLocked();
    }
    spawn([=, this] {
        auto setIdle = [this] { std::lock_guard<std::recursive_mutex> l(m_mutex); m_export = idleExport(); };
        try {
            const QString result = exporter::exportAudio(
                source, destination, speed, reverb, echo, suffix, true,
                [this, destination](double value) {
                    std::lock_guard<std::recursive_mutex> l(m_mutex);
                    m_export = {{"state", "running"}, {"progress", std::round(value * 1000.0) / 1000.0}, {"path", destination}};
                },
                &m_exportCancel);
            setIdle();
            notify(tr("Сохранено: {name}", {{"name", QFileInfo(result).fileName()}}));
        } catch (const exporter::ExportCancelled&) {
            setIdle();
            notify(tr("Экспорт отменён"));
        } catch (const std::exception& e) {
            qWarning().noquote() << "Audio export failed:" << e.what();
            setIdle();
            notify(tr("Не удалось сохранить: {error}", {{"error", QString::fromUtf8(e.what())}}), true);
        }
    });
}

// ---------------------------------------------------------------------------------------------------------------------
std::vector<EngineEvent> BackendController::pump() {
    finishPendingScan();
    applyFolderChanges();
    finishPendingCover();
    reapWorkers(false);
    syncStreamMeta();
    std::vector<EngineEvent> events = m_engine->poll();
    for (const EngineEvent& event : events) {
        const QString& kind = event.kind;
        if (kind == QLatin1String("loaded")) {
            if (!event.info) continue;
            std::lock_guard<std::recursive_mutex> l(m_mutex);
            m_info = *event.info;
            m_cover = event.info->coverDataUrl;
            if (m_index >= 0 && m_index < m_queue.size()) {
                QueueItem& item = m_queue[m_index];
                item.title = event.info->title;
                item.artist = event.info->artist;
                item.duration = event.info->duration;
            }
            m_error.clear();
            touchLocked();
        } else if (kind == QLatin1String("ready")) {
            touch();
        } else if (kind == QLatin1String("ended")) {
            next(true);
        } else if (kind == QLatin1String("error")) {
            QString message = event.data.value("message").toString();
            if (message.isEmpty()) message = tr("Ошибка воспроизведения");
            if (skipMissingCurrent()) continue;
            {
                std::lock_guard<std::recursive_mutex> l(m_mutex);
                if (message != m_error) { m_error = message; touchLocked(); }
            }
            qWarning().noquote() << "Playback error:" << message;
        } else if (kind == QLatin1String("device")) {
            std::lock_guard<std::recursive_mutex> l(m_mutex);
            const bool has = !event.data.isEmpty();
            bool changed = has != m_hasDevice || event.data != m_device;
            m_hasDevice = has;
            m_device = event.data;
            if (has && !m_error.isEmpty()) { m_error.clear(); changed = true; }
            if (changed) touchLocked();
        } else if (kind == QLatin1String("output_lost")) {
            std::lock_guard<std::recursive_mutex> l(m_mutex);
            const QString lost = event.data.value("message").toString();
            if (lost != m_outputLost) { m_outputLost = lost; touchLocked(); }
        } else if (kind == QLatin1String("device_error")) {
            const QString message = event.data.value("message").toString();
            std::lock_guard<std::recursive_mutex> l(m_mutex);
            if (message != m_error) { m_error = message; touchLocked(); }
        }
    }
    return events;
}

void BackendController::syncStreamMeta() {
    QString title;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_info) {
            QStringList parts;
            if (!m_info->artist.isEmpty()) parts << m_info->artist;
            if (!m_info->title.isEmpty()) parts << m_info->title;
            title = parts.join(" - ");
        } else if (m_index >= 0 && m_index < m_queue.size()) {
            title = m_queue[m_index].title;
        }
    }
    m_stream->setTitle(title);
    const bool playing = m_engine->snapshotTransport().value("status").toString() == kStatusPlaying;
    m_stream->setPlaying(playing);
    if (playing) {
        const double now = monotonicSeconds();
        if (now - m_lastPositionSave > 10.0) {
            m_lastPositionSave = now;
            rememberPosition();
            save();
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
QJsonObject BackendController::buildState() {
    const QJsonObject transport = m_engine->snapshotTransport();
    const QJsonArray outputs = m_engine->outputChoices();
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    QJsonArray queue;
    for (int i = 0; i < m_queue.size(); ++i) queue.append(m_queue[i].toJson(i, m_index));
    QJsonObject stream = m_stream->snapshot();
    stream["enabled"] = m_streamEnabled;
    QJsonValue device = transport.value("device");
    if (device.isNull() || device.isUndefined() || (device.isObject() && device.toObject().isEmpty()))
        device = m_hasDevice ? QJsonValue(m_device) : QJsonValue(QJsonValue::Null);
    const QJsonObject track = trackDict(transport);
    QJsonObject s;
    s["protocol"] = protocol::backendIdentity().value("protocol");
    s["state_version"] = m_version;
    s["status"] = transport.value("status");
    s["position"] = transport.value("position");
    s["duration"] = transport.value("duration");
    s["buffering"] = transport.value("buffering");
    s["speed"] = transport.value("speed");
    s["volume"] = transport.value("volume");
    s["repeat"] = m_repeat;
    s["shuffle"] = m_shuffle;
    s["fade_ms"] = m_fadeMs;
    s["language"] = m_language;
    s["app"] = m_app;
    s["stream"] = stream;
    s["last_dirs"] = m_lastDirs;
    s["reverb"] = m_reverb;
    s["echo"] = m_echo;
    s["track"] = track.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(track);
    s["cover"] = m_cover.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(m_cover);
    s["queue"] = queue;
    s["queue_index"] = m_index;
    s["device"] = device;
    s["outputs"] = outputs;
    s["output_lost"] = m_outputLost.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(m_outputLost);
    s["error"] = m_error.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(m_error);
    s["scanning"] = m_scanning;
    s["export"] = m_export;
    s["notice"] = QJsonObject{{"id", m_noticeId}, {"text", m_notice}};
    s["backend"] = protocol::backendIdentity();
    return s;
}

double BackendController::currentLevel() {
    QJsonObject app;
    { std::lock_guard<std::recursive_mutex> l(m_mutex); app = m_app; }
    if (!json::getBool(styles::effectiveApp(app), "cover_pulse", true)) return 0.0;
    return rawLevel();
}

double BackendController::rawLevel() { return m_engine->level(); }

QJsonObject BackendController::buildProgress() {
    const QJsonObject transport = m_engine->snapshotTransport();
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    const QJsonValue dev = transport.value("device");
    QJsonValue deviceName(QJsonValue::Null);
    if (dev.isObject() && !dev.toObject().isEmpty()) deviceName = dev.toObject().value("name");
    return {{"state_version", m_version},
            {"status", transport.value("status")},
            {"position", transport.value("position")},
            {"duration", transport.value("duration")},
            {"buffering", transport.value("buffering")},
            {"buffer_seconds", std::min(json::getDouble(transport, "buffer_seconds"), json::getDouble(transport, "buffer_capacity"))},
            {"device_name", deviceName},
            {"underruns", json::getInt(transport, "underruns")},
            {"export", m_export}};
}

QJsonObject BackendController::trackDict(const QJsonObject& transport) const {
    if (m_info) {
        QJsonObject data = m_info->toJson();
        data.remove("cover");
        const double dur = json::getDouble(transport, "duration");
        if (dur != 0.0) data["duration"] = dur;
        data["folder"] = folderName(m_info->path);
        return data;
    }
    if (m_index >= 0 && m_index < m_queue.size()) {
        const QueueItem& item = m_queue[m_index];
        return {{"path", item.path},
                {"title", item.title.isEmpty() ? stem(item.path) : item.title},
                {"artist", item.artist},
                {"album", ""},
                {"duration", std::round(item.duration * 1000.0) / 1000.0},
                {"sample_rate", 0},
                {"channels", 0},
                {"codec", ""},
                {"container", QFileInfo(item.path).suffix()},
                {"bit_rate", 0},
                {"folder", folderName(item.path)}};
    }
    return {};
}

TraySummary BackendController::traySummary() {
    QString title;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_info) title = m_info->title;
        if (title.isEmpty() && m_index >= 0 && m_index < m_queue.size())
            title = m_queue[m_index].title.isEmpty() ? stem(m_queue[m_index].path) : m_queue[m_index].title;
    }
    const QString status = m_engine->snapshotTransport().value("status").toString();
    return {title.isEmpty() ? tr("Ничего не играет") : title, status, status == kStatusPlaying};
}

QJsonObject BackendController::trayCard() {
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    QString title, artist;
    if (m_info) { title = m_info->title; artist = m_info->artist; }
    if (title.isEmpty() && m_index >= 0 && m_index < m_queue.size())
        title = m_queue[m_index].title.isEmpty() ? stem(m_queue[m_index].path) : m_queue[m_index].title;
    return {{"title", title}, {"artist", artist}, {"cover", m_cover}};
}

QJsonObject BackendController::mediaInfo() {
    std::lock_guard<std::recursive_mutex> l(m_mutex);
    QString title, artist, album;
    if (m_info) { title = m_info->title; artist = m_info->artist; album = m_info->album; }
    if (title.isEmpty() && m_index >= 0 && m_index < m_queue.size())
        title = m_queue[m_index].title.isEmpty() ? stem(m_queue[m_index].path) : m_queue[m_index].title;
    return {{"title", title}, {"artist", artist}, {"album", album}, {"cover", m_cover}};
}

// ---------------------------------------------------------------------------------------------------------------------
int BackendController::queueSize() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return static_cast<int>(m_queue.size()); }
int BackendController::queueIndex() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return m_index; }
QVector<QueueItem> BackendController::queueSnapshot() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return m_queue; }
QString BackendController::repeatMode() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return m_repeat; }
bool BackendController::shuffle() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return m_shuffle; }
QString BackendController::lastError() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return m_error; }
QString BackendController::lastNotice() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return m_notice; }
bool BackendController::scanning() const { std::lock_guard<std::recursive_mutex> l(m_mutex); return m_scanning; }

void BackendController::touch() { std::lock_guard<std::recursive_mutex> l(m_mutex); touchLocked(); }

void BackendController::rememberPosition() {
    QString path;
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        if (m_index < 0 || m_index >= m_queue.size()) return;
        path = m_queue[m_index].path;
    }
    const double pos = json::getDouble(m_engine->snapshotTransport(), "position");
    m_lastTrack = path;
    m_lastPosition = std::max(0.0, pos);
}

void BackendController::applyEngineApp() {
    QJsonObject app;
    { std::lock_guard<std::recursive_mutex> l(m_mutex); app = m_app; }
    m_engine->setTail(json::getBool(app, "fx_tail", false));
    m_engine->setFxCarry(json::getBool(app, "fx_carry", false));
    m_engine->setFxSmooth(json::getBool(app, "fx_smooth", true));
    m_engine->setOutputMode(json::getBool(app, "output_auto", true), json::getString(app, "output_device"));
}

void BackendController::save() {
    QJsonObject data;
    QJsonArray sources;
    for (const QString& s : m_sources.mid(0, 500)) sources.append(s);
    {
        std::lock_guard<std::recursive_mutex> l(m_mutex);
        data["volume"] = m_volume;
        data["speed"] = m_speed;
        data["repeat"] = m_repeat;
        data["shuffle"] = m_shuffle;
        data["fade_ms"] = m_fadeMs;
        data["reverb"] = m_reverb;
        data["echo"] = m_echo;
        data["language"] = m_language;
        data["stream"] = QJsonObject{{"enabled", m_streamEnabled},
                                     {"volume", m_stream->volume()},
                                     {"port", m_stream->port()},
                                     {"lan", m_stream->allowLan()},
                                     {"bitrate", m_stream->bitrate()}};
        data["app"] = m_app;
        data["last_dirs"] = m_lastDirs;
        data["queue_sources"] = sources;
        data["last_track"] = m_lastTrack;
        data["last_position"] = std::round(m_lastPosition * 100.0) / 100.0;
    }
    std::lock_guard<std::mutex> sl(m_saveMutex);
    m_settings.save(data);
}

}  // namespace uni
