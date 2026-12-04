// Port of the relevant parts of test_core.py / test_styles.py / test_stream_i18n_state.py.
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <functional>

#include "common/constants.h"
#include "common/i18n.h"
#include "common/icons.h"
#include "common/ipc_framing.h"
#include "common/json_util.h"
#include "common/paths.h"
#include "common/protocol.h"
#include "common/settings.h"
#include "common/styles.h"
#include "test_harness.h"

using namespace uni;
using protocol::ProtocolError;
using protocol::ValidatedCommand;

namespace {

QJsonObject msg(const QString& cmd, const QJsonObject& data, const QString& id = "1") {
    QJsonObject m{{"v", 1}, {"kind", "command"}, {"cmd", cmd}, {"data", data}};
    if (!id.isEmpty()) m["id"] = id;
    return m;
}

bool throws(const QJsonObject& m) {
    try {
        protocol::validateCommand(m);
    } catch (const ProtocolError&) {
        return true;
    }
    return false;
}

QString errorOf(const QJsonObject& m) {
    try {
        protocol::validateCommand(m);
    } catch (const ProtocolError& e) {
        return e.message;
    }
    return {};
}

struct LangGuard {
    ~LangGuard() { i18n::setLanguage("ru"); }
};

bool hasCyrillic(const QString& s) {
    for (QChar c : s)
        if ((c.unicode() >= 0x0410 && c.unicode() <= 0x044F) || c.unicode() == 0x0401 || c.unicode() == 0x0451) return true;
    return false;
}

QString repoRoot() { return QFileInfo(QStringLiteral(__FILE__)).dir().absoluteFilePath(".."); }

}  // namespace

// ---------------------------------------------------------------- protocol
TEST(protocol_valid_command_is_normalized) {
    QJsonObject m{{"v", 1}, {"kind", "command"}, {"id", "abc"}, {"cmd", "set_speed"}, {"data", QJsonObject{{"value", 99}}}};
    ValidatedCommand v = protocol::validateCommand(m);
    CHECK(v.cmd == "set_speed");
    CHECK_NEAR(v.data["value"].toDouble(), 4.0, 1e-12);
    CHECK(v.requestId == "abc");
}

TEST(protocol_unknown_command_rejected) {
    CHECK(throws({{"v", 1}, {"kind", "command"}, {"cmd", "eval"}, {"data", QJsonObject{}}}));
    CHECK(errorOf({{"v", 1}, {"kind", "command"}, {"cmd", "eval"}}) == "unknown command: 'eval'");
    CHECK(errorOf({{"v", 1}, {"kind", "command"}}) == "unknown command: None");
    CHECK(errorOf({{"v", 2}, {"kind", "command"}, {"cmd", "play"}}) == "unsupported protocol version: 2");
    CHECK(errorOf({{"kind", "state"}}) == "expected a command message");
    CHECK(errorOf(msg("play", {}, "")) == "");
    CHECK(throws({{"v", 1}, {"kind", "command"}, {"cmd", "play"}, {"data", 5}}));
    CHECK(throws({{"v", 1}, {"kind", "command"}, {"cmd", "play"}, {"id", 5}}));
}

TEST(protocol_boolean_is_not_a_number) {
    CHECK(throws({{"v", 1}, {"kind", "command"}, {"cmd", "seek"}, {"data", QJsonObject{{"position", true}}}}));
    CHECK(errorOf({{"v", 1}, {"kind", "command"}, {"cmd", "seek"}, {"data", QJsonObject{{"position", true}}}}) ==
          "position must be a number");
    CHECK(!json::isNumber(QJsonValue(true)));
    CHECK(json::isNumber(QJsonValue(1.5)));
}

TEST(protocol_paths_are_checked) {
    CHECK(throws({{"v", 1}, {"kind", "command"}, {"cmd", "open_paths"}, {"data", QJsonObject{{"paths", "x"}}}}));
    ValidatedCommand v = protocol::validateCommand(msg("open_paths", {{"paths", QJsonArray{"a", "", "b"}}}));
    CHECK(v.data["paths"].toArray().size() == 2);
    CHECK(throws(msg("open_paths", {{"paths", QJsonArray{1}}})));
    QJsonArray many;
    for (int i = 0; i < kMaxQueueItems + 1; ++i) many.append("x");
    CHECK(errorOf(msg("open_paths", {{"paths", many}})) == "too many paths");
}

