#include "backend_app.h"

#include <QAction>
#include <QApplication>
#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLockFile>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPointer>
#include <QProcess>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>

#include "common/constants.h"
#include "common/i18n.h"
#include "common/icons.h"
#include "common/json_util.h"
#include "common/log_setup.h"
#include "common/paths.h"
#include "common/styles.h"
#include "controller.h"
#include "ipc_server.h"
#include "media_keys.h"
#include "winshell.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace uni {

using i18n::tr;

namespace {

std::atomic<int> g_signal{0};
extern "C" void onSignal(int sig) { g_signal = sig; }

const char* kMenuStyle =
    "QMenu { background: #181D27; border: 1px solid #2E3647; border-radius: 12px; padding: 6px; }"
    "QMenu::item { color: #F4F7FC; padding: 8px 18px; border-radius: 8px; margin: 1px 2px; }"
    "QMenu::item:selected { background: #2A3345; }"
    "QMenu::separator { height: 1px; background: #2A3242; margin: 5px 8px; }";

void launchUi() {
#ifdef _WIN32
    const QString exe = QStringLiteral("uni_audio_ui.exe");
#else
    const QString exe = QStringLiteral("uni_audio_ui");
#endif
    const QString path = QDir(QCoreApplication::applicationDirPath()).filePath(exe);
    if (!QFileInfo::exists(path)) {
        qWarning().noquote() << "UI executable not found:" << path;
        return;
    }
    if (!QProcess::startDetached(path, {}, QCoreApplication::applicationDirPath()))
        qWarning() << "Could not start UI process (startDetached returned false)";
}

QByteArray dataUrlBytes(const QString& url) {
    const int comma = url.indexOf(u',');
    if (!url.startsWith(QLatin1String("data:")) || comma < 0) return {};
    return QByteArray::fromBase64(url.mid(comma + 1).toLatin1());
}

QIcon glyphIcon(const QString& kind, int size = 22) {
    QPixmap pix(size * 2, size * 2);
    pix.fill(Qt::transparent);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor("#F4F7FC"));
    const double s = size * 2;
    auto poly = [&](std::initializer_list<QPointF> pts) {
        QPolygonF poly;
        for (const QPointF& q : pts) poly << QPointF(q.x() * s, q.y() * s);
        p.drawPolygon(poly);
    };
    if (kind == "play") poly({{0.30, 0.20}, {0.80, 0.50}, {0.30, 0.80}});
    else if (kind == "pause") {
        p.drawRoundedRect(QRectF(0.26 * s, 0.2 * s, 0.17 * s, 0.6 * s), 2, 2);
        p.drawRoundedRect(QRectF(0.57 * s, 0.2 * s, 0.17 * s, 0.6 * s), 2, 2);
    } else if (kind == "next") {
        poly({{0.22, 0.24}, {0.60, 0.50}, {0.22, 0.76}});
        p.drawRoundedRect(QRectF(0.66 * s, 0.24 * s, 0.11 * s, 0.52 * s), 2, 2);
    } else if (kind == "prev") {
        poly({{0.78, 0.24}, {0.40, 0.50}, {0.78, 0.76}});
        p.drawRoundedRect(QRectF(0.23 * s, 0.24 * s, 0.11 * s, 0.52 * s), 2, 2);
    }
    p.end();
    return QIcon(pix);
}

