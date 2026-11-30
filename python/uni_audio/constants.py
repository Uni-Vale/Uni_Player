"""Small constants shared by both processes."""

from __future__ import annotations

APP_NAME = "UNI Audio"
APP_ID = "uni_audio"
PROTOCOL_VERSION = 1

# Formats we advertise in the UI.  PyAV can decode many more containers; this
# list is only used to decide which files to enqueue when a directory is
# dropped and to populate the file dialog filters.
SUPPORTED_AUDIO_EXTENSIONS = frozenset(
    {
        ".aac",
        ".aiff",
        ".ac3",
        ".amr",
        ".caf",
        ".alac",
        ".ape",
        ".flac",
        ".m4a",
        ".m4b",
        ".mka",
        ".mp2",
        ".mp3",
        ".mpc",
        ".ogg",
        ".oga",
        ".opus",
        ".wav",
        ".wma",
        ".wv",
    }
)

# Video containers are accepted as well: the backend demuxes only the first
# audio stream and never decodes video frames.
SUPPORTED_MEDIA_EXTENSIONS = SUPPORTED_AUDIO_EXTENSIONS | frozenset(
    {
        ".3gp",
        ".asf",
        ".avi",
        ".m2ts",
        ".m4v",
        ".mkv",
        ".mov",
        ".mp4",
        ".mpeg",
        ".mpg",
        ".mts",
        ".ts",
        ".vob",
        ".webm",
    }
)

MAX_QUEUE_ITEMS = 5000
MAX_PATH_LENGTH = 32767
MAX_SPEED = 4.0
MIN_SPEED = 0.25
DEFAULT_SPEED = 1.0
DEFAULT_VOLUME = 0.8
# Fade-out before a pause / fade-in on resume, in milliseconds.
DEFAULT_FADE_MS = 180
MAX_FADE_MS = 1500

STATUS_IDLE = "idle"
STATUS_LOADING = "loading"
STATUS_PLAYING = "playing"
STATUS_PAUSED = "paused"
STATUS_ENDED = "ended"
STATUS_ERROR = "error"

REPEAT_MODES = ("off", "one", "all")
DEFAULT_REPEAT = "off"
