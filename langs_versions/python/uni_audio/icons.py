"""Runtime icon generation with Pillow.

Generating the icon instead of shipping binary assets keeps the repository
text-only and lets both processes share one visual identity.  The result is
cached under the application cache directory.
"""

from __future__ import annotations

import logging
from pathlib import Path

from PIL import Image, ImageDraw

from .paths import cache_dir

log = logging.getLogger(__name__)

_ICON_CACHE: Path | None = None


_ICON_NAME = "uni_audio_icon_v2"
_ICO_CACHE: Path | None = None

# The same mark as the logo in the UI's top-left corner (Main.qml): a dark
# rounded tile with five amber bars.  Dimensions below are in that 30 px tile.
_TILE = 30.0
_BARS = (10, 17, 13, 19, 8)
_BAR_W = 2.0
_BAR_GAP = 2.0
_TILE_FILL = (20, 28, 41, 255)        # #141C29
_TILE_EDGE = (255, 255, 255, 43)      # #2BFFFFFF
_ACCENT = (255, 180, 94, 255)         # #FFB45E


def _render(size: int) -> Image.Image:
    ss = 4                              # supersample for smooth edges
    px = size * ss
    unit = px / _TILE
    image = Image.new("RGBA", (px, px), (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)
    pad = unit * 0.5
    draw.rounded_rectangle(
        (pad, pad, px - pad, px - pad), radius=unit * 9, fill=_TILE_FILL, outline=_TILE_EDGE, width=max(1, int(unit))
    )
    total = len(_BARS) * _BAR_W + (len(_BARS) - 1) * _BAR_GAP
    x = (_TILE - total) / 2
    for height in _BARS:
        top = (_TILE - height) / 2
        draw.rounded_rectangle(
            (x * unit, top * unit, (x + _BAR_W) * unit, (top + height) * unit), radius=unit, fill=_ACCENT
        )
        x += _BAR_W + _BAR_GAP
    return image.resize((size, size), Image.LANCZOS)


def app_icon_path() -> Path:
    """PNG of the application mark (tray, window, media flyout)."""
    global _ICON_CACHE
    if _ICON_CACHE is not None and _ICON_CACHE.exists():
        return _ICON_CACHE
    path = cache_dir() / f"{_ICON_NAME}.png"
    try:
        if not (path.exists() and path.stat().st_size > 0):
            path.parent.mkdir(parents=True, exist_ok=True)
            _render(256).save(path, format="PNG")
        _ICON_CACHE = path
    except Exception:
        log.warning("Could not generate application icon", exc_info=True)
    return path


def app_icon_ico_path() -> Path:
    """Multi-size .ico (Windows shortcuts and the taskbar need one)."""
    global _ICO_CACHE
    if _ICO_CACHE is not None and _ICO_CACHE.exists():
        return _ICO_CACHE
    path = cache_dir() / f"{_ICON_NAME}.ico"
    try:
        if not (path.exists() and path.stat().st_size > 0):
            path.parent.mkdir(parents=True, exist_ok=True)
            _render(256).save(path, format="ICO", sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
        _ICO_CACHE = path
    except Exception:
        log.warning("Could not generate .ico icon", exc_info=True)
    return path


def system_tray_icon():
    """Return a QIcon, or ``None`` when Qt is unavailable (e.g. unit tests)."""
    try:
        from PySide6.QtGui import QIcon

        path = app_icon_path()
        if path.exists():
            return QIcon(str(path))
    except Exception:
        log.debug("Could not create QIcon", exc_info=True)
    return None
