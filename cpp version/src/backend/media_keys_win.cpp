// Windows implementation of MediaKeys (see media_keys.h and uni_audio/media_keys.py).
//
//  * SMTC   : Windows.Media.Playback.MediaPlayer is used purely as the host of a
//             SystemMediaTransportControls session (CommandManager disabled so the player does not
//             wire the buttons to itself).  All WinRT work lives on ONE dedicated MTA thread, so
//             blocking .get() on async operations is legal and the GUI thread never touches WinRT.
//  * Hotkeys: RegisterHotKey for the media VKs on a private message-loop thread, stopped with
//             PostThreadMessage(WM_QUIT).
//  Both sources feed detail::ActionSink (dedup + queued delivery to the owner thread).  An SMTC
//  failure never affects hotkeys and vice versa; every WinRT call is wrapped in try/catch.
//
//  Build knob: define UNI_MK_NO_WINRT to compile the SMTC part out (syntax checks with mingw).

// winrt / windows headers first: Qt's keyword macros (signals, slots, emit) must not precede them.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <unknwn.h>
#ifndef UNI_MK_NO_WINRT
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>
#endif

#include "media_keys.h"

#include "common/icons.h"

#include <QBuffer>
#include <QDebug>
#include <QFile>
#include <QImage>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <future>
#include <thread>
#include <vector>

namespace uni {
namespace {

constexpr int kSourceSmtc = 1;
constexpr int kSourceHotkey = 2;

// ---------------------------------------------------------------------------------------------
// RegisterHotKey thread
// ---------------------------------------------------------------------------------------------
class HotkeyThread {
public:
    HotkeyThread(std::shared_ptr<detail::ActionSink> sink, MediaKeys* owner) : m_sink(std::move(sink)), m_owner(owner) {}
    ~HotkeyThread() { stop(); }

    bool start() {
        std::promise<bool> ready;
        auto fut = ready.get_future();
        try {
            m_thread = std::thread([this, p = std::move(ready)]() mutable { run(std::move(p)); });
        } catch (const std::exception& e) {
            qWarning() << "Cannot start the media-hotkey thread:" << e.what();
            return false;
        }
        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) return false;  // thread keeps going; stop() joins it
        return fut.get();
    }

    void stop() {
        if (!m_thread.joinable()) return;
        const DWORD tid = m_threadId.load();
        if (tid) PostThreadMessageW(tid, WM_QUIT, 0, 0);
        m_thread.join();
    }

private:
    static QString actionFor(UINT vk) {
        switch (vk) {
            case VK_MEDIA_PLAY_PAUSE: return QStringLiteral("toggle");
            case VK_MEDIA_NEXT_TRACK: return QStringLiteral("next");
            case VK_MEDIA_PREV_TRACK: return QStringLiteral("previous");
            case VK_MEDIA_STOP: return QStringLiteral("stop");
            default: return {};
        }
    }

    void run(std::promise<bool> ready) {
        MSG msg;
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);   // force creation of the thread's queue
        m_threadId = GetCurrentThreadId();
        static const UINT kKeys[] = {VK_MEDIA_PLAY_PAUSE, VK_MEDIA_NEXT_TRACK, VK_MEDIA_PREV_TRACK, VK_MEDIA_STOP};
        std::vector<int> registered;
        int id = 0x5541;
        for (UINT vk : kKeys) {
            if (RegisterHotKey(nullptr, id, MOD_NOREPEAT, vk)) registered.push_back(id);
            else qWarning() << "Cannot register media key" << Qt::hex << vk << "(error" << Qt::dec << GetLastError()
                            << "); another player may own it";
            ++id;
        }
        const bool ok = !registered.empty();
        ready.set_value(ok);
        if (!ok) {
            qWarning() << "No keyboard media keys could be registered";
            return;
        }
        try {
            BOOL r;
            while ((r = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
                if (msg.message == WM_HOTKEY) {
                    const UINT vk = HIWORD(msg.lParam);   // wParam is our id; lParam's high word is the VK
                    const QString a = actionFor(vk);
                    if (!a.isEmpty()) {
                        MediaKeys* owner = m_owner;
                        m_sink->post(a, kSourceHotkey, [owner](const QString& act) { emit owner->action(act); });
                    }
                } else if (msg.message == WM_QUIT) {
                    break;
                }
            }
        } catch (...) {
            qWarning() << "Media-hotkey thread failed";
        }
        for (int rid : registered) UnregisterHotKey(nullptr, rid);
    }

