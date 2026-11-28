"""Runtime localisation (Russian is the source language, English the second).

Source strings are written in Russian and used as the lookup key, so a missing
translation degrades to readable Russian instead of an id.  ``tr`` is used by
the backend, the UI's Python code and - through :func:`translations` - by the
QML ``Tr`` singleton, so both processes share one table.
"""

from __future__ import annotations

from typing import Any

from .i18n_en import EN

SUPPORTED = ("ru", "en")
DEFAULT_LANGUAGE = "ru"

_language = DEFAULT_LANGUAGE


def normalize(lang: Any) -> str:
    return lang if isinstance(lang, str) and lang in SUPPORTED else DEFAULT_LANGUAGE


def set_language(lang: Any) -> str:
    global _language
    _language = normalize(lang)
    return _language


def get_language() -> str:
    return _language


def tr(text: str, *args: Any, **kwargs: Any) -> str:
    """Translate ``text`` and apply ``str.format`` arguments (if any)."""
    out = EN.get(text, text) if _language == "en" else text
    if args or kwargs:
        try:
            return out.format(*args, **kwargs)
        except (IndexError, KeyError, ValueError):
            return out
    return out


def translations() -> dict[str, str]:
    """Table for the QML side (English values keyed by the Russian source)."""
    return dict(EN)
