#include "common/settings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <cmath>

#include "common/constants.h"
#include "common/json_util.h"
#include "common/paths.h"
#include "common/protocol.h"
#include "common/styles.h"

namespace uni {

using json::clamp;
using json::isNumber;

SettingsStore::SettingsStore(const QString& path) : m_path(path.isEmpty() ? paths::settingsPath() : path) {
    m_data = protocol::initialSettings();
    m_data["queue_sources"] = QJsonArray();
}

QJsonObject SettingsStore::load() {
    QJsonObject data = protocol::initialSettings();
    QFile f(m_path);
    if (!f.exists()) return m_data = data;
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning().noquote() << "Cannot read settings" << m_path << ":" << f.errorString();
        return m_data = data;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError) {
        qWarning().noquote() << "Cannot read settings" << m_path << ":" << err.errorString();
        return m_data = data;
    }
    if (!doc.isObject()) return m_data = data;
    const QJsonObject raw = doc.object();

    auto num = [](const QJsonValue& v) { return isNumber(v); };

    if (num(raw["volume"])) data["volume"] = clamp(raw["volume"].toDouble(), 0.0, 1.0);
    if (num(raw["speed"])) data["speed"] = clamp(raw["speed"].toDouble(), kMinSpeed, kMaxSpeed);
    {
        const QString r = raw["repeat"].toString();
        if (raw["repeat"].isString() && (r == "off" || r == "one" || r == "all")) data["repeat"] = r;
    }
    if (raw["shuffle"].isBool()) data["shuffle"] = raw["shuffle"].toBool();
    if (num(raw["fade_ms"])) data["fade_ms"] = static_cast<int>(std::trunc(clamp(raw["fade_ms"].toDouble(), 0.0, kMaxFadeMs)));
    if (raw["language"].isString() && (raw["language"].toString() == "ru" || raw["language"].toString() == "en"))
        data["language"] = raw["language"];

    if (raw["stream"].isObject()) {
        const QJsonObject s = raw["stream"].toObject();
        QJsonObject out = data["stream"].toObject();
        if (s["enabled"].isBool()) out["enabled"] = s["enabled"];
        if (s["lan"].isBool()) out["lan"] = s["lan"];
        if (num(s["volume"])) out["volume"] = clamp(s["volume"].toDouble(), 0.0, 1.0);
        if (num(s["bitrate"])) {
            const double b = s["bitrate"].toDouble();
            for (int k : {96, 128, 160, 192, 256, 320})
                if (b == k) out["bitrate"] = k;
        }
        if (json::isInteger(s["port"])) {
            const double p = s["port"].toDouble();
            if (p >= 1024 && p <= 65535) out["port"] = static_cast<int>(p);
        }
        data["stream"] = out;
    }

    if (raw["app"].isObject()) {
        const QJsonObject app = raw["app"].toObject();
        QJsonObject out = data["app"].toObject();
        const QJsonObject defaults = out;
        for (auto it = defaults.begin(); it != defaults.end(); ++it) {
            const QString key = it.key();
            const QJsonValue value = app.value(key);
            if (it.value().isBool() && value.isBool()) {
                out[key] = value;
            } else if (key == "output_device" && value.isString()) {
                out[key] = json::truncateCodePoints(value.toString(), 300);
            } else if (key == "ui_style") {
                out[key] = styles::normalizeStyle(value);
            } else if (key == "glass_opacity" && num(value)) {
                out[key] = clamp(value.toDouble(), 0.35, 0.95);
            } else if (styles::params().contains(key) && num(value)) {
                out[key] = styles::clampParam(key, value.toDouble());
            }
        }
        data["app"] = out;
    }

    if (raw["last_dirs"].isObject()) {
        const QJsonObject d = raw["last_dirs"].toObject();
        QJsonObject out = data["last_dirs"].toObject();
        for (const QString& kind : out.keys())
            if (d[kind].isString()) out[kind] = d[kind];
        data["last_dirs"] = out;
    }

    if (raw["queue_sources"].isArray()) {
        QJsonArray out;
        for (const auto& x : raw["queue_sources"].toArray()) {
            if (x.isString() && !x.toString().isEmpty()) {
                if (out.size() >= 500) break;
                out.append(x);
            }
        }
        data["queue_sources"] = out;
    }
    if (raw["last_track"].isString()) data["last_track"] = raw["last_track"];
    if (num(raw["last_position"])) {
        const double p = raw["last_position"].toDouble();
        if (!std::isnan(p)) data["last_position"] = std::max(0.0, p);
    }
    for (const char* key : {"reverb", "echo"}) {
        const QJsonValue cand = raw[QLatin1String(key)];
        if (!cand.isObject()) continue;
        QJsonObject merged = data[QLatin1String(key)].toObject();
        const QJsonObject c = cand.toObject();
        for (auto it = c.begin(); it != c.end(); ++it)
            if (merged.contains(it.key()) && (it.value().isBool() || it.value().isDouble())) merged[it.key()] = it.value();
        data[QLatin1String(key)] = merged;
    }
    m_data = data;
    return m_data;
}

void SettingsStore::save(const QJsonObject& data) {
    m_data = data;
    save();
}

void SettingsStore::save() {
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile out(m_path);  // temp file in the same directory + atomic rename on commit()
    if (!out.open(QIODevice::WriteOnly)) {
        qWarning().noquote() << "Cannot save settings to" << m_path << ":" << out.errorString();
        return;
    }
    out.write(QJsonDocument(m_data).toJson(QJsonDocument::Indented));
    if (!out.commit()) qWarning().noquote() << "Cannot save settings to" << m_path << ":" << out.errorString();
}

}  // namespace uni
