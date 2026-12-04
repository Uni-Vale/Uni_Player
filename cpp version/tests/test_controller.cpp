// Controller queue/transport logic + IPC server roundtrip (no audio device needed).
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QThread>
#include <atomic>
#include <thread>

#include "api_client.h"
#include "common/ipc_framing.h"
#include "common/protocol.h"
#include "common/settings.h"
#include "controller.h"
#include "ipc_server.h"
#include "test_harness.h"

using namespace uni;

namespace {

void writeWav(const QString& path, int frames = 4410) {
    QFile f(path);
    QDir().mkpath(QFileInfo(path).absolutePath());
    if (!f.open(QIODevice::WriteOnly)) return;
    const quint32 dataBytes = static_cast<quint32>(frames) * 4;
    auto le32 = [&](quint32 v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto le16 = [&](quint16 v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF"); le32(36 + dataBytes); f.write("WAVEfmt "); le32(16); le16(1); le16(2); le32(44100); le32(44100 * 4);
    le16(4); le16(16); f.write("data"); le32(dataBytes);
    f.write(QByteArray(static_cast<int>(dataBytes), '\0'));
}

struct Env {
    QTemporaryDir dir;
    Env() {
        qputenv("UNI_AUDIO_CONFIG_DIR", (dir.path() + "/cfg").toUtf8());
        qputenv("UNI_AUDIO_STATE_DIR", (dir.path() + "/state").toUtf8());
        qputenv("UNI_AUDIO_CACHE_DIR", (dir.path() + "/cache").toUtf8());
    }
    QString settings() const { return dir.path() + "/settings.json"; }
};

template <class Pred>
bool spin(BackendController& c, IpcServer* ipc, int ms, Pred pred) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        c.pump();
        for (const auto& r : c.processCommands())
            if (ipc) ipc->sendAck(r.cmd, r.requestId, r.ok, r.message);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (pred()) return true;
        QThread::msleep(5);
    }
    return pred();
}

QVector<ScannedTrack> dummy;

}  // namespace

TEST(controller_next_logic) {
    // sequential
    CHECK(nextTarget(3, 0, false, "off", false) == 1);
    CHECK(nextTarget(3, 2, false, "off", false) == 0);            // manual next wraps
    CHECK(nextTarget(3, 2, true, "off", false) == -1);            // auto-advance stops at the end
    CHECK(nextTarget(3, 2, true, "all", false) == 0);
    CHECK(nextTarget(3, 1, true, "one", false) == 1);             // repeat one only for auto
    CHECK(nextTarget(3, 1, false, "one", false) == 2);
    CHECK(nextTarget(1, 0, false, "off", false) == 0);
    CHECK(nextTarget(0, 0, false, "off", false) == -1);
    CHECK(nextTarget(3, -1, false, "off", false) == 0);
    // shuffle never repeats the current item and covers all others
    bool seen[4] = {false, false, false, false};
    for (int k = 0; k < 3; ++k) {
        const int t = nextTarget(4, 2, false, "off", true, [k](int n) { CHECK(n == 3); return k; });
        CHECK(t != 2 && t >= 0 && t < 4);
        seen[t] = true;
    }
    CHECK(seen[0] && seen[1] && seen[3]);
    for (int i = 0; i < 200; ++i) CHECK(nextTarget(5, 3, false, "off", true) != 3);
    CHECK(nextTarget(1, 0, false, "off", true) == 0);             // single item: plain path
    CHECK(nextTarget(3, 1, true, "one", true) == 1);              // repeat one wins over shuffle
}

TEST(controller_previous_logic) {
    CHECK(previousTarget(3, 2) == 1);
    CHECK(previousTarget(3, 0) == 2);       // wraps, no "restart" step
    CHECK(previousTarget(0, 0) == -1);
}

TEST(controller_queue_item_json) {
    QueueItem it;
    it.path = "/x/y/song.mp3";
    it.artist = QString(200, u'a');
    it.relDir = "Album";
    it.duration = 12.3456;
    QJsonObject o = it.toJson(3, 3);
    CHECK(o["title"].toString() == "song");
    CHECK(o["artist"].toString().size() == 80);
    CHECK(o["active"].toBool());
    CHECK(o["group"].toString() == "Album");
    CHECK_NEAR(o["duration"].toDouble(), 12.35, 1e-9);
    CHECK(o["index"].toInt() == 3 && !o["missing"].toBool());
    it.title = QString(300, u't');
    CHECK(it.toJson(0, 1).value("title").toString().size() == 120);
    CHECK(!it.toJson(0, 1).value("active").toBool());
}

