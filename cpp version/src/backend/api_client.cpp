#include "api_client.h"

#include <QElapsedTimer>
#include <QUuid>

#include "common/paths.h"
#include "common/protocol.h"

namespace uni {

UniAudioClient::UniAudioClient(double timeoutSeconds, const QString& ipcName)
    : m_timeout(timeoutSeconds), m_name(ipcName.isEmpty() ? paths::ipcName() : ipcName) {}

UniAudioClient::~UniAudioClient() { close(); }

bool UniAudioClient::connected() const { return m_sock && m_sock->state() == QLocalSocket::ConnectedState; }

UniAudioClient& UniAudioClient::connect() {
    if (connected()) return *this;
    m_sock = std::make_unique<QLocalSocket>();
    m_framer = {};
    m_sock->connectToServer(m_name);
    if (!m_sock->waitForConnected(static_cast<int>(m_timeout * 1000))) {
        const QString why = m_sock->errorString();
        m_sock.reset();
        throw ApiError(QStringLiteral("UNI Audio backend is not running (%1)").arg(why));
    }
    return *this;
}

void UniAudioClient::close() {
    if (m_sock) {
        m_sock->abort();
        m_sock.reset();
    }
}

QJsonObject UniAudioClient::request(const QJsonObject& message, const QString& wantKind) {
    if (!connected()) throw ApiError(QStringLiteral("not connected"));
    const QString requestId = message.value("id").toString();
    m_sock->write(ipc::encode(message));
    QElapsedTimer timer;
    timer.start();
    const qint64 limit = static_cast<qint64>(m_timeout * 1000);
    for (;;) {
        while (auto reply = m_framer.next()) {
            if (m_framer.overflow()) break;
            const QString kind = reply->value("kind").toString();
            if (reply->value("id").toString() == requestId && (kind == wantKind || kind == QLatin1String("error"))) {
                if (kind == QLatin1String("error")) {
                    QString msg = reply->value("data").toObject().value("message").toString();
                    throw ApiError(msg.isEmpty() ? QStringLiteral("error") : msg);
                }
                return *reply;
            }
        }
        const qint64 left = limit - timer.elapsed();
        if (left <= 0) break;
        if (m_sock->state() != QLocalSocket::ConnectedState) throw ApiError(QStringLiteral("backend does not respond"));
        if (m_sock->bytesToWrite() > 0) m_sock->waitForBytesWritten(static_cast<int>(left));
        if (!m_sock->waitForReadyRead(static_cast<int>(std::min<qint64>(left, 100)))) continue;
        m_framer.feed(m_sock->readAll());
    }
    throw ApiError(QStringLiteral("timed out waiting for the backend"));
}

QJsonObject UniAudioClient::command(const QString& name, const QJsonObject& data) {
    const QString id = QUuid::createUuid().toString(QUuid::Id128);
    const QJsonObject reply = request(protocol::command(name, data, id), "ack");
    const QJsonObject body = reply.value("data").toObject();
    if (!body.value("ok").toBool(true)) {
        const QString m = body.value("message").toString();
        throw ApiError(m.isEmpty() ? name + QStringLiteral(" failed") : m);
    }
    return body;
}

QJsonObject UniAudioClient::state() {
    const QString id = QUuid::createUuid().toString(QUuid::Id128);
    return request(protocol::command("request_state", {}, id), "state").value("data").toObject();
}

QJsonObject UniAudioClient::openPaths(const QStringList& paths) {
    QJsonArray a;
    for (const QString& p : paths) a.append(p);
    return command("open_paths", {{"paths", a}});
}

}  // namespace uni
