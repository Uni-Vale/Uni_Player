#include "common/protocol.h"

#include <QJsonArray>
#include <chrono>
#include <cmath>
#include <functional>

#include "common/constants.h"
#include "common/json_util.h"
#include "common/styles.h"

namespace uni::protocol {

namespace {

using json::clamp;

double nowSeconds() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count() / 1e6;
}

QJsonObject envelope(const QString& kind, const QString& requestId, const QJsonObject& extra) {
    QJsonObject m;
    m["v"] = kProtocolVersion;
    m["kind"] = kind;
    m["ts"] = nowSeconds();
    if (!requestId.isEmpty()) m["id"] = requestId;
    for (auto it = extra.begin(); it != extra.end(); ++it) m[it.key()] = it.value();
    return m;
}

// ---- Python repr() of a JSON value (for "unsupported protocol version: ..." / "unknown command: ...") ----
QString pyRepr(const QJsonValue& v) {
    switch (v.type()) {
        case QJsonValue::Null:
        case QJsonValue::Undefined: return QStringLiteral("None");
        case QJsonValue::Bool: return v.toBool() ? QStringLiteral("True") : QStringLiteral("False");
        case QJsonValue::Double: {
            const double d = v.toDouble();
            if (json::isInteger(v)) return QString::number(static_cast<qint64>(d));
            return QString::number(d, 'g', QLocale::FloatingPointShortest);
        }
        case QJsonValue::String: {
            const QString s = v.toString();
            QChar quote = u'\'';
            if (s.contains(u'\'') && !s.contains(u'"')) quote = u'"';
            QString out(quote);
            for (const QChar c : s) {
                if (c == quote || c == u'\\') { out += u'\\'; out += c; }
                else if (c == u'\n') out += QStringLiteral("\\n");
                else if (c == u'\r') out += QStringLiteral("\\r");
                else if (c == u'\t') out += QStringLiteral("\\t");
                else out += c;
            }
            out += quote;
            return out;
        }
        case QJsonValue::Array: {
            QStringList parts;
            for (const auto& x : v.toArray()) parts << pyRepr(x);
            return QStringLiteral("[") + parts.join(QStringLiteral(", ")) + QStringLiteral("]");
        }
        case QJsonValue::Object: {
            QStringList parts;
            const QJsonObject o = v.toObject();
            for (auto it = o.begin(); it != o.end(); ++it)
                parts << pyRepr(it.key()) + QStringLiteral(": ") + pyRepr(it.value());
            return QStringLiteral("{") + parts.join(QStringLiteral(", ")) + QStringLiteral("}");
        }
    }
    return {};
}

// ---- validation helpers ----
double asNumber(const QJsonValue& v, const QString& name) {
    if (!v.isDouble()) throw ProtocolError(name + QStringLiteral(" must be a number"));
    const double d = v.toDouble();
    if (std::isnan(d)) throw ProtocolError(name + QStringLiteral(" must be finite"));
    return d;
}

bool asBool(const QJsonValue& v, const QString& name) {
    if (!v.isBool()) throw ProtocolError(name + QStringLiteral(" must be a boolean"));
    return v.toBool();
}

QString asStr(const QJsonValue& v, const QString& name, qsizetype maxLen = 4096) {
    if (!v.isString()) throw ProtocolError(name + QStringLiteral(" must be a string"));
    const QString s = v.toString();
    if (json::codePointLength(s) > maxLen) throw ProtocolError(name + QStringLiteral(" is too long"));
    return s;
}

QJsonArray asPaths(const QJsonValue& v) {
    if (!v.isArray()) throw ProtocolError(QStringLiteral("paths must be a list"));
    const QJsonArray in = v.toArray();
    if (in.size() > kMaxQueueItems) throw ProtocolError(QStringLiteral("too many paths"));
    QJsonArray out;
    for (const auto& raw : in) {
        const QString p = asStr(raw, QStringLiteral("path"), kMaxPathLength);
        if (!p.isEmpty()) out.append(p);
    }
    return out;
}

using Normalizer = std::function<QJsonObject(const QJsonObject&)>;

// data.get(key, default): the default applies only when the key is absent (an explicit null is NOT absent).
QJsonValue get(const QJsonObject& d, const char* key, const QJsonValue& def = QJsonValue(QJsonValue::Undefined)) {
    const QString k = QString::fromLatin1(key);
    return d.contains(k) ? d.value(k) : def;
}

QJsonObject nSeek(const QJsonObject& d) {
    const double pos = asNumber(get(d, "position"), "position");
    if (pos < 0) throw ProtocolError(QStringLiteral("position must not be negative"));
    return {{"position", std::min(pos, 24 * 3600.0)}};
}
QJsonObject nSpeed(const QJsonObject& d) {
    return {{"value", clamp(asNumber(get(d, "value"), "value"), kMinSpeed, kMaxSpeed)}};
}
QJsonObject nVolume(const QJsonObject& d) {
    return {{"value", clamp(asNumber(get(d, "value"), "value"), 0.0, 1.0)}};
}
QJsonObject nReverb(const QJsonObject& d) {
    QJsonObject r;
    r["enabled"] = asBool(get(d, "enabled", false), "enabled");
    r["room_size"] = clamp(asNumber(get(d, "room_size", 0.5), "room_size"), 0.0, 1.0);
    r["damping"] = clamp(asNumber(get(d, "damping", 0.5), "damping"), 0.0, 1.0);
    r["wet_level"] = clamp(asNumber(get(d, "wet_level", 0.25), "wet_level"), 0.0, 1.0);
    r["dry_level"] = clamp(asNumber(get(d, "dry_level", 0.8), "dry_level"), 0.0, 1.0);
    r["width"] = clamp(asNumber(get(d, "width", 1.0), "width"), 0.0, 1.0);
    if (!r["enabled"].toBool() && r["wet_level"].toDouble() == 0.0) r["wet_level"] = 0.25;
    return r;
}
QJsonObject nEcho(const QJsonObject& d) {
    QJsonObject r;
    r["enabled"] = asBool(get(d, "enabled", false), "enabled");
    r["delay_seconds"] = clamp(asNumber(get(d, "delay_seconds", 0.28), "delay_seconds"), 0.01, 2.0);
    r["feedback"] = clamp(asNumber(get(d, "feedback", 0.28), "feedback"), 0.0, 0.95);
    r["mix"] = clamp(asNumber(get(d, "mix", 0.25), "mix"), 0.0, 1.0);
    return r;
}
QJsonObject nFade(const QJsonObject& d) {
    const double v = asNumber(get(d, "ms"), "ms");
    return {{"ms", static_cast<int>(std::nearbyint(clamp(v, 0.0, kMaxFadeMs)))}};  // banker's rounding like round()
}
QJsonObject nStream(const QJsonObject& d) {
    QJsonObject r;
    if (d.contains("enabled")) r["enabled"] = asBool(d.value("enabled"), "enabled");
    if (d.contains("lan")) r["lan"] = asBool(d.value("lan"), "lan");
    if (d.contains("volume")) r["volume"] = clamp(asNumber(d.value("volume"), "volume"), 0.0, 1.0);
    if (d.contains("bitrate")) {
        const double b = asNumber(d.value("bitrate"), "bitrate");
        if (!std::isfinite(b)) throw ProtocolError(QStringLiteral("unsupported bitrate"));
        const int kbps = std::fabs(b) < 1e9 ? static_cast<int>(std::trunc(b)) : -1;
        if (kbps != 96 && kbps != 128 && kbps != 160 && kbps != 192 && kbps != 256 && kbps != 320)
            throw ProtocolError(QStringLiteral("unsupported bitrate"));
        r["bitrate"] = kbps;
    }
    if (d.contains("port")) {
        const double p = asNumber(d.value("port"), "port");
        if (!(p >= 1024 && p <= 65535)) throw ProtocolError(QStringLiteral("port must be between 1024 and 65535"));
        r["port"] = static_cast<int>(std::trunc(p));
    }
    return r;
}

const char* const kAppFlags[] = {"glass", "blur", "cover_pulse", "tray", "media_keys", "animations", "rounded",
                                 "fx_tail", "output_auto", "fx_smooth", "fx_carry", "smtc_round", "smtc_pulse"};

QJsonObject nApp(const QJsonObject& d) {
    QJsonObject r;
    for (const char* key : kAppFlags) {
        const QString k = QString::fromLatin1(key);
        if (d.contains(k)) r[k] = asBool(d.value(k), k);
    }
    if (d.contains("glass_opacity"))
        r["glass_opacity"] = clamp(asNumber(d.value("glass_opacity"), "glass_opacity"), 0.35, 0.95);
    for (const QString& key : styles::paramKeysOrdered()) {
        if (!d.contains(key)) continue;
        const auto p = styles::params().value(key);
        r[key] = clamp(asNumber(d.value(key), key), p.lo, p.hi);
    }
    if (d.contains("ui_style")) {
        const QString style = asStr(d.value("ui_style"), "ui_style", 32);
        if (!styles::styleIds().contains(style)) throw ProtocolError(QStringLiteral("unknown ui style"));
        r["ui_style"] = style;
    }
    if (d.contains("output_device")) r["output_device"] = asStr(d.value("output_device"), "output_device", 300);
    return r;
}
QJsonObject nLanguage(const QJsonObject& d) {
    const QString lang = asStr(get(d, "lang"), "lang", 8);
    if (lang != QLatin1String("ru") && lang != QLatin1String("en")) throw ProtocolError(QStringLiteral("unsupported language"));
    return {{"lang", lang}};
}
QJsonObject nLastDir(const QJsonObject& d) {
    const QString kind = asStr(get(d, "kind"), "kind", 16);
    if (kind != QLatin1String("queue") && kind != QLatin1String("cover") && kind != QLatin1String("export"))
        throw ProtocolError(QStringLiteral("unknown directory kind"));
    return {{"kind", kind}, {"path", asStr(get(d, "path", QString()), "path", kMaxPathLength)}};
}
QJsonObject nPaths(const QJsonObject& d) { return {{"paths", asPaths(get(d, "paths", QJsonArray()))}}; }
QJsonObject nIndex(const QJsonObject& d) {
    const QJsonValue v = get(d, "index");
    if (!json::isInteger(v)) throw ProtocolError(QStringLiteral("index must be an integer"));
    const double idx = v.toDouble();
    if (idx < 0) throw ProtocolError(QStringLiteral("index must not be negative"));
    return {{"index", idx}};
}
QJsonObject nRepeat(const QJsonObject& d) {
    const QString mode = asStr(get(d, "mode"), "mode", 8);
    if (mode != QLatin1String("off") && mode != QLatin1String("one") && mode != QLatin1String("all"))
        throw ProtocolError(QStringLiteral("invalid repeat mode"));
    return {{"mode", mode}};
}
QJsonObject nPathArg(const QJsonObject& d) {
    const QString path = asStr(get(d, "path"), "path", kMaxPathLength).trimmed();
    if (path.isEmpty()) throw ProtocolError(QStringLiteral("path must not be empty"));
    return {{"path", path}};
}
QJsonObject nSetCover(const QJsonObject& d) {
    QJsonObject r = nPathArg(d);
    const QJsonValue crop = d.value("crop");
    if (!crop.isNull() && !crop.isUndefined()) {
        if (!crop.isArray() || crop.toArray().size() != 4) throw ProtocolError(QStringLiteral("crop must be [x, y, w, h]"));
        const QJsonArray a = crop.toArray();
        double v[4];
        for (int i = 0; i < 4; ++i) v[i] = clamp(asNumber(a[i], "crop"), 0.0, 1.0);
        if (v[2] < 0.01 || v[3] < 0.01) throw ProtocolError(QStringLiteral("crop is too small"));
        r["crop"] = QJsonArray{v[0], v[1], std::min(v[2], 1.0 - v[0]), std::min(v[3], 1.0 - v[1])};
    }
    return r;
}
QJsonObject nEditTrack(const QJsonObject& d) {
    QJsonObject r;
    const struct { const char* key; int limit; } fields[] = {{"filename", 200}, {"title", 300}, {"artist", 300}, {"album", 300}};
    for (const auto& f : fields) {
        const QString k = QString::fromLatin1(f.key);
        if (d.contains(k) && !d.value(k).isNull()) r[k] = asStr(d.value(k), k, f.limit).trimmed();
    }
    return r;
}
QJsonObject nShuffle(const QJsonObject& d) { return {{"enabled", asBool(get(d, "enabled"), "enabled")}}; }

struct CommandSpec {
    const char* name;
    Normalizer norm;  // empty = no payload
};

const std::vector<CommandSpec>& commands() {
    static const std::vector<CommandSpec> c = {
        {"play", {}}, {"pause", {}}, {"toggle", {}}, {"stop", {}}, {"next", {}}, {"previous", {}},
        {"seek", nSeek}, {"set_speed", nSpeed}, {"set_volume", nVolume}, {"set_reverb", nReverb},
        {"set_echo", nEcho}, {"set_fade", nFade}, {"set_stream", nStream}, {"set_language", nLanguage},
        {"set_app", nApp}, {"set_last_dir", nLastDir}, {"open_paths", nPaths}, {"play_index", nIndex},
        {"remove_index", nIndex}, {"clear_queue", {}}, {"set_repeat", nRepeat}, {"set_shuffle", nShuffle},
        {"export_audio", nPathArg}, {"cancel_export", {}}, {"export_cover", nPathArg}, {"set_cover", nSetCover},
        {"edit_track", nEditTrack}, {"remove_cover", {}}, {"reset_cover", {}}, {"request_state", {}},
        {"refresh_outputs", {}}, {"shutdown", {}},
    };
    return c;
}

}  // namespace

