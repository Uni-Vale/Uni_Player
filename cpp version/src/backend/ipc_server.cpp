#include "ipc_server.h"

#include <QDateTime>
#include <chrono>
#include <cmath>

#include "common/i18n.h"
#include "common/paths.h"
#include "common/protocol.h"
#include "controller.h"

namespace uni {


namespace {
constexpr double kProgressActive = 0.10;
constexpr double kProgressIdle = 0.50;
constexpr double kLevelInterval = 0.033;
constexpr double kLevelEpsilon = 0.012;
constexpr qint64 kDroppableLimit = 256 * 1024;        // slow UI: skip stale progress/level frames
constexpr qint64 kHardLimit = 64 * 1024 * 1024;       // UI that never reads: disconnect
double now() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}
QString idOf(const QJsonObject& m) {
    const QJsonValue v = m.value("id");
    return v.isString() ? v.toString() : QString();
}
}  // namespace

IpcServer::IpcServer(BackendController* controller, QObject* parent) : QObject(parent), m_ctl(controller) {
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    m_server.setMaxPendingConnections(64);
    connect(&m_server, &QLocalServer::newConnection, this, &IpcServer::onNewConnection);
    m_timer.setInterval(30);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &IpcServer::publish);
}

IpcServer::~IpcServer() { stop(); }

bool IpcServer::listen(const QString& name) {
    m_name = name.isEmpty() ? paths::ipcName() : name;
    QLocalServer::removeServer(m_name);   // stale socket of a crashed backend (single instance is guarded by the lock)
    if (!m_server.listen(m_name)) {
        m_startupError = i18n::tr("Не удалось занять IPC-канал: {error}", {{"error", m_server.errorString()}});
        qCritical().noquote() << m_startupError;
        return false;
    }
    qInfo().noquote() << "IPC listening at" << m_server.fullServerName();
    m_timer.start();
    return true;
}

void IpcServer::stop() {
    m_timer.stop();
    if (m_server.isListening()) m_server.close();
    const auto peers = m_peers.keys();
    for (QLocalSocket* s : peers) {
        s->disconnect(this);
        s->flush();
        s->waitForBytesWritten(50);   // deliver the final ack (e.g. of `shutdown`)
        s->abort();
        delete m_peers.take(s);
        s->deleteLater();
    }
    m_ui = nullptr;
    m_api.clear();
}

void IpcServer::onNewConnection() {
    while (QLocalSocket* s = m_server.nextPendingConnection()) {
        auto* p = new Peer;
        p->socket = s;
        m_peers.insert(s, p);
        connect(s, &QLocalSocket::readyRead, this, [this, s] { onReadyRead(s); });
        connect(s, &QLocalSocket::disconnected, this, [this, s] { dropPeer(s); });
        if (s->bytesAvailable() > 0) onReadyRead(s);
    }
}

void IpcServer::dropPeer(QLocalSocket* s) {
    auto it = m_peers.find(s);
    if (it == m_peers.end()) return;
    delete it.value();
    m_peers.erase(it);
    if (m_ui == s) {
        m_ui = nullptr;
        m_forceSnapshot = true;
        qInfo() << "UI disconnected (pipe closed)";
    }
    for (auto a = m_api.begin(); a != m_api.end();) {
        if (a->socket.isNull() || a->socket.data() == s) a = m_api.erase(a);
        else ++a;
    }
    s->disconnect(this);
    s->deleteLater();
}

void IpcServer::onReadyRead(QLocalSocket* s) {
    auto it = m_peers.find(s);
    if (it == m_peers.end()) return;
    Peer* p = it.value();
    p->framer.feed(s->readAll());
    if (p->framer.overflow()) {
        qWarning() << "IPC message too large; dropping connection";
        s->abort();
        dropPeer(s);
        return;
    }
    while (auto m = p->framer.next()) {
        if (!m_peers.contains(s)) return;
        if (s == m_ui) handleUi(*m);
        else handleOther(s, *m);
    }
}

void IpcServer::handleOther(QLocalSocket* s, const QJsonObject& m) {
    QString client;
    if (protocol::isHello(m)) {
        const QJsonValue d = m.value("data");
        client = d.isObject() ? d.toObject().value("client").toVariant().toString() : QStringLiteral("ui");
        if (d.isObject() && !d.toObject().contains("client")) client = QStringLiteral("ui");
    }
    if (client == QLatin1String("ui")) {
        if (m_ui != nullptr) {
            sendTo(s, protocol::error(i18n::tr("UI уже подключён"), "ui_busy"));
            return;
        }
        m_ui = s;
        m_forceSnapshot = true;
        qInfo() << "UI connected (hello)";
        return;
    }
    handleApi(s, m);
}