    std::shared_ptr<detail::ActionSink> m_sink;
    MediaKeys* m_owner;
    std::thread m_thread;
    std::atomic<DWORD> m_threadId{0};
};

#ifndef UNI_MK_NO_WINRT
// ---------------------------------------------------------------------------------------------
// SMTC thread
// ---------------------------------------------------------------------------------------------
namespace wm = winrt::Windows::Media;
namespace wss = winrt::Windows::Storage::Streams;

constexpr const wchar_t* kAumid = L"UniAudio.Player";

// Registers DisplayName/IconUri under HKCU\Software\Classes\AppUserModelId\<AUMID> so the flyout
// shows "UNI Audio" (current user only, no admin rights).
void registerAppIdentity(const std::wstring& iconPath) {
    HKEY key = nullptr;
    const std::wstring sub = std::wstring(L"Software\\Classes\\AppUserModelId\\") + kAumid;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    auto setStr = [&](const wchar_t* name, const std::wstring& v) {
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), DWORD((v.size() + 1) * sizeof(wchar_t)));
    };
    setStr(L"DisplayName", L"UNI Audio");
    if (!iconPath.empty()) setStr(L"IconUri", iconPath);
    RegCloseKey(key);
}

// Square, optionally rounded (real alpha) and optionally shrunk cover PNG (port of _style_cover).
// step 0..8 shrinks the picture inside a transparent canvas - this is how the sound reaction is shown
// (the media flyout cannot animate).  Pure QImage/QPainter, safe on any thread.
QByteArray styleCover(const QByteArray& data, bool rounded, int step) {
    QImage src = QImage::fromData(data);
    if (src.isNull()) return data;
    const int size = 256;
    src = src.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const int side = std::min(src.width(), src.height());
    src = src.copy((src.width() - side) / 2, (src.height() - side) / 2, side, side)
              .scaled(size, size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QImage img(size, size, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    {
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        if (rounded) {
            QPainterPath path;
            const double r = size * 0.17;
            path.addRoundedRect(QRectF(0, 0, size, size), r, r);
            p.setClipPath(path);
        }
        p.drawImage(0, 0, src);
    }
    if (step >= 0) {
        const double scale = 0.80 + 0.20 * std::max(0, std::min(8, step)) / 8.0;
        const int inner = std::max(8, static_cast<int>(size * scale));
        QImage shrunk = img.scaled(inner, inner, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        QImage canvas(size, size, QImage::Format_ARGB32_Premultiplied);
        canvas.fill(Qt::transparent);
        QPainter p(&canvas);
        p.drawImage((size - inner) / 2, (size - inner) / 2, shrunk);
        p.end();
        img = canvas;
    }
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

class SmtcThread {
public:
    SmtcThread(std::shared_ptr<detail::ActionSink> sink, MediaKeys* owner, std::wstring iconPng, std::wstring iconIco)
        : m_sink(std::move(sink)), m_owner(owner), m_iconPng(std::move(iconPng)), m_iconIco(std::move(iconIco)) {}
    ~SmtcThread() { stop(); }

    bool start() {
        std::promise<bool> ready;
        auto fut = ready.get_future();
        try {
            m_thread = std::thread([this, p = std::move(ready)]() mutable { run(std::move(p)); });
        } catch (const std::exception& e) {
            qWarning() << "Cannot start the SMTC thread:" << e.what();
            return false;
        }
        if (fut.wait_for(std::chrono::seconds(8)) != std::future_status::ready) return false;
        return fut.get();
    }

    void stop() {
        if (!m_thread.joinable()) return;
        { std::lock_guard<std::mutex> g(m_mutex); m_stop = true; }
        m_cv.notify_all();
        m_thread.join();
    }

    void setMetadata(const QString& title, const QString& artist, const QString& album, const QByteArray& cover) {
        std::lock_guard<std::mutex> g(m_mutex);
        m_title = title; m_artist = artist; m_album = album; m_cover = cover;
        m_metaDirty = true;
        m_cv.notify_all();
    }
    void setCoverStyle(bool rounded, int step) {
        std::lock_guard<std::mutex> g(m_mutex);
        if (rounded == m_round && step == m_step) return;
        m_round = rounded; m_step = step; m_styleDirty = true;
        m_cv.notify_all();
    }
    void setStatus(const QString& s) {
        std::lock_guard<std::mutex> g(m_mutex);
        m_status = s; m_statusDirty = true;
        m_cv.notify_all();
    }
    void setPosition(double pos, double dur) {
        std::lock_guard<std::mutex> g(m_mutex);
        m_pos = pos; m_dur = dur; m_posDirty = true;
        m_cv.notify_all();
    }

private:
    static QString actionFor(wm::SystemMediaTransportControlsButton b) {
        using B = wm::SystemMediaTransportControlsButton;
        switch (b) {
            // Play and Pause both toggle: headsets alternate them on their own idea of the state.
            case B::Play:
            case B::Pause: return QStringLiteral("toggle");
            case B::Stop: return QStringLiteral("stop");
            case B::Next: return QStringLiteral("next");
            case B::Previous: return QStringLiteral("previous");
            default: return {};
        }
    }

    wss::RandomAccessStreamReference buildThumbnail(const QByteArray& cover, bool rounded, int step) {
        QByteArray data = cover;
        const bool haveCover = !cover.isEmpty();
        if (!haveCover && !m_iconPng.empty()) {
            // No track cover -> the app icon, never an empty tile.
            QFile f(QString::fromStdWString(m_iconPng));
            if (f.open(QIODevice::ReadOnly)) data = f.readAll();
        }
        if (data.isEmpty()) return nullptr;
        if ((haveCover && rounded) || step >= 0) data = styleCover(data, haveCover && rounded, step);
        wss::InMemoryRandomAccessStream stream;
        wss::DataWriter writer(stream);
        const uint8_t* p = reinterpret_cast<const uint8_t*>(data.constData());
        writer.WriteBytes(winrt::array_view<const uint8_t>(p, p + data.size()));
        writer.StoreAsync().get();
        writer.FlushAsync().get();
        writer.DetachStream();
        stream.Seek(0);
        return wss::RandomAccessStreamReference::CreateFromStream(stream);
    }

    void run(std::promise<bool> ready) {
        bool apartment = false;
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            apartment = true;
        } catch (const winrt::hresult_error& e) {
            qWarning() << "SMTC: init_apartment failed" << Qt::hex << quint32(e.code().value);
            ready.set_value(false);
            return;
        }

        winrt::Windows::Media::Playback::MediaPlayer player{nullptr};
        wm::SystemMediaTransportControls smtc{nullptr};
        winrt::event_token token{};
        bool tokenSet = false;
        bool ok = false;
        try {
            try { registerAppIdentity(m_iconIco); } catch (...) {}
            player = winrt::Windows::Media::Playback::MediaPlayer();
            player.CommandManager().IsEnabled(false);   // else the player wires the buttons to itself
            smtc = player.SystemMediaTransportControls();
            smtc.IsEnabled(true);
            smtc.IsPlayEnabled(true);
            smtc.IsPauseEnabled(true);
            smtc.IsStopEnabled(true);
            smtc.IsNextEnabled(true);
            smtc.IsPreviousEnabled(true);
            auto updater = smtc.DisplayUpdater();
            updater.Type(wm::MediaPlaybackType::Music);
            updater.MusicProperties().Title(L"UNI Audio");
            updater.Update();
            smtc.PlaybackStatus(wm::MediaPlaybackStatus::Stopped);

            auto sink = m_sink;
            MediaKeys* owner = m_owner;
            token = smtc.ButtonPressed([sink, owner](wm::SystemMediaTransportControls const&,
                                                     wm::SystemMediaTransportControlsButtonPressedEventArgs const& args) {
                try {
                    const QString a = actionFor(args.Button());
                    if (!a.isEmpty())
                        sink->post(a, kSourceSmtc, [owner](const QString& act) { emit owner->action(act); });
                } catch (...) {}
            });
            tokenSet = true;
            ok = true;
            qInfo() << "Windows SMTC session registered (Bluetooth headset buttons)";
        } catch (const winrt::hresult_error& e) {
            qWarning().noquote() << "Windows SMTC unavailable - Bluetooth headset buttons may not work:"
                                 << QString::fromStdWString(e.message().c_str());
        } catch (const std::exception& e) {
            qWarning() << "Windows SMTC unavailable:" << e.what();
        } catch (...) {
            qWarning() << "Windows SMTC unavailable (unknown error)";
        }
        ready.set_value(ok);

        if (ok) {
            // Cover thumbnails are cached by content so identical covers are not rebuilt.
            QByteArray lastCover; bool haveCover = false;
            bool lastRound = true; int lastStep = -2;
            wss::RandomAccessStreamReference thumb{nullptr};
            for (;;) {
                QString title, artist, album, status;
                QByteArray cover;
                double pos = 0, dur = 0;
                bool meta, st, ps, sty;
                bool round = true; int step = -1;
                {
                    std::unique_lock<std::mutex> lk(m_mutex);
                    m_cv.wait(lk, [&] { return m_stop || m_metaDirty || m_statusDirty || m_posDirty || m_styleDirty; });
                    if (m_stop) break;
                    meta = m_metaDirty; st = m_statusDirty; ps = m_posDirty; sty = m_styleDirty;
                    m_metaDirty = m_statusDirty = m_posDirty = m_styleDirty = false;
                    round = m_round; step = m_step;
                    title = m_title; artist = m_artist; album = m_album; cover = m_cover; status = m_status;
                    pos = m_pos; dur = m_dur;
                }
                if (meta || sty) {
                    try {
                        if (!haveCover || cover != lastCover || round != lastRound || step != lastStep) {
                            try { thumb = buildThumbnail(cover, round, step); }
                            catch (const winrt::hresult_error& e) {
                                thumb = nullptr;
                                qWarning().noquote() << "SMTC cover could not be set:" << QString::fromStdWString(e.message().c_str());
                            }
                            lastCover = cover; haveCover = true; lastRound = round; lastStep = step;
                        }
                        auto up = smtc.DisplayUpdater();
                        up.Type(wm::MediaPlaybackType::Music);
                        auto props = up.MusicProperties();
                        props.Title(winrt::hstring(title.isEmpty() ? QStringLiteral("UNI Audio").toStdWString() : title.toStdWString()));
                        props.Artist(winrt::hstring(artist.toStdWString()));
                        props.AlbumTitle(winrt::hstring(album.toStdWString()));
                        up.Thumbnail(thumb);
                        up.Update();
                    } catch (const winrt::hresult_error& e) {
                        qDebug().noquote() << "SMTC metadata update failed:" << QString::fromStdWString(e.message().c_str());
                    } catch (...) {}
                }
                if (st) {
                    try {
                        smtc.PlaybackStatus(status == QLatin1String("playing") ? wm::MediaPlaybackStatus::Playing
                                            : status == QLatin1String("paused") ? wm::MediaPlaybackStatus::Paused
                                                                                 : wm::MediaPlaybackStatus::Stopped);
                    } catch (...) {}
                }
                if (ps && dur > 0) {
                    try {
                        using namespace std::chrono;
                        auto toTs = [](double s) { return winrt::Windows::Foundation::TimeSpan(duration_cast<winrt::Windows::Foundation::TimeSpan>(duration<double>(s < 0 ? 0 : s))); };
                        wm::SystemMediaTransportControlsTimelineProperties tl;
                        tl.StartTime(toTs(0));
                        tl.MinSeekTime(toTs(0));
                        tl.Position(toTs(pos > dur ? dur : pos));
                        tl.MaxSeekTime(toTs(dur));
                        tl.EndTime(toTs(dur));
                        smtc.UpdateTimelineProperties(tl);
                    } catch (...) {}
                }
            }
        }

        try { if (tokenSet) smtc.ButtonPressed(token); } catch (...) {}
        try { if (player) player.Close(); } catch (...) {}
        smtc = nullptr;
        player = nullptr;
        if (apartment) winrt::uninit_apartment();
        qInfo() << "Windows SMTC session closed";
    }

    std::shared_ptr<detail::ActionSink> m_sink;
    MediaKeys* m_owner;
    std::wstring m_iconPng, m_iconIco;
    std::thread m_thread;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_stop = false, m_metaDirty = false, m_statusDirty = false, m_posDirty = false, m_styleDirty = false;
    bool m_round = true;
    int m_step = -1;
    QString m_title, m_artist, m_album, m_status;
    QByteArray m_cover;
    double m_pos = 0, m_dur = 0;
};
#endif  // UNI_MK_NO_WINRT

}  // namespace

struct MediaKeys::Impl {
    std::shared_ptr<detail::ActionSink> sink;
    std::unique_ptr<HotkeyThread> hotkeys;
#ifndef UNI_MK_NO_WINRT
    std::unique_ptr<SmtcThread> smtc;
#endif
    bool running = false;
};

MediaKeys::MediaKeys(QObject* parent) : QObject(parent), d(new Impl) {
    d->sink = std::make_shared<detail::ActionSink>(this);
}

MediaKeys::~MediaKeys() {
    stop();
    if (d && d->sink) d->sink->detach();
}

bool MediaKeys::start() {
    if (d->running) return true;
    d->sink->attach(this);
    bool any = false;
    try {
        d->hotkeys = std::make_unique<HotkeyThread>(d->sink, this);
        if (d->hotkeys->start()) any = true;
        else d->hotkeys.reset();
    } catch (const std::exception& e) {
        qWarning() << "Hotkey media keys failed:" << e.what();
        d->hotkeys.reset();
    }
#ifndef UNI_MK_NO_WINRT
    try {
        const std::wstring png = uni::icons::appIconPath().toStdWString();
        const std::wstring ico = uni::icons::appIconIcoPath().toStdWString();
        d->smtc = std::make_unique<SmtcThread>(d->sink, this, png, ico);
        if (d->smtc->start()) any = true;
        else d->smtc.reset();   // joins the thread; hotkeys are unaffected
    } catch (const std::exception& e) {
        qWarning() << "SMTC media keys failed:" << e.what();
        d->smtc.reset();
    } catch (...) {
        qWarning() << "SMTC media keys failed";
        d->smtc.reset();
    }
#endif
    d->running = any;
    return any;
}

void MediaKeys::stop() {
    if (!d) return;
    d->sink->detach();                 // no more deliveries to a stopping object
    d->hotkeys.reset();                // PostThreadMessage(WM_QUIT) + join
#ifndef UNI_MK_NO_WINRT
    d->smtc.reset();
#endif
    d->running = false;
}

void MediaKeys::setMetadata(const QString& title, const QString& artist, const QString& album, const QByteArray& coverPng) {
#ifndef UNI_MK_NO_WINRT
    if (d->smtc) d->smtc->setMetadata(title, artist, album, coverPng);
#else
    Q_UNUSED(title) Q_UNUSED(artist) Q_UNUSED(album) Q_UNUSED(coverPng)
#endif
}

void MediaKeys::setCoverStyle(bool rounded, int step) {
#ifndef UNI_MK_NO_WINRT
    if (d->smtc) d->smtc->setCoverStyle(rounded, step);
#else
    Q_UNUSED(rounded) Q_UNUSED(step)
#endif
}

void MediaKeys::setStatus(const QString& status) {
#ifndef UNI_MK_NO_WINRT
    if (d->smtc) d->smtc->setStatus(status);
#else
    Q_UNUSED(status)
#endif
}

void MediaKeys::setPosition(double pos, double duration) {
#ifndef UNI_MK_NO_WINRT
    if (d->smtc) d->smtc->setPosition(pos, duration);
#else
    Q_UNUSED(pos) Q_UNUSED(duration)
#endif
}

}  // namespace uni