QJsonObject hello(const QString& client) {
    return envelope("hello", {}, {{"data", QJsonObject{{"client", client}, {"protocol", kProtocolVersion}}}});
}

QJsonObject command(const QString& cmd, const QJsonObject& data, const QString& requestId) {
    return envelope("command", requestId, {{"cmd", cmd}, {"data", data}});
}

QJsonObject state(const QJsonObject& snapshot, const QString& requestId) {
    return envelope("state", requestId, {{"data", snapshot}});
}

QJsonObject progress(const QJsonObject& data) { return envelope("progress", {}, {{"data", data}}); }

QJsonObject level(double value) {
    return envelope("level", {}, {{"data", QJsonObject{{"level", std::round(value * 1000.0) / 1000.0}}}});
}

QJsonObject ack(const QString& cmd, const QString& requestId, bool ok, const QString& message) {
    QJsonObject data{{"ok", ok}, {"cmd", cmd}};
    if (!message.isEmpty()) data["message"] = message;
    return envelope("ack", requestId, {{"data", data}});
}

QJsonObject error(const QString& message, const QString& code, const QString& requestId, const QString& cmd) {
    QJsonObject data{{"code", code}, {"message", message}};
    if (!cmd.isEmpty()) data["cmd"] = cmd;
    return envelope("error", requestId, {{"data", data}});
}