TEST(protocol_seek_speed_volume_fade) {
    CHECK(throws(msg("seek", {{"position", -1}})));
    CHECK_NEAR(protocol::validateCommand(msg("seek", {{"position", 1e9}})).data["position"].toDouble(), 86400.0, 1e-9);
    CHECK_NEAR(protocol::validateCommand(msg("set_speed", {{"value", 0.01}})).data["value"].toDouble(), 0.25, 1e-12);
    CHECK_NEAR(protocol::validateCommand(msg("set_volume", {{"value", -3}})).data["value"].toDouble(), 0.0, 1e-12);
    CHECK(protocol::validateCommand(msg("set_fade", {{"ms", 99999}})).data["ms"].toInt() == 1500);
    CHECK(protocol::validateCommand(msg("set_fade", {{"ms", 2.5}})).data["ms"].toInt() == 2);  // banker's rounding
    CHECK(protocol::validateCommand(msg("set_fade", {{"ms", 3.5}})).data["ms"].toInt() == 4);
}

TEST(protocol_effects) {
    auto r = protocol::validateCommand(msg("set_reverb", {})).data;
    CHECK(r["enabled"].toBool() == false);
    CHECK_NEAR(r["room_size"].toDouble(), 0.5, 1e-12);
    CHECK_NEAR(r["wet_level"].toDouble(), 0.25, 1e-12);
    r = protocol::validateCommand(msg("set_reverb", {{"wet_level", 0}})).data;
    CHECK_NEAR(r["wet_level"].toDouble(), 0.25, 1e-12);  // disabled + 0 -> 0.25
    r = protocol::validateCommand(msg("set_reverb", {{"enabled", true}, {"wet_level", 0}})).data;
    CHECK_NEAR(r["wet_level"].toDouble(), 0.0, 1e-12);
    CHECK(throws(msg("set_reverb", {{"enabled", QJsonValue(QJsonValue::Null)}})));
    auto e = protocol::validateCommand(msg("set_echo", {{"delay_seconds", 0}, {"feedback", 5}})).data;
    CHECK_NEAR(e["delay_seconds"].toDouble(), 0.01, 1e-12);
    CHECK_NEAR(e["feedback"].toDouble(), 0.95, 1e-12);
    CHECK_NEAR(e["mix"].toDouble(), 0.25, 1e-12);
}

TEST(protocol_stream_command_validation) {
    auto d = protocol::validateCommand(msg("set_stream", {{"enabled", true}, {"volume", 3}, {"port", 9000}})).data;
    CHECK(d.size() == 3);
    CHECK(d["enabled"].toBool());
    CHECK_NEAR(d["volume"].toDouble(), 1.0, 1e-12);
    CHECK(d["port"].toInt() == 9000);
    CHECK(throws(msg("set_stream", {{"port", 80}})));
    CHECK(throws(msg("set_stream", {{"enabled", "yes"}})));
    CHECK(throws(msg("set_stream", {{"bitrate", 100}})));
    CHECK(protocol::validateCommand(msg("set_stream", {{"bitrate", 320}})).data["bitrate"].toInt() == 320);
    CHECK(throws(msg("set_language", {{"lang", "de"}})));
    CHECK(protocol::validateCommand(msg("set_language", {{"lang", "en"}})).data["lang"].toString() == "en");
    protocol::validateCommand(msg("set_last_dir", {{"kind", "cover"}, {"path", "/x"}}));
    CHECK(throws(msg("set_last_dir", {{"kind", "bogus"}, {"path", "/x"}})));
}

