#include "common/styles.h"

#include <QJsonValue>
#include <algorithm>
#include <optional>
#include <vector>

namespace uni::styles {

const QString kDefaultStyle = QStringLiteral("standard");

namespace {

struct UiStyle {
    QString id, name, hint;
    std::optional<QStringList> visible;  // nullopt = all
    QJsonObject locks;
    int transitionMs;

    bool viewSettings() const { return !visible || !visible->isEmpty(); }
    bool animationsAvailable() const {
        const QJsonValue v = locks.value(QStringLiteral("animations"));
        return !(v.isBool() && !v.toBool());
    }
    QJsonObject toJson() const {
        QJsonObject o;
        o["id"] = id;
        o["name"] = name;
        o["hint"] = hint;
        o["view_settings"] = viewSettings();
        if (visible)
            o["visible_settings"] = QJsonArray::fromStringList(*visible);
        else
            o["visible_settings"] = QJsonValue(QJsonValue::Null);
        o["animations_available"] = animationsAvailable();
        o["transition_ms"] = animationsAvailable() ? transitionMs : 0;
        return o;
    }
};

const QStringList kParamOrder = {"aero_haze", "aero_scatter", "aero_warmth", "aero_grain", "aero_blur",
                                 "aero_rim",  "aero_shine",   "aero_flow",   "aero_veil"};

const QStringList kStandardView = {"glass", "glass_opacity", "blur", "rounded", "cover_pulse", "animations"};
const QStringList kAerogelView = {"glass_opacity", "rounded",     "cover_pulse", "animations",  "aero_haze",
                                  "aero_blur",     "aero_scatter", "aero_warmth", "aero_grain",  "aero_rim",
                                  "aero_shine",    "aero_flow",    "aero_veil"};

const std::vector<UiStyle>& allStyles() {
    static const std::vector<UiStyle> s = {
        {QStringLiteral("standard"), QStringLiteral("Standard"),
         QString::fromUtf8("Все настройки вида доступны"), kStandardView, QJsonObject{}, 240},
        {QStringLiteral("aerogel"), QStringLiteral("Aerogel"),
         QString::fromUtf8("Дымчатое полупрозрачное тело окна: рассеянный свет обложки, зерно и мягкие блики"),
         kAerogelView, QJsonObject{{"glass", true}, {"blur", true}}, 420},
        {QStringLiteral("eco"), QStringLiteral("Eco"),
         QString::fromUtf8("Настройки вида отсутствуют, интерфейс упрощён до минимума энергопотребления"),
         QStringList{},
         QJsonObject{{"glass", false}, {"blur", false}, {"rounded", false}, {"cover_pulse", false},
                     {"animations", false}, {"smtc_pulse", false}},
         0},
    };
    return s;
}

const UiStyle& styleFor(const QString& id) {
    for (const auto& s : allStyles())
        if (s.id == id) return s;
    return allStyles().front();
}

}  // namespace

const QMap<QString, StyleParam>& params() {
    static const QMap<QString, StyleParam> p = {
        {"aero_haze", {0.0, 1.0, 0.60}},    {"aero_scatter", {0.0, 1.0, 0.60}}, {"aero_warmth", {0.0, 1.0, 0.50}},
        {"aero_grain", {0.0, 1.0, 0.50}},   {"aero_blur", {0.0, 1.0, 0.75}},    {"aero_rim", {0.0, 1.0, 0.55}},
        {"aero_shine", {0.0, 1.0, 0.60}},   {"aero_flow", {0.0, 1.0, 0.50}},    {"aero_veil", {0.0, 1.0, 0.50}},
    };
    return p;
}

QStringList paramKeysOrdered() { return kParamOrder; }

QStringList viewKeys() {
    QStringList r;
    for (const auto& list : {kStandardView, kAerogelView, QStringList{"smtc_round", "smtc_pulse"}})
        for (const auto& k : list)
            if (!r.contains(k)) r.append(k);
    return r;
}

QStringList styleIds() {
    QStringList r;
    for (const auto& s : allStyles()) r.append(s.id);
    return r;
}

double clampParam(const QString& key, double value) {
    const auto it = params().constFind(key);
    if (it == params().constEnd()) return value;
    return std::max(it->lo, std::min(it->hi, value));
}

QString normalizeStyle(const QJsonValue& value) {
    if (value.isString()) {
        const QString s = value.toString();
        for (const auto& st : allStyles())
            if (st.id == s) return s;
    }
    return kDefaultStyle;
}

QJsonObject effectiveApp(const QJsonObject& app) {
    QJsonObject result = app;
    const QString styleId = normalizeStyle(app.value(QStringLiteral("ui_style")));
    const UiStyle& style = styleFor(styleId);
    result["ui_style"] = style.id;
    for (auto it = style.locks.begin(); it != style.locks.end(); ++it) result[it.key()] = it.value();
    return result;
}

QJsonArray stylesPayload() {
    QJsonArray a;
    for (const auto& s : allStyles()) a.append(s.toJson());
    return a;
}

}  // namespace uni::styles
