// OS media-key / media-panel integration (port of uni_audio/media_keys.py).
//
//  * Windows : SystemMediaTransportControls (Bluetooth headset buttons, flyout) through a
//              Windows.Media.Playback.MediaPlayer host + RegisterHotKey thread for keyboard keys.
//  * Linux   : MPRIS 2 service "org.mpris.MediaPlayer2.uni_audio" on the session bus.
//              Falls back to an X11 XGrabKey listener (libX11 via dlopen) when MPRIS is unavailable.
//
// Everything degrades gracefully: start() returns false, never throws.  All public methods must
// be called from the thread that owns the object (the GUI thread); the `action` signal is always
// delivered on that thread.
#pragma once
#include <QByteArray>
#include <QObject>
#include <QString>

#include <chrono>
#include <memory>
#include <mutex>

namespace uni {

namespace detail {
// Thread-safe funnel for key presses coming from several sources.  Drops the echo of one
// physical press seen through two channels (SMTC + hotkey, <300 ms, different source) and a
// double toggle (SMTC may emit Play+Pause for one press, <250 ms), exactly like the Python
// MediaKeyService.poll().  Delivery is queued onto the owner's thread.
class ActionSink {
public:
    explicit ActionSink(QObject* owner) : m_owner(owner) {}
    void detach() { std::lock_guard<std::mutex> g(m_mutex); m_owner = nullptr; }
    void attach(QObject* owner) { std::lock_guard<std::mutex> g(m_mutex); m_owner = owner; }
    // Returns true when the action was forwarded.  `emitFn` runs on the owner's thread.
    template <typename Fn>
    bool post(const QString& action, int source, Fn&& emitFn) {
        using clock = std::chrono::steady_clock;
        std::lock_guard<std::mutex> g(m_mutex);
        if (!m_owner || action.isEmpty()) return false;
        const auto now = clock::now();
        if (m_haveLast) {
            const auto dt = now - m_lastAt;
            if (m_lastAction == QLatin1String("toggle") &&
                (action == QLatin1String("toggle") || action == QLatin1String("play") || action == QLatin1String("pause")) &&
                dt < std::chrono::milliseconds(250))
                return false;
            if (m_lastAction == action && m_lastSource != source && dt < std::chrono::milliseconds(300))
                return false;
        }
        m_haveLast = true; m_lastAction = action; m_lastSource = source; m_lastAt = now;
        QMetaObject::invokeMethod(m_owner, [fn = std::forward<Fn>(emitFn), action]() mutable { fn(action); },
                                  Qt::QueuedConnection);
        return true;
    }
private:
    std::mutex m_mutex;
    QObject* m_owner;
    bool m_haveLast = false;
    QString m_lastAction;
    int m_lastSource = 0;
    std::chrono::steady_clock::time_point m_lastAt;
};
}  // namespace detail

class MediaKeys : public QObject {
    Q_OBJECT
public:
    explicit MediaKeys(QObject* parent = nullptr);
    ~MediaKeys() override;

    // True when at least one source (SMTC / hotkeys / MPRIS) is active.
    bool start();
    void stop();

    // Metadata for the OS media panel; cover = PNG bytes (may be empty).
    void setMetadata(const QString& title, const QString& artist, const QString& album, const QByteArray& coverPng);
    // Cover look in the OS flyout (Windows SMTC): `rounded` bakes rounded corners; `step` 0..8 shrinks the picture
    // (sound reaction), -1 = no reaction.  No-op on other platforms.
    void setCoverStyle(bool rounded, int step);
    void setStatus(const QString& status);   // "playing" | "paused" | "stopped" | anything else = stopped
    void setPosition(double pos, double duration);

signals:
    void action(const QString& name);        // "play","pause","toggle","stop","next","previous"

private:
    bool startMpris();                        // Linux only (defined in media_keys_linux.cpp)
    struct Impl;                              // defined per platform
    std::unique_ptr<Impl> d;
};

}  // namespace uni
