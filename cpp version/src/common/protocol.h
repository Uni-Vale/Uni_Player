// JSON protocol shared by backend and UI (port of uni_audio/protocol.py).
// Envelope: {"v":1,"kind":"command|hello|state|progress|level|ack|error|event","id":..,"cmd":..,"data":{..},"ts":sec}
#pragma once
#include <QJsonObject>
#include <QString>
#include <stdexcept>

namespace uni::protocol {

class ProtocolError : public std::runtime_error {
public:
    explicit ProtocolError(const QString& m) : std::runtime_error(m.toUtf8().constData()), message(m) {}
    QString message;
};

QJsonObject hello(const QString& client = "ui");
QJsonObject command(const QString& cmd, const QJsonObject& data = {}, const QString& requestId = {});
QJsonObject state(const QJsonObject& snapshot, const QString& requestId = {});
QJsonObject progress(const QJsonObject& data);
QJsonObject level(double value);                       // rounded to 3 decimals
QJsonObject ack(const QString& cmd, const QString& requestId, bool ok = true, const QString& message = {});
QJsonObject error(const QString& message, const QString& code = "error",
                  const QString& requestId = {}, const QString& cmd = {});
QJsonObject notify(const QString& event, const QString& message);   // kind "event"

struct ValidatedCommand {
    QString cmd;
    QJsonObject data;       // normalised
    QString requestId;      // empty when absent
};
// Throws ProtocolError (message text identical to the Python version).
ValidatedCommand validateCommand(const QJsonObject& message);
bool isHello(const QJsonObject& message);
QStringList commandNames();

// Defaults of a fresh settings.json / initial snapshot (port of initial_settings()).
QJsonObject initialSettings();
QJsonObject backendIdentity();                          // {"name":"UNI Audio","protocol":1}

}  // namespace uni::protocol