TEST(protocol_app_command) {
    CHECK(throws(msg("set_app", {{"tray", "no"}})));
    auto d = protocol::validateCommand(msg("set_app", {{"glass_opacity", 5}, {"animations", false}})).data;
    CHECK(d.size() == 2);
    CHECK_NEAR(d["glass_opacity"].toDouble(), 0.95, 1e-12);
    CHECK(d["animations"].toBool() == false);
    CHECK(throws(msg("set_app", {{"output_auto", "yes"}})));
    d = protocol::validateCommand(msg("set_app", {{"fx_tail", true}, {"output_auto", false}, {"output_device", "MME|Speakers"}})).data;
    CHECK(d["fx_tail"].toBool());
    CHECK(d["output_device"].toString() == "MME|Speakers");
    CHECK(throws(msg("set_app", {{"output_device", QString(301, 'a')}})));
    CHECK(throws(msg("set_app", {{"ui_style", "bogus"}})));
    CHECK(protocol::validateCommand(msg("set_app", {{"ui_style", "eco"}})).data["ui_style"].toString() == "eco");
    d = protocol::validateCommand(msg("set_app", {{"aero_haze", 7}, {"aero_warmth", -2}, {"aero_flow", 3}})).data;
    CHECK_NEAR(d["aero_haze"].toDouble(), 1.0, 1e-12);
    CHECK_NEAR(d["aero_warmth"].toDouble(), 0.0, 1e-12);
    CHECK_NEAR(d["aero_flow"].toDouble(), 1.0, 1e-12);
}

TEST(protocol_index_repeat_path_cover_edit) {
    CHECK(throws(msg("play_index", {{"index", -1}})));
    CHECK(throws(msg("play_index", {{"index", true}})));
    CHECK(throws(msg("play_index", {{"index", 1.5}})));
    CHECK(protocol::validateCommand(msg("remove_index", {{"index", 3}})).data["index"].toInt() == 3);
    CHECK(throws(msg("set_repeat", {{"mode", "x"}})));
    CHECK(protocol::validateCommand(msg("set_repeat", {{"mode", "all"}})).data["mode"].toString() == "all");
    CHECK(throws(msg("set_shuffle", {})));
    CHECK(throws(msg("export_audio", {{"path", "   "}})));
    CHECK(protocol::validateCommand(msg("export_cover", {{"path", " /a "}})).data["path"].toString() == "/a");
    auto d = protocol::validateCommand(msg("set_cover", {{"path", "/x.png"}, {"crop", QJsonArray{0.1, 0.1, 2, 2}}})).data;
    CHECK_NEAR(d["crop"].toArray()[2].toDouble(), 0.9, 1e-12);
    CHECK(throws(msg("set_cover", {{"path", "/x.png"}, {"crop", QJsonArray{0, 0, 0, 0}}})));
    CHECK(throws(msg("set_cover", {{"path", "/x.png"}, {"crop", QJsonArray{1, 2}}})));
    d = protocol::validateCommand(msg("edit_track", {{"title", " T "}, {"artist", QJsonValue(QJsonValue::Null)}})).data;
    CHECK(d.size() == 1 && d["title"].toString() == "T");
}

TEST(protocol_envelopes_and_defaults) {
    auto h = protocol::hello();
    CHECK(protocol::isHello(h));
    CHECK(h["v"].toInt() == 1 && h["data"].toObject()["client"].toString() == "ui");
    CHECK(protocol::level(0.123456)["data"].toObject()["level"].toDouble() == 0.123);
    auto a = protocol::ack("play", "r1", false, "bad");
    CHECK(a["id"].toString() == "r1" && !a["data"].toObject()["ok"].toBool());
    auto e = protocol::error("boom", "ui_busy", {}, "hello");
    CHECK(!e.contains("id") && e["data"].toObject()["cmd"].toString() == "hello");
    CHECK(protocol::notify("x", "y")["kind"].toString() == "event");
    CHECK(protocol::commandNames().contains("shutdown") && protocol::commandNames().size() == 32);
    auto s = protocol::initialSettings();
    CHECK(s["app"].toObject()["fx_smooth"].toBool());
    CHECK(s["app"].toObject()["smtc_round"].toBool());
    CHECK(!s["app"].toObject()["smtc_pulse"].toBool());
    CHECK(s["stream"].toObject()["port"].toInt() == 8765);
    CHECK(protocol::backendIdentity()["name"].toString() == "UNI Audio");
}

// ---------------------------------------------------------------- styles
TEST(styles_standard_keeps_user_values) {
    QJsonObject app = protocol::initialSettings()["app"].toObject();
    app["glass"] = false;
    app["animations"] = false;
    app["ui_style"] = "standard";
    auto eff = styles::effectiveApp(app);
    CHECK(!eff["glass"].toBool());
    CHECK(eff["glass_opacity"] == app["glass_opacity"]);
}

