// UI styles (port of uni_audio/styles.py).
#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QMap>

namespace uni::styles {

struct StyleParam { double lo, hi, def; };
extern const QString kDefaultStyle;                  // "standard"
const QMap<QString, StyleParam>& params();           // aero_haze ... aero_veil (ordered by key)
QStringList paramKeysOrdered();                      // insertion order of STYLE_PARAMS (haze, scatter, ...)
QStringList viewKeys();                              // VIEW_KEYS
QStringList styleIds();                              // standard, aerogel, eco
double clampParam(const QString& key, double value);
QString normalizeStyle(const QJsonValue& value);
// app settings with the active style's locks applied (a new object)
QJsonObject effectiveApp(const QJsonObject& app);
// list for the settings panel: [{id,name,hint,view_settings,visible_settings,animations_available,transition_ms}]
QJsonArray stylesPayload();

}  // namespace uni::styles
