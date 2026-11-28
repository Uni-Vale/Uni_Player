"""UNI Audio — lightweight two-process audio player.

The package is intentionally split into two independent halves:

* :mod:`uni_audio.backend` — owns decoding, DSP, audio output and the tray icon;
* :mod:`uni_audio.ui` — a thin PySide6/QML control surface.

The two halves talk over a local ``pynng.Pair0`` socket using the JSON protocol
from :mod:`uni_audio.protocol`.
"""

__version__ = "1.0.0"
