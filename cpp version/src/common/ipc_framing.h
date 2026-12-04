// Newline-delimited compact-JSON framing used on top of QLocalSocket by both processes.
#pragma once
#include <QByteArray>
#include <QJsonObject>
#include <QLocalSocket>
#include <optional>

namespace uni::ipc {

constexpr qint64 kMaxMessageBytes = 32 * 1024 * 1024;

// Serialise as compact JSON + '\n'.
QByteArray encode(const QJsonObject& message);

// Accumulates bytes; yields complete messages.  `overflow()` becomes true if a line exceeds the cap
// (caller should drop the connection).
class LineFramer {
public:
    void feed(const QByteArray& bytes);
    std::optional<QJsonObject> next();       // skips lines that are not JSON objects
    bool overflow() const { return m_overflow; }
private:
    QByteArray m_buf;
    qsizetype m_tailStart = 0;     // index just after the last '\n' in m_buf
    qsizetype m_searchFrom = 0;    // no '\n' before this index
    bool m_overflow = false;
};

}  // namespace uni::ipc
