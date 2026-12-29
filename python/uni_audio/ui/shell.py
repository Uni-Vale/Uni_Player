"""What the player adds to the Uni_GUI shell: title buttons, window options,
its wording (ru / en) and the sync of the "window look" with the backend.
"""
from __future__ import annotations

import os
from typing import Any

from PySide6.QtCore import QObject, QTimer

from ..i18n import get_language, tr, translations
from ..security import LOW_INTEGRITY_HELP, is_low_integrity

# Shell strings the player words in its own way (keys are the shell's own).
_WORDING = {
    "Закрыть": "Закрыть UI (воспроизведение продолжится)",
    "Прозрачность": "Прозрачность окна",
    "Плотность стекла": "Степень прозрачности",
    "Размытие фона": "Размытие фона по обложке",
    "Скруглённые углы": "Скруглённые углы окна",
    "Анимации": "Анимации интерфейса",
    "Дымка": "Свечение обложки",
    "Рассеяние": "Рассеяние света",
    "Кромка": "Блеск края",
    "Дрейф": "Дрейф дымки",
    "Вуаль": "Подложка под текст",
    "Отпустите, чтобы открыть": "Отпустите, чтобы играть",
}
_HINTS = {
    "drop": "Файлы и папки · аудио и видео (только звуковая дорожка)",
    "glass": "Выключите, чтобы окно было полностью непрозрачным",
    "glass_opacity": "Чем больше значение, тем плотнее фон окна",
    "blur": "Размытая обложка за интерфейсом (нужна прозрачность)",
    "rounded": "Выключите, если рамка вашего оконного менеджера скруглена иначе",
    "animations": "Выключите, чтобы все переходы и эффекты происходили мгновенно",
    "aero_haze": "Насколько сильно размытая обложка окрашивает и подсвечивает тело окна",
    "aero_scatter": "Яркость голубого света по краям и мягких свечений внутри",
    "aero_warmth": "От холодного голубого (0%) к тёплому янтарному (100%)",
    "aero_grain": "Мелкая текстура по краям окна, как на срезе аэрогеля",
    "aero_blur": "Насколько сильно размыта обложка в теле окна",
    "aero_rim": "Яркость светлой кромки и верхней грани окна",
    "aero_shine": "Сила медленного светового блика; 0 — выключен",
    "aero_flow": "Скорость смещения дымки; 0 — неподвижна (меньше нагрузка на GPU)",
    "aero_veil": "Затемнение под элементами для читаемости",
}

# (feature names, label, default): the window options of the "Окно" section.
_WINDOW_OPTIONS = [
    ("always_on_top", ("always_on_top",), "Поверх всех окон", False),
    ("resizable", ("resizable_width", "resizable_height"), "Изменение размера окна", True),
    ("movable", ("movable",), "Перетаскивание окна за заголовок", True),
    ("maximizable", ("maximizable",), "Разворачивание на весь экран", True),
]
if os.name == "nt":
    _WINDOW_OPTIONS.append(("snap", ("snap",), "Прилипание и системные анимации Windows", True))


def shell_strings() -> dict[str, str]:
    table = translations() if get_language() == "en" else {}
    table.update({key: tr(value) for key, value in _WORDING.items()})
    table.update({f"hint:{key}": tr(value) for key, value in _HINTS.items()})
    if is_low_integrity():
        table["Нельзя создать файл в этой папке"] = tr(LOW_INTEGRITY_HELP)
    return table


def add_window_options(app: Any) -> None:
    def apply(names: tuple[str, ...], value: bool) -> None:
        for name in names:
            setattr(app.features, name, value)

    app.section("Окно")
    for key, names, label, default in _WINDOW_OPTIONS:
        app.switch(key, label, default, on_change=lambda v, n=names: apply(n, v))
        apply(names, app.value(key))
    app.button("Полный экран (F11)", app.toggle_fullscreen)


class TitleBar(QObject):
    """Open / add folder / export buttons; wording follows the language."""

    def __init__(self, app: Any, bridge: Any, dialogs: Any) -> None:
        super().__init__()
        self._app, self._bridge = app, bridge
        self._buttons = [
            (app.title_button("plus", "", dialogs.browseFiles), "Открыть файлы (Ctrl+O)"),
            (app.title_button("folder", "", dialogs.browseFolder), "Добавить папку"),
            (app.title_button("download", "", dialogs.browseExport),
             "Сохранить трек с текущей скоростью и эффектами…"),
        ]
        bridge.languageChanged.connect(self.retranslate)
        for signal in (bridge.connectedChanged, bridge.playerChanged, bridge.exportChanged):
            signal.connect(self.refresh)
        self.retranslate()
        self.refresh()

    def retranslate(self) -> None:
        for action, tooltip in self._buttons:
            action.tooltip = tr(tooltip)
        self._app.set_strings(shell_strings())

    def refresh(self) -> None:
        self._buttons[2][0].enabled = bool(
            self._bridge.connected and self._bridge.player.get("track")
            and self._bridge.exportInfo.get("state") != "running")


_FLAGS = ("glass", "blur", "rounded", "animations")
_NUMBERS = ("glass_opacity", "aero_haze", "aero_scatter", "aero_warmth", "aero_grain", "aero_blur",
            "aero_rim", "aero_shine", "aero_flow", "aero_veil")
_KEYS = ("ui_style", *_FLAGS, *_NUMBERS)


class ViewSync(QObject):
    """The backend stays the owner of the look; the shell shows and edits it.

    A backend value is pushed into the shell only when it *changes*, so the
    ~10 Hz state snapshots cannot undo a slider that is being dragged.
    """

    def __init__(self, app: Any, bridge: Any) -> None:
        super().__init__()
        self._app, self._bridge = app, bridge
        self._seen: dict[str, Any] = {}
        self._pending: dict[str, float] = {}
        self._timer = QTimer(self)
        self._timer.setSingleShot(True)
        self._timer.setInterval(200)
        self._timer.timeout.connect(self.flush)
        bridge.playerChanged.connect(self.pull)
        bridge.connectedChanged.connect(self._seen.clear)
        app.on_view(self.push)

    def pull(self) -> None:
        if not self._bridge.connected:
            return
        config = self._bridge.player.get("app") or {}
        for key in _KEYS:
            if key in config and key not in self._pending and self._seen.get(key) != config[key]:
                self._seen[key] = config[key]
                self._app.set_view(key, config[key])

    def push(self, key: str, value: Any) -> None:
        if key == "ui_style":
            self._bridge.setUiStyle(value)
        elif key in _FLAGS:
            self._bridge.setAppFlag(key, value)
        elif key in _NUMBERS:                 # sliders: send once the drag settles
            self._pending[key] = float(value)
            self._timer.start()

    def flush(self) -> None:
        pending, self._pending = self._pending, {}
        for key, value in pending.items():
            if key == "glass_opacity":
                self._bridge.setGlassOpacity(value)
            else:
                self._bridge.setStyleParam(key, value)
