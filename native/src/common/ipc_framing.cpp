#include "common/ipc_framing.h"

#include <QJsonDocument>

namespace uni::ipc {

QByteArray encode(const QJsonObject& message) {
    QByteArray b = QJsonDocument(message).toJson(QJsonDocument::Compact);
    b.append('\n');
    return b;
}

void LineFramer::feed(const QByteArray& bytes) {
    if (m_overflow) return;
    const qsizetype old = m_buf.size();
    m_buf.append(bytes);
    const qsizetype nl = bytes.lastIndexOf('\n');
    if (nl >= 0) m_tailStart = old + nl + 1;
    if (m_buf.size() - m_tailStart > kMaxMessageBytes) {
        m_overflow = true;
        m_buf.clear();
        m_tailStart = m_searchFrom = 0;
    }
}

std::optional<QJsonObject> LineFramer::next() {
    while (!m_overflow) {
        const qsizetype idx = m_buf.indexOf('\n', m_searchFrom);
        if (idx < 0) {
            m_searchFrom = m_buf.size();
            return std::nullopt;
        }
        if (idx > kMaxMessageBytes) {
            m_overflow = true;
            m_buf.clear();
            m_tailStart = m_searchFrom = 0;
            return std::nullopt;
        }
        const QByteArray line = m_buf.left(idx);
        m_buf.remove(0, idx + 1);
        m_tailStart = std::max<qsizetype>(0, m_tailStart - (idx + 1));
        m_searchFrom = 0;
        if (line.trimmed().isEmpty()) continue;
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        if (err.error == QJsonParseError::NoError && doc.isObject()) return doc.object();
    }
    return std::nullopt;
}

}  // namespace uni::ipc