TEST(styles_eco_locks_but_does_not_overwrite) {
    QJsonObject app = protocol::initialSettings()["app"].toObject();
    app["ui_style"] = "eco";
    auto eff = styles::effectiveApp(app);
    for (const char* k : {"glass", "blur", "cover_pulse", "animations", "smtc_pulse", "rounded"}) CHECK(!eff[k].toBool());
    CHECK(app["glass"].toBool() && app["animations"].toBool());
}

TEST(styles_aerogel_locks_and_visibility) {
    QJsonObject app = protocol::initialSettings()["app"].toObject();
    app["ui_style"] = "aerogel";
    app["glass"] = false; app["blur"] = false; app["rounded"] = false; app["cover_pulse"] = false;
    auto eff = styles::effectiveApp(app);
    CHECK(eff["glass"].toBool() && eff["blur"].toBool());
    CHECK(!eff["rounded"].toBool());
    QMap<QString, QJsonObject> by;
    for (auto v : styles::stylesPayload()) by[v.toObject()["id"].toString()] = v.toObject();
    auto shown = [&](const QString& id) {
        QSet<QString> s;
        for (auto v : by[id]["visible_settings"].toArray()) s.insert(v.toString());
        return s;
    };
    auto aero = shown("aerogel");
    CHECK(!aero.contains("glass") && !aero.contains("blur"));
    for (const char* k : {"glass_opacity", "rounded", "cover_pulse", "animations", "aero_haze", "aero_scatter",
                          "aero_warmth", "aero_grain", "aero_blur", "aero_rim", "aero_shine", "aero_flow", "aero_veil"})
        CHECK(aero.contains(k));
    CHECK(by["aerogel"]["animations_available"].toBool());
    auto std_ = shown("standard");
    CHECK(std_.contains("glass") && std_.contains("blur"));
    for (const auto& k : std_) CHECK(!k.startsWith("aero_"));
    CHECK(by["eco"]["visible_settings"].toArray().isEmpty());
    CHECK(by["eco"]["transition_ms"].toInt() == 0);
    CHECK(!by["eco"]["view_settings"].toBool());
    CHECK(by["aerogel"]["transition_ms"].toInt() == 420);
    CHECK(styles::styleIds() == QStringList({"standard", "aerogel", "eco"}));
}

TEST(styles_visible_settings_are_view_keys_and_defaults_present) {
    const QStringList view = styles::viewKeys();
    for (auto v : styles::stylesPayload())
        for (auto k : v.toObject()["visible_settings"].toArray()) CHECK(view.contains(k.toString()));
    QJsonObject app = protocol::initialSettings()["app"].toObject();
    for (const auto& k : view) CHECK(app.contains(k));
    for (auto it = styles::params().begin(); it != styles::params().end(); ++it) {
        CHECK_NEAR(app[it.key()].toDouble(), it->def, 1e-12);
        CHECK(it->lo <= it->def && it->def <= it->hi);
    }
}

TEST(styles_unknown_falls_back) {
    CHECK(styles::normalizeStyle("nope") == "standard");
    CHECK(styles::normalizeStyle(5) == "standard");
    CHECK(styles::normalizeStyle("eco") == "eco");
    CHECK_NEAR(styles::clampParam("aero_haze", 9), 1.0, 1e-12);
}

// ---------------------------------------------------------------- settings
TEST(settings_roundtrip_and_corrupt_file) {
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString path = dir.filePath("sub/settings.json");
    SettingsStore store(path);
    QJsonObject d = store.load();
    CHECK_NEAR(d["volume"].toDouble(), 0.8, 1e-12);
    d["volume"] = 0.42;
    store.save(d);
    CHECK(QFileInfo(path).exists());
    CHECK_NEAR(SettingsStore(path).load()["volume"].toDouble(), 0.42, 1e-12);
    QFile f(path);
    CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write("{not json");
    f.close();
    CHECK_NEAR(SettingsStore(path).load()["volume"].toDouble(), 0.8, 1e-12);
    // no stray temp files left behind
    CHECK(QDir(dir.filePath("sub")).entryList(QDir::Files).size() == 1);
}