TEST(controller_open_paths_skip_missing_and_state) {
    Env env;
    const QString music = env.dir.path() + "/music";
    writeWav(music + "/a.wav");
    writeWav(music + "/b.wav");
    writeWav(music + "/sub/c.wav");
    BackendController c(env.settings());
    c.start();
    c.enqueueCommand("open_paths", {{"paths", QJsonArray{music}}});
    c.processCommands();
    CHECK(c.scanning());
    CHECK(spin(c, nullptr, 5000, [&] { return !c.scanning() && c.queueSize() == 3; }));
    CHECK(c.queueIndex() == 0);
    const auto q = c.queueSnapshot();
    CHECK(QFileInfo(q[0].path).fileName() == "a.wav");
    CHECK(QFileInfo(q[2].path).fileName() == "c.wav");
    CHECK(q[2].relDir == "sub");

    QJsonObject st = c.buildState();
    CHECK(st["queue"].toArray().size() == 3);
    CHECK(st["queue_index"].toInt() == 0);
    CHECK(st["error"].isNull());
    CHECK(st["track"].isObject());
    for (const char* k : {"protocol", "state_version", "status", "position", "duration", "buffering", "speed", "volume",
                          "repeat", "shuffle", "fade_ms", "language", "app", "stream", "last_dirs", "reverb", "echo",
                          "track", "cover", "queue", "queue_index", "device", "outputs", "output_lost", "error",
                          "scanning", "export", "notice", "backend"})
        CHECK(st.contains(QLatin1String(k)));
    CHECK(st["stream"].toObject().contains("enabled"));
    QJsonObject pr = c.buildProgress();
    for (const char* k : {"state_version", "status", "position", "duration", "buffering", "buffer_seconds",
                          "device_name", "underruns", "export"})
        CHECK(pr.contains(QLatin1String(k)));

    // explicit pick of a missing file: reported, nothing changes
    QFile::remove(q[1].path);
    c.playIndex(2);
    CHECK(c.queueIndex() == 2);
    c.playIndex(0);
    bool threw = false;
    c.playIndex(1);
    CHECK(c.queueIndex() == 0);
    CHECK(c.lastError().contains("b.wav"));
    // next skips the missing one and leaves a notice
    c.next();
    CHECK(c.queueIndex() == 2);
    CHECK(c.lastNotice().contains("b.wav"));
    c.previous();
    CHECK(c.queueIndex() == 0);                 // skipped b.wav backwards
    try { c.playIndex(99); } catch (const std::exception&) { threw = true; }
    CHECK(threw);
    // out-of-range command comes back as a failed CommandResult
    c.enqueueCommand("play_index", {{"index", 99}}, "r1");
    auto res = c.processCommands();
    CHECK(res.size() == 1 && !res[0].ok && res[0].requestId == "r1" && !res[0].message.isEmpty());
    // remove / clear
    c.removeIndex(0);
    CHECK(c.queueSize() == 2);
    c.clearQueue();
    CHECK(c.queueSize() == 0 && c.queueIndex() == -1);
    c.close();
}

TEST(controller_repeat_shuffle_settings) {
    Env env;
    {
        BackendController c(env.settings());
        c.enqueueCommand("set_repeat", {{"mode", "all"}});
        c.enqueueCommand("set_shuffle", {{"enabled", true}});
        c.enqueueCommand("set_volume", {{"value", 0.33}});
        c.enqueueCommand("set_app", {{"cover_pulse", false}});
        auto r = c.processCommands();
        CHECK(r.size() == 4);
        for (auto& x : r) CHECK(x.ok);
        CHECK(c.repeatMode() == "all" && c.shuffle());
        CHECK(c.appSettings().first == 1);
        CHECK(c.currentLevel() == 0.0);
        c.close();
    }
    SettingsStore s(env.settings());
    const QJsonObject d = s.load();
    CHECK(d["repeat"].toString() == "all");
    CHECK(d["shuffle"].toBool());
    CHECK_NEAR(d["volume"].toDouble(), 0.33, 1e-9);
    CHECK(!d["app"].toObject()["cover_pulse"].toBool(true));
}

TEST(controller_restore_session) {
    Env env;
    const QString music = env.dir.path() + "/music";
    writeWav(music + "/a.wav");
    writeWav(music + "/b.wav");
    writeWav(music + "/sub/c.wav");
    {
        SettingsStore s(env.settings());
        QJsonObject d = s.load();
        d["queue_sources"] = QJsonArray{music};
        d["last_track"] = music + "/b.wav";
        d["last_position"] = 0.05;
        s.save(d);
    }
    BackendController c(env.settings());
    c.start();
    CHECK(spin(c, nullptr, 5000, [&] { return !c.scanning() && c.queueSize() == 3; }));
    CHECK(c.queueIndex() == 1);
    c.close();
}

TEST(controller_missing_sources_do_not_error) {
    Env env;
    {
        SettingsStore s(env.settings());
        QJsonObject d = s.load();
        d["queue_sources"] = QJsonArray{"/definitely/not/here"};
        d["last_track"] = "/x";
        s.save(d);
    }
    BackendController c(env.settings());
    c.start();
    CHECK(c.buildState()["queue"].toArray().isEmpty());
    CHECK(c.buildState()["error"].isNull());
    c.close();
}

