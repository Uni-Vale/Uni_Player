// Reconnect-aware IPC client for the UI (port of ui/ipc_client.py).
// Lives on the UI thread: QLocalSocket + newline-delimited JSON.  Closing the window
// can never terminate the backend; the client simply reconnects with a bounded backoff.
#pragma once
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <deque>

#include "common/ipc_framing.h"

class QLocalSocket;

namespace uni {

class UiIpcClient : public QObject {
    Q_OBJECT
public:
    explicit UiIpcClient(QObject* parent = nullptr);
    ~UiIpcClient() override;

    bool connected() const { return m_connected; }
    // Increments on every (re)connect; the UI uses it to resend hello-sensitive state.
    int connectionEpoch() const { return m_epoch; }

    // Returns the request id (generated when empty).  Commands issued while disconnected are
    // kept in a bounded queue (oldest dropped) and flushed after the next connect.
    QString sendCommand(const QString& cmd, const QJsonObject& data = {}, const QString& requestId = {});

    void start();
    void stop();

signals:
    void messageReceived(const QJsonObject& message);
    void connectedChanged(bool connected);

private slots:
    void dial();
    void onSocketConnected();
    void onReadyRead();
    void onSocketClosed();
    void checkLiveness();

private:
    void teardown(bool wasConnected);
    void scheduleReconnect();
    void writeMessage(const QJsonObject& message);

    static constexpr int kReconnectMinMs = 500;
    static constexpr int kReconnectMaxMs = 2000;
    static constexpr int kStaleMs = 4000;
    static constexpr size_t kMaxPending = 256;

    QLocalSocket* m_sock = nullptr;
    ipc::LineFramer m_framer;
    QTimer m_reconnect;
    QTimer m_liveness;
    QElapsedTimer m_lastRx;
    std::deque<QJsonObject> m_pending;
    bool m_connected = false;
    bool m_running = false;
    int m_epoch = 0;
    int m_backoffMs = kReconnectMinMs;
};

}  // namespace uni