QJsonObject notify(const QString& event, const QString& message) {
    return envelope("event", {}, {{"data", QJsonObject{{"event", event}, {"message", message}}}});
}

ValidatedCommand validateCommand(const QJsonObject& message) {
    if (message.value("kind") != QJsonValue(QStringLiteral("command")))
        throw ProtocolError(QStringLiteral("expected a command message"));
    const QJsonValue version = message.value("v");
    // Python: `version != 1` where True == 1 and 1.0 == 1
    const bool versionOk = (version.isDouble() && version.toDouble() == kProtocolVersion) ||
                           (version.isBool() && version.toBool() == (kProtocolVersion == 1));
    if (!versionOk) throw ProtocolError(QStringLiteral("unsupported protocol version: ") + pyRepr(version));
    const QJsonValue cmdV = message.value("cmd");
    const CommandSpec* spec = nullptr;
    if (cmdV.isString())
        for (const auto& c : commands())
            if (cmdV.toString() == QLatin1String(c.name)) { spec = &c; break; }
    if (!spec) throw ProtocolError(QStringLiteral("unknown command: ") + pyRepr(cmdV));
    QJsonValue dataV = message.value("data");
    if (dataV.isUndefined() || dataV.isNull()) dataV = QJsonObject();
    if (!dataV.isObject()) throw ProtocolError(QStringLiteral("command data must be an object"));
    ValidatedCommand out;
    out.cmd = cmdV.toString();
    out.data = spec->norm ? spec->norm(dataV.toObject()) : QJsonObject();
    const QJsonValue id = message.value("id");
    if (!id.isUndefined() && !id.isNull()) {
        if (!id.isString()) throw ProtocolError(QStringLiteral("id must be a string"));
        out.requestId = id.toString();
    }
    return out;
}