void IpcServer::handleApi(QLocalSocket* s, const QJsonObject& m) {
    if (protocol::isHello(m)) return;   // optional for API peers
    const QString original = idOf(m);
    protocol::ValidatedCommand v;
    try {
        v = protocol::validateCommand(m);
    } catch (const protocol::ProtocolError& e) {
        sendTo(s, protocol::error(e.message, "protocol", original));
        return;
    }
    if (v.cmd == QLatin1String("request_state")) {
        sendTo(s, protocol::state(m_ctl->buildState(), original));
        return;
    }
    if (m_api.size() > 512) m_api.clear();
    const QString internal = QStringLiteral("api-%1").arg(++m_apiSerial);
    m_api.insert(internal, {QPointer<QLocalSocket>(s), original});
    m_ctl->enqueueCommand(v.cmd, v.data, internal);
}

void IpcServer::handleUi(const QJsonObject& m) {
    if (protocol::isHello(m)) { m_forceSnapshot = true; return; }
    const QString original = idOf(m);
    try {
        const auto v = protocol::validateCommand(m);
        m_ctl->enqueueCommand(v.cmd, v.data, v.requestId);
    } catch (const protocol::ProtocolError& e) {
        qWarning().noquote() << "Rejected IPC command:" << e.message;
        sendError(e.message, "protocol", original);
    }
}

bool IpcServer::routeApi(const QJsonObject& message, const QString& requestId) {
    if (requestId.isEmpty()) return false;
    auto it = m_api.find(requestId);
    if (it == m_api.end()) return false;
    const ApiRequest req = it.value();
    m_api.erase(it);
    if (req.original.isEmpty() || req.socket.isNull()) return true;   // client did not ask for an answer
    QJsonObject out = message;
    out["id"] = req.original;
    sendTo(req.socket.data(), out);
    return true;
}

void IpcServer::sendAck(const QString& cmd, const QString& requestId, bool ok, const QString& message) {
    const QJsonObject m = protocol::ack(cmd, requestId, ok, message);
    if (routeApi(m, requestId)) return;
    toUi(m);
}

void IpcServer::sendError(const QString& message, const QString& code, const QString& requestId) {
    const QJsonObject m = protocol::error(message, code, requestId);
    if (routeApi(m, requestId)) return;
    toUi(m);
}

void IpcServer::sendNotification(const QString& event, const QString& message) {
    toUi(protocol::notify(event, message));
}

void IpcServer::sendTo(QLocalSocket* s, const QJsonObject& m) {
    if (!s || s->state() != QLocalSocket::ConnectedState) return;
    s->write(ipc::encode(m));
}

void IpcServer::toUi(const QJsonObject& m, bool droppable) {
    if (!m_ui) return;
    if (m_ui->bytesToWrite() > kHardLimit) {
        qInfo() << "UI disconnected (send backlog)";
        QLocalSocket* s = m_ui;
        s->abort();
        dropPeer(s);
        return;
    }
    if (droppable && m_ui->bytesToWrite() > kDroppableLimit) return;
    m_ui->write(ipc::encode(m));
}

void IpcServer::flushUi(int timeoutMs) {
    if (m_ui) { m_ui->flush(); m_ui->waitForBytesWritten(timeoutMs); }
}

void IpcServer::publish() {
    if (!m_ui) {
        m_forceSnapshot = true;
        return;
    }
    try {
        const int version = m_ctl->version();
        const double t = now();
        if (m_forceSnapshot || version != m_lastVersion) {
            toUi(protocol::state(m_ctl->buildState()));
            m_lastVersion = version;
            m_forceSnapshot = false;
            m_lastProgress = t;
            m_lastLevelSent = -1.0;
            if (!m_ui) return;
        }
        const QJsonObject progress = m_ctl->buildProgress();
        const QString status = progress.value("status").toString();
        const bool active = status == QLatin1String("playing") || status == QLatin1String("loading");
        const double interval = active ? kProgressActive : kProgressIdle;
        if (t - m_lastProgress >= interval) {
            toUi(protocol::progress(progress), true);
            m_lastProgress = t;
            if (!m_ui) return;
        }
        if (t - m_lastLevel >= kLevelInterval) {
            const double level = active ? m_ctl->currentLevel() : 0.0;
            if (std::fabs(level - m_lastLevelSent) >= kLevelEpsilon || (level == 0.0 && m_lastLevelSent != 0.0)) {
                toUi(protocol::level(level), true);
                m_lastLevelSent = level;
            }
            m_lastLevel = t;
        }
    } catch (const std::exception& e) {
        qCritical().noquote() << "State publication failed:" << e.what();
    }
}

}  // namespace uni
