// Blocking client for a running backend (port of uni_audio/api.py).  External-API peer: invisible to the player,
// only receives answers to its own requests.  Usable from any thread; needs no running event loop.
#pragma once
#include <QJsonObject>
#include <QJsonArray>
#include <QLocalSocket>
#include <memory>
#include <stdexcept>

#include "common/ipc_framing.h"

namespace uni {

class ApiError : public std::runtime_error {
public:
    explicit ApiError(const QString& m) : std::runtime_error(m.toUtf8().constData()) {}
};

class UniAudioClient {
public:
    explicit UniAudioClient(double timeoutSeconds = 3.0, const QString& ipcName = {});
    ~UniAudioClient();
    UniAudioClient& connect();            // throws ApiError
    void close();
    bool connected() const;

    QJsonObject command(const QString& name, const QJsonObject& data = {});   // returns the ack data; throws ApiError
    QJsonObject state();

    QJsonObject play() { return command("play"); }
    QJsonObject pause() { return command("pause"); }
    QJsonObject toggle() { return command("toggle"); }
    QJsonObject stop() { return command("stop"); }
    QJsonObject next() { return command("next"); }
    QJsonObject previous() { return command("previous"); }
    QJsonObject seek(double seconds) { return command("seek", {{"position", seconds}}); }
    QJsonObject setVolume(double v) { return command("set_volume", {{"value", v}}); }
    QJsonObject setSpeed(double v) { return command("set_speed", {{"value", v}}); }
    QJsonObject setRepeat(const QString& mode) { return command("set_repeat", {{"mode", mode}}); }
    QJsonObject setShuffle(bool on) { return command("set_shuffle", {{"enabled", on}}); }
    QJsonObject openPaths(const QStringList& paths);
    QJsonObject playIndex(int index) { return command("play_index", {{"index", index}}); }

private:
    QJsonObject request(const QJsonObject& message, const QString& wantKind);
    double m_timeout;
    QString m_name;
    std::unique_ptr<QLocalSocket> m_sock;
    ipc::LineFramer m_framer;
};

}  // namespace uni
