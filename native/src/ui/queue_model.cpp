#include "queue_model.h"

#include <QJsonObject>

namespace uni {

int QueueModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : static_cast<int>(m_items.size());
}

QVariant QueueModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size()) return {};
    const QJsonObject item = m_items.at(index.row()).toObject();
    switch (role) {
        case TitleRole: return item.value("title").isUndefined() ? QString() : item.value("title").toVariant();
        case ArtistRole: return item.value("artist").isUndefined() ? QString() : item.value("artist").toVariant();
        case DurationRole: return item.contains("duration") ? item.value("duration").toDouble(0.0) : 0.0;
        case ActiveRole: return item.value("active").toBool(false);
        case IndexRole: return item.contains("index") ? item.value("index").toInt(index.row()) : index.row();
        case GroupRole: return item.value("group").toString();
        case MissingRole: return item.value("missing").toBool(false);
        default: return {};
    }
}

QHash<int, QByteArray> QueueModel::roleNames() const {
    return {
        {TitleRole, "title"},   {ArtistRole, "artist"}, {DurationRole, "duration"}, {ActiveRole, "active"},
        {IndexRole, "trackIndex"}, {GroupRole, "group"}, {MissingRole, "missing"},
    };
}

void QueueModel::replace(const QJsonArray& items) {
    if (items == m_items) return;
    beginResetModel();
    m_items = items;
    endResetModel();
    emit countChanged();
}

}  // namespace uni
