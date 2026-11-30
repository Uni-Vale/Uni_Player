"""Data shown in Settings -> About.

Fill in the values below; empty links/e-mail are simply not shown.
"""

from __future__ import annotations

from typing import Any

from . import __version__
from .constants import APP_NAME

AUTHOR = "Uni Vale"
TELEGRAM_URL = "https://t.me/UniVale"
GITHUB_URL = "https://github.com/Uni-Vale/Uni_Player"
EMAIL = "univaleoff@gmail.com"


def about_info(icon_url: str = "") -> dict[str, Any]:
    return {
        "name": APP_NAME,
        "version": __version__,
        "author": AUTHOR,
        "telegram": TELEGRAM_URL,
        "github": GITHUB_URL,
        "email": EMAIL,
        "icon": icon_url,
    }


def allowed_links() -> set[str]:
    return {u for u in (TELEGRAM_URL, GITHUB_URL) if u.startswith("https://")}
