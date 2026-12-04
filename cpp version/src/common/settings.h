// Atomic JSON settings store (port of uni_audio/settings.py).
#pragma once
#include <QJsonObject>
#include <QString>

namespace uni {

class SettingsStore {
public:
    explicit SettingsStore(const QString& path = {});   // default: paths::settingsPath()
    QJsonObject load();                                  // merges file over defaults + clamps; never throws
    void save(const QJsonObject& data);                  // atomic (temp file + rename)
    void save();                                         // saves `data()`
    const QJsonObject& data() const { return m_data; }
    QString path() const { return m_path; }
private:
    QString m_path;
    QJsonObject m_data;
};

}  // namespace uni
