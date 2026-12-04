// Queue list model for PlaylistPanel.qml (port of QueueModel in ui/bridge.py).
#pragma once
#include <QAbstractListModel>
#include <QJsonArray>

namespace uni {

class QueueModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
public:
    enum Roles {
        TitleRole = Qt::UserRole + 1,
        ArtistRole,
        DurationRole,
        ActiveRole,
        IndexRole,
        GroupRole,
        MissingRole,
    };

    explicit QueueModel(QObject* parent = nullptr) : QAbstractListModel(parent) {}

    int count() const { return static_cast<int>(m_items.size()); }
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    // Resets the model only when the list actually changed.
    void replace(const QJsonArray& items);

signals:
    void countChanged();

private:
    QJsonArray m_items;
};

}  // namespace uni
