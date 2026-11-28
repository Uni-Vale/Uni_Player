"""Procedural textures for the UI (generated once, cached like the icon)."""

from __future__ import annotations

import logging
from pathlib import Path

from .icons import cache_dir

log = logging.getLogger(__name__)

_GRAIN_NAME = "aerogel_grain_v1"
_GRAIN_SIZE = 256


def grain_path() -> Path:
    """Tileable fine speckle (white/black specks with alpha) for Aerogel.

    The tile wraps around because the noise is filtered with a circular blur,
    so there are no visible seams when it is repeated.
    """
    path = cache_dir() / f"{_GRAIN_NAME}.png"
    try:
        if path.exists() and path.stat().st_size > 0:
            return path
        import numpy as np
        from PIL import Image

        rng = np.random.default_rng(20240607)
        n = _GRAIN_SIZE
        noise = rng.standard_normal((n, n)).astype("float32")
        # circular 3x3 blur -> soft, silica-like grain instead of TV static
        blurred = sum(np.roll(np.roll(noise, dy, 0), dx, 1) for dy in (-1, 0, 1) for dx in (-1, 0, 1)) / 9.0
        blurred = blurred / max(1e-6, float(blurred.std()))
        value = np.where(blurred > 0, 255, 0).astype("uint8")  # light / dark specks
        alpha = np.clip(np.abs(blurred) * 46.0, 0, 255).astype("uint8")
        rgba = np.dstack([value, value, value, alpha])
        path.parent.mkdir(parents=True, exist_ok=True)
        Image.fromarray(rgba, "RGBA").save(path, format="PNG")
    except Exception:
        log.warning("Could not generate grain texture", exc_info=True)
    return path