// Media card for the tray menu (flyout style): cover, title, artist, prev/play/next.
class TrayCard : public QWidget {
public:
    TrayCard(std::function<void()> prev, std::function<void()> toggle, std::function<void()> next) {
        setFixedWidth(272);
        setStyleSheet("background: transparent;");
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(10, 8, 10, 6);
        root->setSpacing(8);
        auto* head = new QHBoxLayout;
        head->setSpacing(10);
        auto* texts = new QVBoxLayout;
        texts->setSpacing(2);
        m_app = new QLabel(kAppName);
        m_app->setStyleSheet("color:#8A95A8; font-size:10px;");
        m_title = new QLabel;
        m_title->setStyleSheet("color:#F4F7FC; font-size:14px; font-weight:600;");
        m_title->setWordWrap(true);
        m_artist = new QLabel;
        m_artist->setStyleSheet("color:#A9B3C4; font-size:12px;");
        texts->addWidget(m_app);
        texts->addWidget(m_title);
        texts->addWidget(m_artist);
        texts->addStretch(1);
        head->addLayout(texts, 1);
        m_cover = new QLabel;
        m_cover->setFixedSize(64, 64);
        head->addWidget(m_cover, 0, Qt::AlignTop);
        root->addLayout(head);
        auto* row = new QHBoxLayout;
        row->setSpacing(10);
        row->addStretch(1);
        m_prev = button("prev", std::move(prev));
        m_play = button("play", std::move(toggle));
        m_next = button("next", std::move(next));
        for (auto* b : {m_prev, m_play, m_next}) row->addWidget(b);
        row->addStretch(1);
        root->addLayout(row);
        setCover({});
    }
    void setPlaying(bool playing) {
        if (playing == m_playing) return;
        m_playing = playing;
        m_play->setIcon(glyphIcon(playing ? "pause" : "play"));
    }
    void setInfo(const QString& title, const QString& artist) {
        m_title->setText(title);
        m_artist->setText(artist);
        m_artist->setVisible(!artist.isEmpty());
    }
    void setCover(const QString& dataUrl) {
        if (m_coverSet && dataUrl == m_coverKey) return;
        m_coverSet = true;
        m_coverKey = dataUrl;
        QPixmap pix;
        const QByteArray bytes = dataUrlBytes(dataUrl);
        if (!bytes.isEmpty()) pix.loadFromData(bytes);
        const int side = 64;
        const qreal dpr = std::max<qreal>(1.0, devicePixelRatioF());
        const int px = qRound(side * dpr);
        QPixmap out(px, px);
        out.setDevicePixelRatio(dpr);
        out.fill(Qt::transparent);
        QPainter painter(&out);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        QPainterPath path;
        path.addRoundedRect(QRectF(0, 0, side, side), 8, 8);
        painter.setClipPath(path);
        if (pix.isNull()) {
            QPixmap mark(icons::appIconPath());
            if (mark.isNull()) painter.fillRect(QRectF(0, 0, side, side), QColor("#141C29"));
            else {
                mark = mark.scaled(px, px, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                painter.drawPixmap(QRectF(0, 0, side, side), mark, QRectF(0, 0, px, px));
            }
        } else {
            pix = pix.scaled(px, px, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
            painter.drawPixmap(QRectF(0, 0, side, side), pix,
                               QRectF((pix.width() - px) / 2.0, (pix.height() - px) / 2.0, px, px));
        }
        painter.end();
        m_cover->setPixmap(out);
    }

private:
    QToolButton* button(const QString& kind, std::function<void()> slot) {
        auto* b = new QToolButton;
        b->setIcon(glyphIcon(kind));
        b->setIconSize(QSize(22, 22));
        b->setFixedSize(40, 32);
        b->setCursor(Qt::PointingHandCursor);
        b->setStyleSheet("QToolButton { background:#242B3A; border:none; border-radius:10px; }"
                         "QToolButton:hover { background:#323C50; }"
                         "QToolButton:pressed { background:#3B4760; }");
        QObject::connect(b, &QToolButton::clicked, b, [slot = std::move(slot)] { slot(); });
        return b;
    }
    QLabel *m_app, *m_title, *m_artist, *m_cover;
    QToolButton *m_prev, *m_play, *m_next;
    QString m_coverKey;
    bool m_coverSet = false, m_playing = false;
};

class TrayController : public QObject {
public:
    TrayController(BackendController* ctl, std::function<void()> onQuit) : m_ctl(ctl) {
        m_lang = i18n::language();
        m_tray = new QSystemTrayIcon(QIcon(icons::appIconPath()), this);
        m_tray->setToolTip(kAppName);
        m_menu = new QMenu;
        m_menu->setStyleSheet(kMenuStyle);
#ifdef _WIN32
        m_menu->setWindowFlags(m_menu->windowFlags() | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
        m_menu->setAttribute(Qt::WA_TranslucentBackground, true);
#endif
        m_card = new TrayCard([this] { guarded([this] { m_ctl->previous(); }); },
                              [this] { guarded([this] { m_ctl->toggle(); }); },
                              [this] { guarded([this] { m_ctl->next(false); }); });
        auto* cardAction = new QWidgetAction(m_menu);
        cardAction->setDefaultWidget(m_card);
        m_menu->addAction(cardAction);
        m_menu->addSeparator();
        m_open = m_menu->addAction(QString(), [] { launchUi(); });
        m_menu->addSeparator();
        m_quit = m_menu->addAction(QString(), std::move(onQuit));
        retranslate();
        m_tray->setContextMenu(m_menu);
        connect(m_tray, &QSystemTrayIcon::activated, this, [](QSystemTrayIcon::ActivationReason r) {
            if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick) launchUi();
        });
        m_tray->show();
        refresh();
    }
    ~TrayController() override { delete m_menu; }

    void refresh() {
        if (m_lang != i18n::language()) { m_lang = i18n::language(); retranslate(); }
        const TraySummary sum = m_ctl->traySummary();
        const QJsonObject card = m_ctl->trayCard();
        const QString status = sum.status;
        const QString label = status == "playing" ? tr("Играет")
                              : status == "paused" ? tr("На паузе")
                              : status == "loading" ? tr("Открывается")
                              : status == "idle" ? tr("Остановлено")
                              : status == "ended" ? tr("Завершено")
                              : status == "error" ? tr("Ошибка") : status;
        const QString text = sum.title + "\n" + label;
        if (text != m_lastText) {
            m_lastText = text;
            m_card->setInfo(sum.title.isEmpty() ? tr("Ничего не играет") : sum.title, card.value("artist").toString());
            m_tray->setToolTip(QString(kAppName) + "\n" + sum.title + "\n" + label);
        }
        if (sum.playing != m_wasPlaying) {
            m_wasPlaying = sum.playing;
        }
        m_card->setPlaying(sum.playing);
        m_card->setCover(card.value("cover").toString());
        m_tray->setVisible(m_shown);
    }
    void setShown(bool shown) { m_shown = shown; m_tray->setVisible(shown); }
    bool isVisible() const { return m_tray->isVisible(); }
    void hide() { m_tray->hide(); }

private:
    void guarded(const std::function<void()>& fn) {
        try { fn(); } catch (const std::exception& e) { qWarning().noquote() << "Tray action failed:" << e.what(); }
    }
    void retranslate() {
        m_open->setText(tr("Открыть плеер"));
        m_quit->setText(tr("Выход"));
        m_lastText.clear();
    }
    BackendController* m_ctl;
    QSystemTrayIcon* m_tray = nullptr;
    QMenu* m_menu = nullptr;
    TrayCard* m_card = nullptr;
    QAction *m_open, *m_quit;
    QString m_lang, m_lastText;
    bool m_shown = true, m_wasPlaying = false;
};

class BackendApplication : public QObject {
public:
    explicit BackendApplication(const BackendOptions& o) : m_opt(o), m_mediaKeysAllowed(o.enableMediaKeys) {
        winshell::setProcessAppId();
    }
    int run(QCoreApplication* app, bool trayPossible);

private:
    void tick();
    void applyAppSettings();
    void syncMediaKeys();
    void handleMediaAction(const QString& action);
    void quit();
    void cleanup();

    BackendOptions m_opt;
    bool m_mediaKeysAllowed;
    QCoreApplication* m_app = nullptr;
    std::unique_ptr<QLockFile> m_lock;
    std::unique_ptr<BackendController> m_ctl;
    std::unique_ptr<IpcServer> m_ipc;
    std::unique_ptr<TrayController> m_tray;
    std::unique_ptr<MediaKeys> m_mk;
    QTimer m_timer, m_signalTimer;
    int m_appliedVersion = -1;
    bool m_quitting = false;
    QString m_mkTitle, m_mkArtist, m_mkAlbum, m_mkCover, m_mkStatus;
    double m_mkLastPos = -100.0;
    bool m_smtcRound = true, m_smtcPulse = false;
    double m_pulseLevel = 0.0;
    int m_pulseStep = 8;
    std::chrono::steady_clock::time_point m_lastPulse{};
};

int BackendApplication::run(QCoreApplication* app, bool trayPossible) {
    m_app = app;
    app->setApplicationName(kAppName);
    app->setApplicationVersion(kAppVersion);
    if (auto* gui = qobject_cast<QApplication*>(app)) {
        gui->setApplicationDisplayName(kAppName);
        gui->setQuitOnLastWindowClosed(false);
    }
    qInfo().noquote() << QStringLiteral("Backend starting: pid=%1 platform=%2 tray_available=%3 integrity=%4")
                             .arg(QCoreApplication::applicationPid())
                             .arg(qApp ? QGuiApplication::platformName() : QStringLiteral("?"))
                             .arg(trayPossible ? QSystemTrayIcon::isSystemTrayAvailable() : false)
                             .arg(security::integrityLevel());

    const QString lockPath = paths::backendLockPath();
    m_lock = std::make_unique<QLockFile>(lockPath);
    m_lock->setStaleLockTime(30000);   // a crashed backend's lock is recovered by Qt (dead pid / old mtime)
    if (!m_lock->tryLock(0)) {
        qCritical().noquote() << "Backend lock not acquired:" << describeLockFailure(*m_lock, lockPath);
        return 2;
    }

    m_ctl = std::make_unique<BackendController>();
    try {
        m_ctl->start();
    } catch (const std::exception& e) {
        qCritical().noquote() << "Could not start audio engine:" << e.what();
        cleanup();
        return 1;
    }

    m_ipc = std::make_unique<IpcServer>(m_ctl.get());
    if (!m_ipc->listen()) {
        qCritical().noquote() << "Backend cannot start:" << m_ipc->startupError();
        cleanup();
        return 1;
    }

    if (trayPossible && QSystemTrayIcon::isSystemTrayAvailable()) {
        try {
            m_tray = std::make_unique<TrayController>(m_ctl.get(), [this] { quit(); });
        } catch (const std::exception& e) {
            qCritical().noquote() << "System tray initialization failed; continuing headless:" << e.what();
        }
    } else if (trayPossible) {
        qWarning() << "System tray is not available; backend will run without one";
    }
    applyAppSettings();
    winshell::ensureShortcutAsync();
    if (m_tray) qInfo() << "Tray icon visible=" << m_tray->isVisible();

    m_timer.setInterval(50);
    connect(&m_timer, &QTimer::timeout, this, [this] { tick(); });
    m_timer.start();

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    m_signalTimer.setInterval(200);
    connect(&m_signalTimer, &QTimer::timeout, this, [this] { if (g_signal.exchange(0)) quit(); });
    m_signalTimer.start();

    qInfo().noquote() << QStringLiteral("Backend ready (pid=%1, tray=%2)").arg(QCoreApplication::applicationPid()).arg(m_tray ? "true" : "false");
    const int code = app->exec();
    cleanup();
    return code;
}

void BackendApplication::tick() {
    if (!m_ctl || !m_ipc) return;
    try {
        m_ctl->pump();
        applyAppSettings();
        syncMediaKeys();
        for (const CommandResult& r : m_ctl->processCommands()) m_ipc->sendAck(r.cmd, r.requestId, r.ok, r.message);
        if (m_tray) m_tray->refresh();
        if (m_ctl->shutdownRequested()) {
            qInfo() << "Shutdown requested by UI";
            quit();
        }
    } catch (const std::exception& e) {
        qCritical().noquote() << "Backend timer tick failed:" << e.what();
    }
}

void BackendApplication::applyAppSettings() {
    if (!m_ctl) return;
    const auto [version, app] = m_ctl->appSettings();
    if (version == m_appliedVersion) return;
    m_appliedVersion = version;
    if (m_tray) m_tray->setShown(json::getBool(app, "tray", true));
    {
        const QJsonObject styled = styles::effectiveApp(app);
        m_smtcRound = json::getBool(styled, "smtc_round", true);
        m_smtcPulse = json::getBool(styled, "smtc_pulse", false);
        m_pulseStep = 8;
    }
    const bool want = json::getBool(app, "media_keys", true) && m_mediaKeysAllowed;
    if (want && !m_mk) {
        try {
            m_mk = std::make_unique<MediaKeys>();
            connect(m_mk.get(), &MediaKeys::action, this, [this](const QString& a) { handleMediaAction(a); });
            if (!m_mk->start()) qWarning() << "Media keys could not be registered";
            m_mkTitle = m_mkStatus = QStringLiteral("\x01");   // force a first push
            m_mkLastPos = -100.0;
        } catch (const std::exception& e) {
            qCritical().noquote() << "Media-key initialization failed; continuing without it:" << e.what();
            m_mk.reset();
        }
    } else if (!want && m_mk) {
        m_mk->stop();
        m_mk.reset();
    }
}

void BackendApplication::syncMediaKeys() {
    if (!m_mk || !m_ctl) return;
    const QJsonObject info = m_ctl->mediaInfo();
    const QString title = info.value("title").toString(), artist = info.value("artist").toString(),
                  album = info.value("album").toString(), cover = info.value("cover").toString();
    if (title != m_mkTitle || artist != m_mkArtist || album != m_mkAlbum || cover != m_mkCover) {
        m_mkTitle = title; m_mkArtist = artist; m_mkAlbum = album; m_mkCover = cover;
        m_mk->setMetadata(title, artist, album, dataUrlBytes(cover));
    }
    const QJsonObject tr_ = m_ctl->engine().snapshotTransport();
    const QString st = tr_.value("status").toString();
    const QString status = (st == "playing" || st == "loading") ? "playing" : st == "paused" ? "paused" : "stopped";
    const double pos = json::getDouble(tr_, "position"), dur = json::getDouble(tr_, "duration");
    const bool statusChanged = status != m_mkStatus;
    if (statusChanged) { m_mkStatus = status; m_mk->setStatus(status); }
    {
        // Flyout cover: rounded corners + sound reaction (fast attack, slow release, 8 quantised steps, 0.12 s).
        int step = -1;
        if (m_smtcPulse) {
            if (status != "playing") { m_pulseStep = 8; step = 8; }
            else {
                const auto now = std::chrono::steady_clock::now();
                if (now - m_lastPulse >= std::chrono::milliseconds(120)) {
                    m_lastPulse = now;
                    const double raw = m_ctl->rawLevel();
                    m_pulseLevel = raw > m_pulseLevel ? raw : m_pulseLevel * 0.7 + raw * 0.3;
                    m_pulseStep = static_cast<int>(std::lround(std::max(0.0, std::min(1.0, m_pulseLevel)) * 8));
                }
                step = m_pulseStep;
            }
        }
        m_mk->setCoverStyle(m_smtcRound, step);
    }
    if (statusChanged || std::fabs(pos - m_mkLastPos) >= 1.0 || pos < m_mkLastPos) {
        m_mkLastPos = pos;
        m_mk->setPosition(pos, dur);
    }
}

void BackendApplication::handleMediaAction(const QString& action) {
    if (!m_ctl) return;
    try {
        if (action == "toggle") m_ctl->toggle();
        else if (action == "play") m_ctl->play();
        else if (action == "pause") m_ctl->pause();
        else if (action == "stop") m_ctl->stop();
        else if (action == "next") m_ctl->next(false);
        else if (action == "previous") m_ctl->previous();
        else qDebug().noquote() << "Ignoring unknown media action" << action;
    } catch (const std::exception& e) {
        qCritical().noquote() << "Media action" << action << "failed:" << e.what();
    }
}

void BackendApplication::quit() {
    if (!m_app || m_quitting) return;
    m_quitting = true;
    if (m_ipc && m_ipc->uiConnected()) {
        m_ipc->sendNotification("backend_exit", QString());
        m_ipc->flushUi(300);
        QTimer::singleShot(350, m_app, &QCoreApplication::quit);   // let the message reach the UI
    } else {
        m_app->quit();
    }
}

void BackendApplication::cleanup() {
    m_timer.stop();
    m_signalTimer.stop();
    if (m_tray) { m_tray->hide(); m_tray.reset(); }
    if (m_mk) { m_mk->stop(); m_mk.reset(); }
    if (m_ipc) { m_ipc->stop(); m_ipc.reset(); }
    if (m_ctl) { m_ctl->close(); m_ctl.reset(); }     // watcher -> decoder/PortAudio -> settings
    if (m_lock) { m_lock->unlock(); m_lock.reset(); }
    qInfo() << "Backend stopped";
}

}  // namespace

bool parseBackendArgs(int argc, char** argv, BackendOptions& out, int& exitCode) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (!std::strcmp(a, "--no-tray")) out.enableTray = false;
        else if (!std::strcmp(a, "--no-media-keys")) out.enableMediaKeys = false;
        else if (!std::strcmp(a, "--verbose")) out.verbose = true;
        else if (!std::strcmp(a, "--version")) {
            std::printf("uni_audio_backend %s\n", kAppVersion.toUtf8().constData());
            exitCode = 0;
            return false;
        } else if (!std::strcmp(a, "-h") || !std::strcmp(a, "--help")) {
            std::printf("usage: uni_audio_backend [--no-tray] [--no-media-keys] [--verbose] [--version]\n"
                        "  --no-tray        run without a system tray icon\n"
                        "  --no-media-keys  do not register headset media buttons (for diagnostics)\n"
                        "  --verbose        enable debug logging\n");
            exitCode = 0;
            return false;
        } else {
            std::fprintf(stderr, "uni_audio_backend: error: unrecognized argument: %s\n", a);
            exitCode = 2;
            return false;
        }
    }
    return true;
}

int runBackend(int argc, char** argv, const BackendOptions& options) {
    setupLogging("uni_audio.backend", paths::backendLogPath(), options.verbose);
    bool tray = options.enableTray;
#if !defined(_WIN32) && !defined(Q_OS_MACOS)
    if (tray && qEnvironmentVariableIsEmpty("DISPLAY") && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY") &&
        qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qWarning() << "No graphical session detected: running without tray";
        tray = false;
    }
#endif
    int fakeArgc = 1;
    char* fakeArgv[] = {argc > 0 ? argv[0] : const_cast<char*>("uni_audio_backend"), nullptr};
    std::unique_ptr<QCoreApplication> app;
    if (tray) app = std::make_unique<QApplication>(fakeArgc, fakeArgv);
    else app = std::make_unique<QCoreApplication>(fakeArgc, fakeArgv);
    qInfo().noquote() << QStringLiteral("Starting %1 %2 | pid %3").arg(kAppName, kAppVersion).arg(QCoreApplication::applicationPid());
    BackendApplication backend(options);
    return backend.run(app.get(), tray);
}

}  // namespace uni
