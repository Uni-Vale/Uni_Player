// Backend controller (port of uni_audio/controller.py): the single source of truth for playback state.
// All state mutation happens on the backend's Qt/main thread (commands are queued, results polled in pump());
// worker threads (scan, cover/track edit, export) only touch state under the mutex through notify()/touch().
#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "audio/audio_engine.h"
#include "media/library.h"
#include "media/metadata.h"
#include "media/stream_server.h"
#include "common/settings.h"

namespace uni {

struct QueueItem {
    QString path;
    QString title;
    QString artist;
    double duration = 0.0;
    QString root;      // watched folder this track came from ("" = dropped file)
    QString relDir;    // folder relative to root ("" = directly in root)
    bool missing = false;

    QString group() const;
    QJsonObject toJson(int index, int active) const;
};

struct CommandResult {
    QString cmd;
    bool ok = true;
    QString requestId;      // empty = none
    QString message;
};

struct TraySummary { QString title; QString status; bool playing = false; };

// Pure "which index comes next" logic (BackendController::next).  Returns -1 when playback should stay in the
// "ended" state (auto-advance past the end without repeat-all).  `pick` chooses among `n` candidates (shuffle).
int nextTarget(int count, int index, bool autoAdvance, const QString& repeat, bool shuffle,
               const std::function<int(int)>& pick = {});
// Index of the previous track (wraps around), -1 for an empty queue.
int previousTarget(int count, int index);

class BackendController {
public:
    explicit BackendController(const QString& settingsPath = {});
    ~BackendController();

    void start(bool autoplay = false);     // autoplay: the restored session starts playing
    void close();

    // thread-safe
    void enqueueCommand(const QString& cmd, const QJsonObject& data, const QString& requestId = {});
    std::vector<CommandResult> processCommands();
    std::vector<EngineEvent> pump();

    std::pair<int, QJsonObject> appSettings() const;
    bool shutdownRequested() const { return m_shutdownRequested; }
    int version() const;

    // transport API (also used by tray / media keys)
    void toggle();
    void play();
    void pause();
    void stop();
    void next(bool autoAdvance = false);
    void previous();
    // direction 0 = explicit pick (missing file reported, nothing changes); +-1 = skip missing in that direction
    void playIndex(int index, int direction = 0, bool autoAdvance = false, bool autoplay = true, double start = 0.0);
    void seek(double position);
    void clearQueue();
    void removeIndex(int index);

    QJsonObject buildState();
    QJsonObject buildProgress();
    double currentLevel();
    double rawLevel();
    QJsonObject trackTags();
    TraySummary traySummary();
    QJsonObject trayCard();            // {title, artist, cover}
    QJsonObject mediaInfo();           // {title, artist, album, cover(data URL)} for the OS media panel

    // introspection (tests / media keys)
    int queueSize() const;
    int queueIndex() const;
    QVector<QueueItem> queueSnapshot() const;
    QString repeatMode() const;
    bool shuffle() const;
    QString lastError() const;
    QString lastNotice() const;
    QString currentPath() const;
    bool scanning() const;
    AudioEngine& engine() { return *m_engine; }
    // test hook: deterministic shuffle choice
    void setRandomPicker(std::function<int(int)> fn) { m_pick = std::move(fn); }

private:
    struct ScanJob;
    struct CoverJob;
    struct Worker { std::thread th; std::shared_ptr<std::atomic<bool>> done; };

    void execute(const QString& cmd, const QJsonObject& data);
    void setStream(const QJsonObject& data);
    void beginOpenPaths(const QStringList& raw, bool remember = true);
    void finishPendingScan();
    void startWatcher(const QStringList& roots, const QVector<ScannedTrack>& tracks);
    void stopWatcher();
    void applyFolderChanges();
    void applyFolderChange(const FolderChange& change);
    bool skipMissingCurrent();
    QString currentPathLocked() const;
    void notify(const QString& text, bool error = false);
    void coverAction(const std::function<QString(const QString&)>& action, const QString& success);
    void coverEdit(const QString& kind, const QString& image = {}, const std::vector<double>& crop = {});
    void editTrack(const QJsonObject& data);
    void afterRename(const QString& oldPath, const QString& newPath);
    void refreshInfo(const QString& path);
    void refreshCover(const QString& path);
    void finishPendingCover();
    void startExport(const QString& destination);
    void syncStreamMeta();
    void touch();
    void touchLocked() { ++m_version; }
    void rememberPosition();
    void applyEngineApp();
    void save();
    void restoreSession(bool autoplay);
    QJsonObject trackDict(const QJsonObject& transport) const;
    void spawn(std::function<void()> fn);
    void reapWorkers(bool join);

    SettingsStore m_settings;
    std::mutex m_saveMutex;
    QString m_language;
    mutable std::recursive_mutex m_mutex;

    std::unique_ptr<StreamHub> m_stream;           // declared before the engine: destroyed after it
    std::unique_ptr<AudioEngine> m_engine;

    QVector<QueueItem> m_queue;
    int m_index = -1;
    QString m_repeat = "off";
    bool m_shuffle = false;
    double m_volume = 0.8, m_speed = 1.0;
    int m_fadeMs = 180;
    QJsonObject m_reverb, m_echo;
    QJsonObject m_lastDirs;
    QStringList m_sources;
    QString m_lastTrack;
    double m_lastPosition = 0.0;
    std::optional<QJsonObject> m_restore;       // {track, position, autoplay}
    double m_lastPositionSave = 0.0;

    QJsonObject m_app;
    std::atomic<int> m_appVersion{0};
    bool m_streamEnabled = false;
    std::optional<TrackInfo> m_info;
    QString m_cover;
    QJsonObject m_device;                        // empty = null
    bool m_hasDevice = false;
    QString m_error;
    QString m_outputLost;
    bool m_scanning = false;
    int m_version = 0;

    std::mutex m_cmdMutex;
    struct Cmd { QString cmd; QJsonObject data; QString id; };
    std::deque<Cmd> m_commands;
    std::atomic<bool> m_shutdownRequested{false};

    int m_scanToken = 0;
    std::shared_ptr<ScanJob> m_pendingScan;
    QStringList m_pendingRoots;
    int m_pendingToken = 0;
    std::vector<std::shared_ptr<ScanJob>> m_retiredScans;
    std::shared_ptr<CoverJob> m_pendingCover;
    std::atomic<bool> m_closed{false};

    QJsonObject m_export;
    std::atomic<bool> m_exportCancel{false};
    int m_noticeId = 0;
    QString m_notice;
    std::atomic<bool> m_coverBusy{false};

    std::unique_ptr<FolderWatcher> m_watcher;
    std::mutex m_watchMutex;
    std::deque<FolderChange> m_watchChanges;
    mutable std::mutex m_ownMutex;
    QSet<QString> m_ownPaths;                    // files the player itself created

    std::mutex m_workerMutex;
    std::vector<Worker> m_workers;
    std::function<int(int)> m_pick;
};

}  // namespace uni