bool isHello(const QJsonObject& message) { return message.value("kind") == QJsonValue(QStringLiteral("hello")); }

QStringList commandNames() {
    QStringList r;
    for (const auto& c : commands()) r << QString::fromLatin1(c.name);
    return r;
}

QJsonObject initialSettings() {
    QJsonObject app;
    app["ui_style"] = styles::kDefaultStyle;
    app["glass"] = true;
    app["glass_opacity"] = 0.74;
    for (const QString& key : styles::paramKeysOrdered()) app[key] = styles::params().value(key).def;
    app["blur"] = true;
    app["cover_pulse"] = true;
    app["tray"] = true;
    app["media_keys"] = true;
    app["animations"] = true;
#ifdef Q_OS_LINUX
    app["rounded"] = false;
#else
    app["rounded"] = true;
#endif
    app["fx_tail"] = false;
    app["fx_smooth"] = true;
    app["fx_carry"] = false;
    app["smtc_round"] = true;
    app["smtc_pulse"] = false;
    app["output_auto"] = true;
    app["output_device"] = QString();

    QJsonObject s;
    s["speed"] = kDefaultSpeed;
    s["volume"] = kDefaultVolume;
    s["repeat"] = QStringLiteral("off");
    s["shuffle"] = false;
    s["fade_ms"] = kDefaultFadeMs;
    s["language"] = QStringLiteral("ru");
    s["stream"] = QJsonObject{{"enabled", false}, {"volume", 0.8}, {"port", 8765}, {"lan", false}, {"bitrate", 192}};
    s["app"] = app;
    s["last_dirs"] = QJsonObject{{"queue", ""}, {"cover", ""}, {"export", ""}};
    s["queue_sources"] = QJsonArray();
    s["last_track"] = QString();
    s["last_position"] = 0.0;
    s["reverb"] = QJsonObject{{"enabled", false}, {"room_size", 0.58}, {"damping", 0.45},
                              {"wet_level", 0.22}, {"dry_level", 0.8}, {"width", 1.0}};
    s["echo"] = QJsonObject{{"enabled", false}, {"delay_seconds", 0.28}, {"feedback", 0.3}, {"mix", 0.22}};
    return s;
}

QJsonObject backendIdentity() { return {{"name", kAppName}, {"protocol", kProtocolVersion}}; }

}  // namespace uni::protocol
