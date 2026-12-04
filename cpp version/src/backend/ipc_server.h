// IPC server (port of uni_audio/ipc_server.py) on QLocalServer.  Lives in the Qt main thread (no extra thread):
// one UI peer (hello {client:"ui"}) + any number of external API peers that only receive replies to their own requests.
#pragma once
#include <QHash>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include "common/ipc_framing.h"

namespace uni {

class BackendController;

class IpcServer : public QObject {
    Q_OBJECT
public:
    explicit IpcServer(BackendController* controller, QObject* parent = nullptr);
    ~IpcServer() override;

    // Removes a stale socket, listens on `name` (default paths::ipcName()) and starts the publisher timer.
    bool listen(const QString& name = {});
    void stop();
    QString startupError() const { return m_startupError; }
    QString serverName() const { return m_name; }

    bool uiConnected() const { return m_ui != nullptr; }
    void sendAck(const QString& cmd, const QString& requestId, bool ok, const QString& message = {});
    void sendError(const QString& message, const QString& code = "error", const QString& requestId = {});
    void sendNotification(const QString& event, const QString& message);   // UI only
    void forceSnapshot() { m_forceSnapshot = true; }
    void flushUi(int timeoutMs = 300);
    void publishNow() { publish(); }

private slots:
    void onNewConnection();
    void publish();

private:
    struct Peer {
        QLocalSocket* socket = nullptr;
        ipc::LineFramer framer;
    };
    struct ApiRequest { QPointer<QLocalSocket> socket; QString original; };

    void onReadyRead(QLocalSocket* s);
    void dropPeer(QLocalSocket* s);
    void handleUi(const QJsonObject& m);
    void handleOther(QLocalSocket* s, const QJsonObject& m);
    void handleApi(QLocalSocket* s, const QJsonObject& m);
    bool routeApi(const QJsonObject& message, const QString& requestId);
    void sendTo(QLocalSocket* s, const QJsonObject& m);
    void toUi(const QJsonObject& m, bool droppable = false);

    BackendController* m_ctl;
    QLocalServer m_server;
    QTimer m_timer;
    QString m_name, m_startupError;
    QHash<QLocalSocket*, Peer*> m_peers;
    QLocalSocket* m_ui = nullptr;
    QHash<QString, ApiRequest> m_api;
    qint64 m_apiSerial = 0;
    bool m_forceSnapshot = true;
    int m_lastVersion = -1;
    double m_lastProgress = 0, m_lastLevel = 0, m_lastLevelSent = -1;
};

}  // namespace uni
