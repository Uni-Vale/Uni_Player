// Qt-facing bridge between QML and the backend IPC client (port of ui/bridge.py).
//
// The QML layer contains no audio logic: it binds to a small immutable `player` map, a queue
// model and a handful of invokable commands.  Incoming IPC messages are processed on the GUI
// thread at 25 Hz, which coalesces progress updates and keeps redraw work bounded.
#pragma once
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <deque>

#include "queue_model.h"

#include <QQuickWindow>

namespace uni {

class UiIpcClient;

class UiBridge : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool connected READ connected NOTIFY connectedChanged)
    Q_PROPERTY(QVariantMap player READ player NOTIFY playerChanged)
    Q_PROPERTY(QString coverSource READ coverSource NOTIFY coverChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
    Q_PROPERTY(QString graphicsInfo READ graphicsInfo NOTIFY graphicsChanged)
    Q_PROPERTY(QString blurInfo READ blurInfo NOTIFY graphicsChanged)
    Q_PROPERTY(double level READ level NOTIFY levelChanged)
    Q_PROPERTY(QVariantMap exportInfo READ exportInfo NOTIFY exportChanged)
    Q_PROPERTY(QString noticeText READ noticeText NOTIFY noticeChanged)
    Q_PROPERTY(bool pulseEnabled READ pulseEnabled CONSTANT)
    Q_PROPERTY(int connectionEpoch READ connectionEpoch NOTIFY connectionEpochChanged)
    Q_PROPERTY(bool backendStarting READ backendStarting NOTIFY backendStartingChanged)
    Q_PROPERTY(QVariantMap aboutInfo READ aboutInfo CONSTANT)
    Q_PROPERTY(QString grainSource READ grainSource CONSTANT)
    Q_PROPERTY(QVariantList uiStyles READ uiStyles CONSTANT)
    Q_PROPERTY(QString language READ language NOTIFY languageChanged)
    Q_PROPERTY(QVariantMap translations READ translations CONSTANT)

public:
    explicit UiBridge(UiIpcClient* ipc, bool autostartBackend = true, QObject* parent = nullptr);
    ~UiBridge() override;

    QueueModel* queueModel() { return &m_queue; }

    bool connected() const { return m_connected; }
    const QVariantMap& player() const { return m_player; }
    QString coverSource() const { return m_cover; }
    QString errorText() const { return m_error; }
    QString graphicsInfo() const { return m_graphicsInfo; }
    QString blurInfo() const { return m_blurInfo; }
    double level() const { return m_level; }
    QVariantMap exportInfo() const { return m_exportInfo; }
    QString noticeText() const { return m_notice; }
    bool pulseEnabled() const { return m_pulseEnabled; }
    int connectionEpoch() const { return m_connectionEpoch; }
    bool backendStarting() const { return m_backendStarting; }
    QVariantMap aboutInfo() const;
    QString grainSource() const;
    QVariantList uiStyles() const;
    QString language() const { return m_language; }
    QVariantMap translations() const;

    void attachWindow(QQuickWindow* window) { m_window = window; }
    void setGraphicsInfo(const QString& graphics, const QString& blur);
    // Files coming from the shell ("Open with", context menu) / a second UI instance.
    void queueOpenPaths(const QStringList& paths);
    void shutdown();

    // ---- QML slots ----
    Q_INVOKABLE void reportError(const QString& message);
    Q_INVOKABLE void togglePlay();
    Q_INVOKABLE void play();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void seekTo(double seconds);
    Q_INVOKABLE void setVolume(double value);
    Q_INVOKABLE void setSpeed(double value);
    Q_INVOKABLE void setAppFlag(const QString& key, bool value);
    Q_INVOKABLE void openExternal(const QString& url);
    Q_INVOKABLE void copyToClipboard(const QString& text);
    Q_INVOKABLE void setStyleParam(const QString& key, double value);
    Q_INVOKABLE void setUiStyle(const QString& styleId);
    Q_INVOKABLE void setOutputDevice(const QString& key);
    Q_INVOKABLE void refreshOutputs();
    Q_INVOKABLE void setGlassOpacity(double value);
    Q_INVOKABLE void setStreamBitrate(int kbps);
    Q_INVOKABLE void setLanguage(const QString& lang);
    Q_INVOKABLE void setStreamEnabled(bool enabled);
    Q_INVOKABLE void setStreamVolume(double value);
    Q_INVOKABLE void setStreamLan(bool enabled);
    Q_INVOKABLE void setStreamPort(int port);
    Q_INVOKABLE QString lastDir(const QString& kind);
    Q_INVOKABLE void setFade(double ms);
    Q_INVOKABLE void setReverb(bool enabled, double room, double damping, double wet);
    Q_INVOKABLE void setEcho(bool enabled, double delay, double feedback, double mix);
    Q_INVOKABLE void stopPlayback();
    Q_INVOKABLE void nextTrack();
    Q_INVOKABLE void previousTrack();
    Q_INVOKABLE void cycleRepeat();
    Q_INVOKABLE void toggleShuffle();
    Q_INVOKABLE void playQueueIndex(int index);
    Q_INVOKABLE void clearQueue();
    Q_INVOKABLE void openPaths(const QVariantList& urls);
    Q_INVOKABLE QString exportSuggestion();
    Q_INVOKABLE void exportAudio(const QVariant& url, const QString& extension);
    Q_INVOKABLE void cancelExport();
    Q_INVOKABLE QString coverSuggestion();
    Q_INVOKABLE void exportCover(const QVariant& url);
    Q_INVOKABLE void setCover(const QVariant& url);
    Q_INVOKABLE void setCoverCropped(const QVariant& url, const QVariant& crop);
    Q_INVOKABLE QVariant trackProps();
    Q_INVOKABLE void editTrack(const QString& filename, const QString& title, const QString& artist,
                               const QString& album);
    Q_INVOKABLE void removeCover();
    Q_INVOKABLE void resetCover();
    Q_INVOKABLE void clearNotice();
    Q_INVOKABLE void requestState();
    Q_INVOKABLE void clearError();
    Q_INVOKABLE void launchBackend();
    Q_INVOKABLE void shutdownBackend();
    Q_INVOKABLE void closeWindow();
    Q_INVOKABLE void minimizeWindow();
    Q_INVOKABLE void startWindowMove();
    Q_INVOKABLE void startWindowResize(const QString& edges);

signals:
    void connectedChanged();
    void playerChanged();
    void coverChanged();
    void errorChanged();
    void graphicsChanged();
    void connectionEpochChanged();
    void backendStartingChanged();
    void levelChanged();
    void exportChanged();
    void noticeChanged();
    void languageChanged();
    void quitRequested();

private:
    void poll();
    void setConnected(bool connected);
    void setBackendStarting(bool starting);
    void maybeAutostartBackend();
    void handleMessage(const QJsonObject& message);
    void applyState(const QJsonObject& state);
    void applyProgress(const QJsonObject& progress);
    void setExport(const QJsonValue& info);
    void applyNotice(const QJsonValue& notice);
    void setError(const QString& message) { reportError(message); }
    QJsonObject appState(const QJsonValue& raw) const;
    static QJsonObject streamState(const QJsonValue& raw);
    void rememberDir(const QString& kind, const QString& path);
    void flushPendingOpen();
    static QString urlToPath(const QVariant& value);
    void send(const QString& cmd, const QJsonObject& data = {});

    UiIpcClient* m_ipc;
    QueueModel m_queue;
    QPointer<QQuickWindow> m_window;
    bool m_connected = false;
    int m_connectionEpoch = 0;
    QString m_cover;
    QString m_error;
    QString m_lastBackendError;
    QString m_graphicsInfo;
    QString m_blurInfo;
    qint64 m_stateVersion = -1;
    bool m_autostartEnabled = true;
    bool m_backendStarting = false;
    double m_level = 0.0;
    QVariantMap m_exportInfo;
    QString m_notice;
    QString m_exportDir;
    bool m_noticeSeenValid = false;
    qint64 m_noticeSeen = 0;
    bool m_pulseEnabled = true;
    QStringList m_pendingOpen;
    int m_backendLaunchCount = 0;
    double m_lastBackendLaunch = -1e9;
    QString m_language;
    QMap<QString, QString> m_lastDirs;
    QVariantMap m_player;
    QTimer m_openTimer;
    QTimer m_timer;
    QTimer m_autostartTimer;
    std::deque<QJsonObject> m_incoming;
    mutable QVariantMap m_aboutCache;
    mutable bool m_aboutLoaded = false;
};

}  // namespace uni