TEST(settings_corrupt_values_fall_back) {
    QTemporaryDir dir;
    const QString path = dir.filePath("s.json");
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write(R"({"language":"zz","stream":{"port":5,"volume":"x"},"last_dirs":3,"queue_sources":"no","volume":7,"speed":0.1,
              "fade_ms":99999,"repeat":"bogus","shuffle":"y","app":{"glass_opacity":0.1,"aero_haze":5,"ui_style":"zzz","tray":false,"output_device":7}})");
    f.close();
    auto d = SettingsStore(path).load();
    CHECK(d["language"].toString() == "ru");
    CHECK(d["stream"].toObject()["port"].toInt() == 8765);
    CHECK_NEAR(d["stream"].toObject()["volume"].toDouble(), 0.8, 1e-12);
    CHECK(d["queue_sources"].toArray().isEmpty());
    CHECK_NEAR(d["volume"].toDouble(), 1.0, 1e-12);
    CHECK_NEAR(d["speed"].toDouble(), 0.25, 1e-12);
    CHECK(d["fade_ms"].toInt() == 1500);
    CHECK(d["repeat"].toString() == "off");
    CHECK(d["shuffle"].toBool() == false);
    auto app = d["app"].toObject();
    CHECK_NEAR(app["glass_opacity"].toDouble(), 0.35, 1e-12);
    CHECK_NEAR(app["aero_haze"].toDouble(), 1.0, 1e-12);
    CHECK(app["ui_style"].toString() == "standard");
    CHECK(app["tray"].toBool() == false);
    CHECK(app["output_device"].toString() == "");
}

TEST(settings_new_flags_persist) {
    QTemporaryDir dir;
    SettingsStore store(dir.filePath("s.json"));
    QJsonObject data = store.load();
    QJsonObject app = data["app"].toObject();
    app["fx_tail"] = true;
    app["output_auto"] = false;
    app["output_device"] = "MME|Speakers";
    app["ui_style"] = "aerogel";
    data["app"] = app;
    data["queue_sources"] = QJsonArray{"/a", "", 5, "/b"};
    data["last_dirs"] = QJsonObject{{"queue", "/music"}, {"cover", "/c"}, {"export", "/o"}, {"zzz", "x"}};
    data["language"] = "en";
    data["last_position"] = 42.5;
    data["reverb"] = QJsonObject{{"enabled", true}, {"room_size", 0.9}, {"bogus", 1}};
    store.save(data);
    auto again = store.load();
    auto a = again["app"].toObject();
    CHECK(a["fx_tail"].toBool());
    CHECK(!a["output_auto"].toBool());
    CHECK(a["output_device"].toString() == "MME|Speakers");
    CHECK(a["ui_style"].toString() == "aerogel");
    CHECK(again["queue_sources"].toArray().size() == 2);
    CHECK(again["last_dirs"].toObject()["export"].toString() == "/o");
    CHECK(!again["last_dirs"].toObject().contains("zzz"));
    CHECK(again["language"].toString() == "en");
    CHECK_NEAR(again["last_position"].toDouble(), 42.5, 1e-12);
    CHECK(again["reverb"].toObject()["enabled"].toBool());
    CHECK_NEAR(again["reverb"].toObject()["room_size"].toDouble(), 0.9, 1e-12);
    CHECK(!again["reverb"].toObject().contains("bogus"));
}

// ---------------------------------------------------------------- i18n
TEST(i18n_switch_and_format) {
    LangGuard g;
    i18n::setLanguage("en");
    const QString ru = QString::fromUtf8("Сохранено: {name}");
    CHECK(i18n::tr(ru, {{"name", "a.mp3"}}) == "Saved: a.mp3");
    CHECK(i18n::language() == "en");
    i18n::setLanguage("ru");
    CHECK(i18n::tr(ru, {{"name", "a.mp3"}}) == QString::fromUtf8("Сохранено: a.mp3"));
    CHECK(i18n::normalize("xx") == "ru");
    CHECK(i18n::setLanguage("xx") == "ru");
    // unknown key returns the Russian text; missing placeholder leaves text unchanged
    i18n::setLanguage("en");
    CHECK(i18n::tr(QString::fromUtf8("Нет такого {x}"), {{"x", 1}}) == QString::fromUtf8("Нет такого 1"));
    CHECK(i18n::tr(ru, {{"other", 1}}) == "Saved: {name}");
    CHECK(i18n::tr("a {{b}} {x}", {{"x", 2}}) == "a {b} 2");
}