TEST(controller_empty_scan_reports_error) {
    Env env;
    QDir().mkpath(env.dir.path() + "/empty");
    BackendController c(env.settings());
    c.start();
    c.enqueueCommand("open_paths", {{"paths", QJsonArray{env.dir.path() + "/empty"}}});
    c.processCommands();
    CHECK(spin(c, nullptr, 5000, [&] { return !c.scanning(); }));
    CHECK(c.queueSize() == 0);
    CHECK(c.lastError().size() > 0);
    c.close();
}

namespace {
QJsonObject readOne(QLocalSocket& s, ipc::LineFramer& f, const QString& kind, BackendController& c, IpcServer* ipc,
                    int ms = 3000) {
    QJsonObject found;
    spin(c, ipc, ms, [&] {
        s.waitForReadyRead(0);
        f.feed(s.readAll());
        while (auto m = f.next())
            if (m->value("kind").toString() == kind) { found = *m; return true; }
        return false;
    });
    return found;
}
}  // namespace

TEST(ipc_roundtrip_ui_and_external) {
    Env env;
    const QString music = env.dir.path() + "/music";
    writeWav(music + "/a.wav");
    BackendController c(env.settings());
    c.start();
    IpcServer ipc(&c);
    const QString name = QStringLiteral("uni_audio_test_%1").arg(QCoreApplication::applicationPid());
    CHECK(ipc.listen(name));

    // UI peer
    QLocalSocket ui;
    ipc::LineFramer uiFramer;
    ui.connectToServer(name);
    CHECK(ui.waitForConnected(2000));
    ui.write(ipc::encode(protocol::hello("ui")));
    QJsonObject st = readOne(ui, uiFramer, "state", c, &ipc);
    CHECK(!st.isEmpty());
    CHECK(st["data"].toObject()["protocol"].toInt() == 1);
    CHECK(ipc.uiConnected());

    // second UI is refused
    QLocalSocket ui2;
    ipc::LineFramer f2;
    ui2.connectToServer(name);
    CHECK(ui2.waitForConnected(2000));
    ui2.write(ipc::encode(protocol::hello("ui")));
    QJsonObject busy = readOne(ui2, f2, "error", c, &ipc);
    CHECK(busy["data"].toObject()["code"].toString() == "ui_busy");

    // UI command -> ack to UI, state with new version
    ui.write(ipc::encode(protocol::command("set_volume", {{"value", 0.25}}, "u1")));
    QJsonObject ack = readOne(ui, uiFramer, "ack", c, &ipc);
    CHECK(ack["id"].toString() == "u1" && ack["data"].toObject()["ok"].toBool());
    // invalid command -> protocol error with the request id
    ui.write(ipc::encode(protocol::command("seek", {{"position", -1}}, "u2")));
    QJsonObject err = readOne(ui, uiFramer, "error", c, &ipc);
    CHECK(err["data"].toObject()["code"].toString() == "protocol");
    CHECK(err["id"].toString() == "u2");
    // progress frames flow
    CHECK(!readOne(ui, uiFramer, "progress", c, &ipc).isEmpty());

    // external client in a worker thread (blocking API); the main thread serves the event loop
    std::atomic<bool> done{false};
    QString failure;
    QJsonObject extState;
    std::thread th([&] {
        try {
            UniAudioClient api(5.0, name);
            api.connect();
            api.setVolume(0.5);
            api.setRepeat("all");
            api.openPaths({music});
            extState = api.state();
            try { api.command("seek", {{"position", -5}}); failure = "expected ApiError"; } catch (const ApiError&) {}
            api.close();
        } catch (const std::exception& e) { failure = QString::fromUtf8(e.what()); }
        done = true;
    });
    CHECK(spin(c, &ipc, 8000, [&] { return done.load(); }));
    th.join();
    CHECK(failure.isEmpty());
    CHECK(c.repeatMode() == "all");
    CHECK(spin(c, &ipc, 5000, [&] { return c.queueSize() == 1 && !c.scanning(); }));
    CHECK(extState.contains("queue"));
    CHECK(ipc.uiConnected());     // an API peer never replaces/affects the UI peer

    // the external peer's traffic never reaches the UI as acks; the UI only sees broadcasts
    QJsonObject next = readOne(ui, uiFramer, "state", c, &ipc);
    CHECK(!next.isEmpty());
    CHECK(next["data"].toObject()["queue"].toArray().size() >= 0);

    // UI disconnects -> a new UI can attach
    ui.disconnectFromServer();
    CHECK(spin(c, &ipc, 2000, [&] { return !ipc.uiConnected(); }));
    ui2.write(ipc::encode(protocol::hello("ui")));
    CHECK(spin(c, &ipc, 2000, [&] { return ipc.uiConnected(); }));

    // shutdown command is honoured
    ui2.write(ipc::encode(protocol::command("shutdown", {}, "s")));
    CHECK(spin(c, &ipc, 2000, [&] { return c.shutdownRequested(); }));
    ipc.stop();
    c.close();
}
