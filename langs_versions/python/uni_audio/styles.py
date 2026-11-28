"""UI styles.

A style decides two things:

* which *view* settings (glass, blur, rounded corners, cover pulse, animations)
  exist at all - ``view_settings``;
* which values those settings are forced to while the style is active -
  ``locks``.

The user's own values are never overwritten: they stay in ``app`` untouched and
come back when the user returns to a style that exposes them.  ``effective_app``
is the single place that merges the two, and it is used by both the UI process
(what is drawn) and the backend (what is computed, e.g. the cover level
traffic).

Adding a style = adding one entry to ``STYLES``.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Mapping

DEFAULT_STYLE = "standard"

# Every setting that belongs to the "view" group.  A style that sets
# ``view_settings=False`` hides all of them, so each must either be locked by
# the style or be irrelevant to it.
# Aerogel's own numeric settings: key -> (min, max, default).
STYLE_PARAMS: dict[str, tuple[float, float, float]] = {
    "aero_haze": (0.0, 1.0, 0.60),      # how strongly the blurred cover lights the body
    "aero_scatter": (0.0, 1.0, 0.60),   # edge light and inner glows
    "aero_warmth": (0.0, 1.0, 0.50),    # light temperature: cool blue .. warm amber
    "aero_grain": (0.0, 1.0, 0.50),     # silica grain along the rim
    "aero_blur": (0.0, 1.0, 0.75),      # softness of the cover haze
    "aero_rim": (0.0, 1.0, 0.55),       # glossy rim light
    "aero_shine": (0.0, 1.0, 0.60),     # travelling sheen strength (0 = off)
    "aero_flow": (0.0, 1.0, 0.50),      # haze drift speed (0 = still)
    "aero_veil": (0.0, 1.0, 0.50),      # readability veil under the content
}

STANDARD_VIEW_KEYS = ("glass", "glass_opacity", "blur", "rounded", "cover_pulse", "animations")
AEROGEL_VIEW_KEYS = (
    "glass_opacity", "rounded", "cover_pulse", "animations",
    "aero_haze", "aero_blur", "aero_scatter", "aero_warmth", "aero_grain",
    "aero_rim", "aero_shine", "aero_flow", "aero_veil",
)
VIEW_KEYS = tuple(dict.fromkeys(STANDARD_VIEW_KEYS + AEROGEL_VIEW_KEYS + ("smtc_round", "smtc_pulse")))


@dataclass(frozen=True)
class UiStyle:
    id: str
    name: str
    hint: str
    # Which view settings exist in the settings panel for this style: ``None``
    # means all of them, otherwise only the listed keys (the rest are absent).
    visible_settings: tuple[str, ...] | None = None
    # Values forced while this style is active (key -> value).
    locks: Mapping[str, Any] = field(default_factory=dict)
    # Length of the style's own transition animation (ms).  It is only played
    # when animations are on in the style being switched *to*.
    transition_ms: int = 240

    @property
    def view_settings(self) -> bool:
        return self.visible_settings is None or len(self.visible_settings) > 0

    @property
    def animations_available(self) -> bool:
        return self.locks.get("animations", True) is not False

    def to_dict(self) -> dict[str, Any]:
        return {
            "id": self.id,
            "name": self.name,
            "hint": self.hint,
            "view_settings": self.view_settings,
            "visible_settings": None if self.visible_settings is None else list(self.visible_settings),
            "animations_available": self.animations_available,
            "transition_ms": self.transition_ms if self.animations_available else 0,
        }


STYLES: dict[str, UiStyle] = {
    "standard": UiStyle(
        id="standard",
        name="Standard",
        hint="Все настройки вида доступны",
        visible_settings=STANDARD_VIEW_KEYS,
        locks={},
        transition_ms=240,
    ),
    "aerogel": UiStyle(
        id="aerogel",
        name="Aerogel",
        hint="Дымчатое полупрозрачное тело окна: рассеянный свет обложки, зерно и мягкие блики",
        # Glass and cover blur are the style itself, so their switches are absent.
        visible_settings=AEROGEL_VIEW_KEYS,
        locks={"glass": True, "blur": True},
        transition_ms=420,
    ),
    "eco": UiStyle(
        id="eco",
        name="Eco",
        hint="Настройки вида отсутствуют, интерфейс упрощён до минимума энергопотребления",
        visible_settings=(),
        locks={
            "glass": False,
            "blur": False,
            "rounded": False,
            "cover_pulse": False,
            "animations": False,
            "smtc_pulse": False,
        },
        transition_ms=0,
    ),
}


def clamp_param(key: str, value: float) -> float:
    low, high, _default = STYLE_PARAMS[key]
    return max(low, min(high, float(value)))


def normalize_style(value: Any) -> str:
    return value if isinstance(value, str) and value in STYLES else DEFAULT_STYLE


def get_style(app: Mapping[str, Any] | None) -> UiStyle:
    return STYLES[normalize_style((app or {}).get("ui_style"))]


def effective_app(app: Mapping[str, Any] | None) -> dict[str, Any]:
    """``app`` with the active style's locks applied (a new dict)."""
    result = dict(app or {})
    style = get_style(result)
    result["ui_style"] = style.id
    result.update(style.locks)
    return result


def styles_payload() -> list[dict[str, Any]]:
    return [style.to_dict() for style in STYLES.values()]
