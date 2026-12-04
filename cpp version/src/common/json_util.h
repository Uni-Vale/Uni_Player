// Small header-only helpers for working with QJsonValue the way Python's isinstance() checks did.
#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <cmath>

namespace uni::json {

// True only for real JSON numbers (a JSON bool is NOT a number, like the Python code requires).
inline bool isNumber(const QJsonValue& v) { return v.isDouble(); }
// A number with an integral value (JSON cannot tell 1 from 1.0 in Qt).
inline bool isInteger(const QJsonValue& v) {
    if (!v.isDouble()) return false;
    const double d = v.toDouble();
    return std::isfinite(d) && d == std::floor(d) && std::fabs(d) < 9007199254740992.0;
}
inline double getDouble(const QJsonObject& o, const QString& key, double def = 0.0) {
    const QJsonValue v = o.value(key);
    return v.isDouble() ? v.toDouble() : def;
}
inline int getInt(const QJsonObject& o, const QString& key, int def = 0) {
    const QJsonValue v = o.value(key);
    return v.isDouble() ? static_cast<int>(v.toDouble()) : def;
}
inline bool getBool(const QJsonObject& o, const QString& key, bool def = false) {
    const QJsonValue v = o.value(key);
    return v.isBool() ? v.toBool() : def;
}
inline QString getString(const QJsonObject& o, const QString& key, const QString& def = {}) {
    const QJsonValue v = o.value(key);
    return v.isString() ? v.toString() : def;
}
inline double clamp(double v, double lo, double hi) { return std::fmax(lo, std::fmin(hi, v)); }

// Length in Unicode code points (Python len(str)), not UTF-16 units.
inline qsizetype codePointLength(const QString& s) {
    qsizetype n = 0;
    for (qsizetype i = 0; i < s.size(); ++i) {
        if (s[i].isLowSurrogate() && i > 0 && s[i - 1].isHighSurrogate()) continue;
        ++n;
    }
    return n;
}
// Python s[:n] on code points.
inline QString truncateCodePoints(const QString& s, qsizetype n) {
    qsizetype count = 0;
    for (qsizetype i = 0; i < s.size(); ++i) {
        if (s[i].isLowSurrogate() && i > 0 && s[i - 1].isHighSurrogate()) continue;
        if (count == n) return s.left(i);
        ++count;
    }
    return s;
}

}  // namespace uni::json
