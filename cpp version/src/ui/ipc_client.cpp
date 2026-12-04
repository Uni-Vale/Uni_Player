#include "ipc_client.h"

#include <QLocalSocket>
#include <QUuid>
#include <QtDebug>

#include "common/paths.h"
#include "common/protocol.h"

namespace uni {

UiIpcClient::UiIpcClient(QObject* parent) : QObject(parent) {
    m_reconnect.setSingleShot(true);
    connect(&m_reconnect, &QTimer::timeout, this, &UiIpcClient::dial);
    m_liveness.setInterval(500);
    connect(&m_liveness, &QTimer::timeout, this, &UiIpcClient::checkLiveness);
}

UiIpcClient::~UiIpcClient() { stop(); }

QString UiIpcClient::sendCommand(const QString& cmd, const QJsonObject& data, const QString& requestId) {
    const QString id = requestId.isEmpty() ? QUuid::createUuid().toString(QUuid::Id128) : requestId;
    QJsonObject message = protocol::command(cmd, data, id);
    if (m_connected && m_sock) {
        writeMessage(message);
    } else {
        m_pending.push_back(std::move(message));
        while (m_pending.size() > kMaxPending) m_pending.pop_front();   // drop-oldest
    }
    return id;
}

void UiIpcClient::writeMessage(const QJsonObject& message) {
    if (m_sock) m_sock->write(ipc::encode(message));
}

void UiIpcClient::start() {
    if (m_running) return;
    m_running = true;
    m_backoffMs = kReconnectMinMs;
    m_liveness.start();
    dial();
}

void UiIpcClient::stop() {
    if (!m_running && !m_sock) return;
    m_running = false;
    m_reconnect.stop();
    m_liveness.stop();
    if (m_sock) {
        QLocalSocket* sock = m_sock;
        m_sock = nullptr;
        sock->disconnect(this);
        sock->abort();
        sock->deleteLater();
    }
    m_connected = false;
}

void UiIpcClient::dial() {
    if (!m_running || m_sock) return;
    m_framer = {};
    m_sock = new QLocalSocket(this);
    connect(m_sock, &QLocalSocket::connected, this, &UiIpcClient::onSocketConnected);
    connect(m_sock, &QLocalSocket::readyRead, this, &UiIpcClient::onReadyRead);
    connect(m_sock, &QLocalSocket::disconnected, this, &UiIpcClient::onSocketClosed);
    connect(m_sock, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) { onSocketClosed(); });
    m_sock->connectToServer(paths::ipcName());
}

void UiIpcClient::onSocketConnected() {
    if (!m_sock) return;
    m_lastRx.start();
    writeMessage(protocol::hello("ui"));
    m_connected = true;
    ++m_epoch;
    m_backoffMs = kReconnectMinMs;
    qInfo() << "Connected to backend";
    emit messageReceived(QJsonObject{{"kind", "connection"}, {"data", QJsonObject{{"connected", true}}}});
    emit connectedChanged(true);
    while (!m_pending.empty()) {
        writeMessage(m_pending.front());
        m_pending.pop_front();
    }
}

void UiIpcClient::onReadyRead() {
    if (!m_sock) return;
    m_framer.feed(m_sock->readAll());
    if (m_framer.overflow()) {
        qWarning() << "IPC frame too large; dropping connection";
        onSocketClosed();
        return;
    }
    while (auto message = m_framer.next()) {
        m_lastRx.start();
        emit messageReceived(*message);
        if (!m_sock) return;   // closed from a handler
    }
}

void UiIpcClient::checkLiveness() {
    if (m_connected && m_sock && m_lastRx.isValid() && m_lastRx.elapsed() > kStaleMs) {
        qDebug() << "IPC connection unavailable: backend heartbeat lost";
        onSocketClosed();
    }
}

void UiIpcClient::onSocketClosed() {
    if (!m_sock) return;   // already handled (disconnected + errorOccurred both fire)
    const bool was = m_connected;
    QLocalSocket* sock = m_sock;
    m_sock = nullptr;
    sock->disconnect(this);
    sock->abort();
    sock->deleteLater();
    teardown(was);
}

void UiIpcClient::teardown(bool wasConnected) {
    m_connected = false;
    m_pending.clear();
    if (wasConnected) qInfo() << "Disconnected from backend";
    emit messageReceived(QJsonObject{{"kind", "connection"}, {"data", QJsonObject{{"connected", false}}}});
    if (wasConnected) emit connectedChanged(false);
    scheduleReconnect();
}

void UiIpcClient::scheduleReconnect() {
    if (!m_running) return;
    m_reconnect.start(m_backoffMs);
    m_backoffMs = std::min(kReconnectMaxMs, static_cast<int>(m_backoffMs * 1.5));
}

}  // namespace uni
