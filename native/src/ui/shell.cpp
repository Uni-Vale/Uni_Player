#include "shell.h"

#include <uniwindow/app.h>
#include <utility>

#include "bridge.h"
#include "common/i18n.h"
#include "common/log_setup.h"
#include "file_dialogs.h"

namespace uni {

using i18n::tr;

namespace {

// Shell strings the player words in its own way (keys are the shell's own).
const std::pair<const char*, const char*> kWording[] = {
    {"Закрыть", "Закрыть UI (воспроизведение продолжится)"},
    {"Прозрачность", "Прозрачность окна"},
    {"Плотность стекла", "Степень прозрачности"},
    {"Размытие фона", "Размытие фона по обложке"},
    {"Скруглённые углы", "Скруглённые углы окна"},
    {"Анимации", "Анимации интерфейса"},
    {"Дымка", "Свечение обложки"},
    {"Рассеяние", "Рассеяние света"},
    {"Кромка", "Блеск края"},
    {"Дрейф", "Дрейф дымки"},
    {"Вуаль", "Подложка под текст"},
    {"Отпустите, чтобы открыть", "Отпустите, чтобы играть"},
};

const std::pair<const char*, const char*> kHints[] = {
    {"drop", "Файлы и папки · аудио и видео (только звуковая дорожка)"},
    {"glass", "Выключите, чтобы окно было полностью непрозрачным"},
    {"glass_opacity", "Чем больше значение, тем плотнее фон окна"},
    {"blur", "Размытая обложка за интерфейсом (нужна прозрачность)"},
    {"rounded", "Выключите, если рамка вашего оконного менеджера скруглена иначе"},
    {"animations", "Выключите, чтобы все переходы и эффекты происходили мгновенно"},
    {"aero_haze", "Насколько сильно размытая обложка окрашивает и подсвечивает тело окна"},
    {"aero_scatter", "Яркость голубого света по краям и мягких свечений внутри"},
    {"aero_warmth", "От холодного голубого (0%) к тёплому янтарному (100%)"},
    {"aero_grain", "Мелкая текстура по краям окна, как на срезе аэрогеля"},
    {"aero_blur", "Насколько сильно размыта обложка в теле окна"},
    {"aero_rim", "Яркость светлой кромки и верхней грани окна"},
    {"aero_shine", "Сила медленного светового блика; 0 — выключен"},
    {"aero_flow", "Скорость смещения дымки; 0 — неподвижна (меньше нагрузка на GPU)"},
    {"aero_veil", "Затемнение под элементами для читаемости"},
};

const QStringList kFlags{"glass", "blur", "rounded", "animations"};
const QStringList kNumbers{"glass_opacity", "aero_haze", "aero_scatter", "aero_warmth", "aero_grain",
                           "aero_blur", "aero_rim", "aero_shine", "aero_flow", "aero_veil"};

}  // namespace

QVariantMap shellStrings() {
    QVariantMap table = i18n::language() == QLatin1String("en") ? i18n::translations() : QVariantMap{};
    for (const auto& [key, value] : kWording) table.insert(QString::fromUtf8(key), tr(value));
    for (const auto& [key, value] : kHints) table.insert(QStringLiteral("hint:") + key, tr(value));
    if (security::isLowIntegrity())
        table.insert(QStringLiteral("Нельзя создать файл в этой папке"), tr(security::kLowIntegrityHelp));
    return table;
}

void addWindowOptions(App& app) {
    struct Option { const char* key; QStringList features; const char* label; bool fallback; };
    const QList<Option> options{
        {"always_on_top", {"always_on_top"}, "Поверх всех окон", false},
        {"resizable", {"resizable_width", "resizable_height"}, "Изменение размера окна", true},
        {"movable", {"movable"}, "Перетаскивание окна за заголовок", true},
        {"maximizable", {"maximizable"}, "Разворачивание на весь экран", true},
#ifdef _WIN32
        {"snap", {"snap"}, "Прилипание и системные анимации Windows", true},
#endif
    };
    app.addSection("Окно");
    for (const Option& option : options) {
        const auto apply = [&app, names = option.features](bool value) {
            for (const QString& name : names) app.features().set(name, value);
        };
        app.addSwitch(option.key, option.label, option.fallback, apply);
        apply(app.value(option.key).toBool());
    }
    app.addButton("Полный экран (F11)", [&app] { app.toggleFullscreen(); });
}

TitleBar::TitleBar(App& app, UiBridge& bridge, FileDialogs& dialogs, QObject* parent)
    : QObject(parent), m_app(app), m_bridge(bridge) {
    m_buttons = {
        {app.titleButton("plus", {}, [&dialogs] { dialogs.browseFiles(); }), "Открыть файлы (Ctrl+O)"},
        {app.titleButton("folder", {}, [&dialogs] { dialogs.browseFolder(); }), "Добавить папку"},
        {app.titleButton("download", {}, [&dialogs] { dialogs.browseExport(); }),
         "Сохранить трек с текущей скоростью и эффектами…"},
    };
    connect(&bridge, &UiBridge::languageChanged, this, &TitleBar::retranslate);
    connect(&bridge, &UiBridge::connectedChanged, this, &TitleBar::refresh);
    connect(&bridge, &UiBridge::playerChanged, this, &TitleBar::refresh);
    connect(&bridge, &UiBridge::exportChanged, this, &TitleBar::refresh);
    retranslate();
    refresh();
}

void TitleBar::retranslate() {
    for (const auto& [action, tooltip] : std::as_const(m_buttons)) action->setTooltip(i18n::tr(tooltip));
    m_app.setStrings(shellStrings());
}

void TitleBar::refresh() {
    m_buttons[2].first->setEnabled(m_bridge.connected() && !m_bridge.player().value("track").toMap().isEmpty() &&
                                   m_bridge.exportInfo().value("state").toString() != QLatin1String("running"));
}

ViewSync::ViewSync(App& app, UiBridge& bridge, QObject* parent) : QObject(parent), m_app(app), m_bridge(bridge) {
    m_timer.setSingleShot(true);
    m_timer.setInterval(200);
    connect(&m_timer, &QTimer::timeout, this, &ViewSync::flush);
    connect(&bridge, &UiBridge::playerChanged, this, &ViewSync::pull);
    connect(&bridge, &UiBridge::connectedChanged, this, [this] { m_seen.clear(); });
    app.onView([this](const QString& key, const QVariant& value) { push(key, value); });
}

void ViewSync::pull() {
    if (!m_bridge.connected()) return;
    const QVariantMap config = m_bridge.player().value("app").toMap();
    for (const QString& key : QStringList{"ui_style"} + kFlags + kNumbers) {
        if (config.contains(key) && !m_pending.contains(key) && m_seen.value(key) != config.value(key)) {
            m_seen.insert(key, config.value(key));
            m_app.setView(key, config.value(key));
        }
    }
}

void ViewSync::push(const QString& key, const QVariant& value) {
    if (key == QLatin1String("ui_style")) {
        m_bridge.setUiStyle(value.toString());
    } else if (kFlags.contains(key)) {
        m_bridge.setAppFlag(key, value.toBool());
    } else if (kNumbers.contains(key)) {   // sliders: send once the drag settles
        m_pending.insert(key, value.toDouble());
        m_timer.start();
    }
}

void ViewSync::flush() {
    const QVariantMap pending = std::exchange(m_pending, {});
    for (auto it = pending.begin(); it != pending.end(); ++it) {
        if (it.key() == QLatin1String("glass_opacity")) m_bridge.setGlassOpacity(it.value().toDouble());
        else m_bridge.setStyleParam(it.key(), it.value().toDouble());
    }
}

}  // namespace uni