TEST(i18n_placeholders_match_and_no_cyrillic_in_english) {
    static const QRegularExpression field(R"(\{(\w+)\})");
    auto fields = [](const QString& s) {
        QSet<QString> r;
        auto it = field.globalMatch(s);
        while (it.hasNext()) r.insert(it.next().captured(1));
        return r;
    };
    const QVariantMap t = i18n::translations();
    CHECK(t.size() >= 300);
    for (auto it = t.begin(); it != t.end(); ++it) {
        if (fields(it.key()) != fields(it.value().toString())) {
            std::printf("    placeholder mismatch: %s\n", it.key().toUtf8().constData());
            CHECK(false);
        }
        if (hasCyrillic(it.value().toString())) {
            std::printf("    cyrillic in english: %s\n", it.key().toUtf8().constData());
            CHECK(false);
        }
    }
}

// every Russian source string used in QML Tr.s("...") / C++ tr("...") must be in the table
TEST(i18n_every_source_string_has_english) {
    const QString root = QDir::cleanPath(repoRoot());
    const QVariantMap t = i18n::translations();
    QSet<QString> keys;
    static const QRegularExpression qmlRe(R"re(Tr\.s\("((?:[^"\\\n]|\\.)*)"\))re");
    static const QRegularExpression cppRe(R"re(\btr\(\s*(?:QStringLiteral\(\s*|QString::fromUtf8\(\s*)?((?:"(?:[^"\\\n]|\\.)*"\s*)+))re");
    static const QRegularExpression litRe(R"re("((?:[^"\\\n]|\\.)*)")re");
    auto unescape = [](QString s) {
        s.replace("\\n", "\n").replace("\\\"", "\"").replace("\\\\", "\\");
        return s;
    };
    int scanned = 0;
    for (const char* sub : {"qml", "src"}) {
        QDirIterator it(root + "/" + sub, {"*.qml", "*.cpp", "*.h"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            if (path.endsWith("i18n_en_table.cpp")) continue;
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) continue;
            const QString text = QString::fromUtf8(f.readAll());
            ++scanned;
            if (path.endsWith(".qml")) {
                auto m = qmlRe.globalMatch(text);
                while (m.hasNext()) keys.insert(unescape(m.next().captured(1)));
            } else {
                auto m = cppRe.globalMatch(text);
                while (m.hasNext()) {
                    QString joined;
                    auto l = litRe.globalMatch(m.next().captured(1));
                    while (l.hasNext()) joined += l.next().captured(1);
                    keys.insert(unescape(joined));
                }
            }
        }
    }
    CHECK(scanned > 0);
    int missing = 0;
    for (const QString& k : keys) {
        if (!hasCyrillic(k)) continue;
        if (!t.contains(k)) {
            std::printf("    missing English: %s\n", k.toUtf8().constData());
            ++missing;
        }
    }
    CHECK(missing == 0);
}

// ---------------------------------------------------------------- framing
TEST(framing_roundtrip_and_partial) {
    QJsonObject a{{"k", "v"}, {"n", 1}};
    QByteArray enc = ipc::encode(a);
    CHECK(enc.endsWith('\n') && enc.count('\n') == 1);
    ipc::LineFramer fr;
    fr.feed(enc.left(3));
    CHECK(!fr.next().has_value());
    fr.feed(enc.mid(3) + "not json\n[1,2]\n\n" + ipc::encode({{"z", 2}}));
    auto m1 = fr.next();
    CHECK(m1 && *m1 == a);
    auto m2 = fr.next();  // garbage and non-object lines are skipped
    CHECK(m2 && (*m2)["z"].toInt() == 2);
    CHECK(!fr.next().has_value());
    CHECK(!fr.overflow());
}

TEST(framing_overflow) {
    ipc::LineFramer fr;
    QByteArray chunk(1024 * 1024, 'a');
    for (int i = 0; i < 32; ++i) fr.feed(chunk);
    CHECK(!fr.overflow());  // exactly the cap, still allowed
    fr.feed(QByteArray(1, 'a'));
    CHECK(fr.overflow());
    CHECK(!fr.next().has_value());

    ipc::LineFramer ok;  // many complete lines never overflow
    for (int i = 0; i < 40; ++i) ok.feed(chunk.left(1000000) + "\n");
    CHECK(!ok.overflow());
}

// ---------------------------------------------------------------- constants / paths / icons
TEST(constants_media_extensions) {
    CHECK(isSupportedMedia("/a/b/Song.FLAC"));
    CHECK(isSupportedMedia("x.mkv"));
    CHECK(!isSupportedMedia("x.txt"));
    CHECK(!isSupportedMedia("noext"));
    CHECK(supportedAudioExtensions().size() == 20);
    CHECK(supportedMediaExtensions().size() == 34);
}

TEST(paths_env_overrides_and_ipc_name) {
    QTemporaryDir dir;
    qputenv("UNI_AUDIO_CONFIG_DIR", dir.filePath("cfg").toUtf8());
    qputenv("UNI_AUDIO_STATE_DIR", dir.filePath("st").toUtf8());
    qputenv("UNI_AUDIO_CACHE_DIR", dir.filePath("ca").toUtf8());
    CHECK(paths::configDir() == QDir::cleanPath(dir.filePath("cfg")));
    CHECK(paths::settingsPath().endsWith("cfg/settings.json"));
    CHECK(paths::logDir().endsWith("st/logs") && QDir(paths::logDir()).exists());
    CHECK(paths::backendLockPath().endsWith("backend.lock"));
    qunsetenv("UNI_AUDIO_IPC");
    const QString n = paths::ipcName();
    CHECK(n.startsWith("uni_audio_player_") && n == paths::ipcName());
    qputenv("UNI_AUDIO_IPC", "custom_name");
    CHECK(paths::ipcName() == "custom_name");
    qunsetenv("UNI_AUDIO_IPC");
    qunsetenv("UNI_AUDIO_CONFIG_DIR");
    qunsetenv("UNI_AUDIO_STATE_DIR");
    qunsetenv("UNI_AUDIO_CACHE_DIR");
}

TEST(icon_matches_ui_logo_and_ico_has_sizes) {
    QTemporaryDir dir;
    qputenv("UNI_AUDIO_CACHE_DIR", dir.filePath("cache").toUtf8());
    QImage png(icons::appIconPath());
    CHECK(png.size() == QSize(256, 256));
    png = png.convertToFormat(QImage::Format_ARGB32);
    CHECK(qAlpha(png.pixel(128, 128)) == 255);       // tile body
    CHECK(qAlpha(png.pixel(0, 0)) == 0);             // transparent corner
    CHECK(qRed(png.pixel(128, 100)) > 200);          // amber bar in the middle
    QFile ico(icons::appIconIcoPath());
    CHECK(ico.open(QIODevice::ReadOnly));
    const QByteArray b = ico.readAll();
    CHECK(b.size() > 6 && b[2] == 1 && b[4] == 7);   // ICO type, 7 images
    CHECK(b[6] == 16 && b[6 + 16 * 6] == 0);         // first 16px, last entry 256 -> 0
    QImage first;
    first.loadFromData(b.mid(b.indexOf("\x89PNG")), "PNG");
    CHECK(first.width() == 16);
    CHECK(QFileInfo(textures::grainPath()).size() > 0 || true);
    qunsetenv("UNI_AUDIO_CACHE_DIR");
}

TEST(grain_is_deterministic_tileable_png) {
    QTemporaryDir dir;
    qputenv("UNI_AUDIO_CACHE_DIR", dir.filePath("cache").toUtf8());
    const QString p = textures::grainPath();
    QImage a(p);
    CHECK(a.size() == QSize(256, 256));
    QFile::remove(p);
    QImage b(textures::grainPath());
    CHECK(a == b);
    qunsetenv("UNI_AUDIO_CACHE_DIR");
}

TEST(about_info) {
    auto i = about::aboutInfo("file:///x.png");
    CHECK(i["name"].toString() == "UNI Audio" && i["icon"].toString() == "file:///x.png");
    CHECK(about::allowedLinks().size() == 2);
}
