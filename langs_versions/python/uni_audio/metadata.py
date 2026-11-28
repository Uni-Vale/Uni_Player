"""Track metadata and compact cover extraction.

Covers are loaded via Pillow, downscaled to at most 512×512, rounded with the
same radius ratio as the QML cover card and encoded as PNG (alpha preserves the
transparent corners) before crossing the IPC boundary.  This keeps state
snapshots small while the full-resolution artwork is never needed by a 360 px
cover widget.

Only an explicitly marked ``attached_pic`` stream is decoded.  For video files
the normal video stream is never touched, satisfying the "audio-only playback
from video containers" requirement.
"""

from __future__ import annotations

from .i18n import tr

import base64
import io
import logging
from dataclasses import dataclass, field
from pathlib import Path

import av
from PIL import Image, ImageChops, ImageDraw, ImageOps

from .covers import get_override, has_backup

log = logging.getLogger(__name__)

COVER_SIZE = 512
# The QML cover card is 22 px at its typical 372 px width.  Baking the same
# proportional radius into the image prevents square pixels from peeking out
# if a platform/effects path fails to apply the UI mask.
COVER_RADIUS_RATIO = 0.055
_FOLDER_COVERS = ("cover.jpg", "cover.jpeg", "cover.png", "folder.jpg", "folder.png", "front.jpg")


@dataclass(slots=True)
class TrackInfo:
    path: str
    title: str
    artist: str = ""
    album: str = ""
    duration: float = 0.0
    sample_rate: int = 0
    channels: int = 0
    codec: str = ""
    container: str = ""
    bit_rate: int = 0
    cover_data_url: str | None = None
    cover_origin: str = ""  # custom | embedded | folder | removed | ""
    cover_restorable: bool = False  # an original embedded picture was backed up
    extra: dict = field(default_factory=dict)

    def to_dict(self) -> dict:
        return {
            "path": self.path,
            "title": self.title,
            "artist": self.artist,
            "album": self.album,
            "duration": round(self.duration, 3) if self.duration else 0.0,
            "sample_rate": self.sample_rate,
            "channels": self.channels,
            "codec": self.codec,
            "container": self.container,
            "bit_rate": self.bit_rate,
            "cover": self.cover_data_url,
            "cover_origin": self.cover_origin,
            "cover_restorable": self.cover_restorable,
        }


def _tags(container: av.container.InputContainer, stream: av.audio.stream.AudioStream) -> dict[str, str]:
    merged: dict[str, str] = {}
    for source in (container.metadata, getattr(stream, "metadata", {})):
        if not source:
            continue
        for key, value in source.items():
            if key is None or value is None:
                continue
            key_l = str(key).lower()
            value_s = str(value).strip()
            if value_s and key_l not in merged:
                merged[key_l] = value_s
    return merged


_JUNK_TITLES = {
    "opus", "vorbis", "aac", "mp3", "flac", "ac3", "eac3", "dts", "pcm", "audio", "video",
    "soundhandler", "sound handler", "videohandler", "video handler", "audiohandler",
    "isom", "mp42", "matroska", "webm", "stereo", "unknown", "untitled", "title",
}


def _is_video_file(container: av.container.InputContainer) -> bool:
    attached = int(av.stream.Disposition.attached_pic)
    for stream in container.streams.video:
        try:
            disposition = int(getattr(stream, "disposition", 0) or 0)
        except (TypeError, ValueError):
            disposition = 0
        if not (disposition & attached):
            return True
    return False


def _is_junk_title(value: str) -> bool:
    low = value.strip().lower()
    if not low or low in _JUNK_TITLES:
        return True
    return "container" in low or "handler" in low


def _tag(tags: dict[str, str], *names: str) -> str:
    for name in names:
        value = tags.get(name)
        if value:
            return value
    return ""


def _container_duration(container: av.container.InputContainer, stream: av.audio.stream.AudioStream) -> float:
    duration = 0.0
    if stream.duration is not None and stream.time_base is not None:
        duration = float(stream.duration * stream.time_base)
    if duration <= 0 and container.duration:
        duration = float(container.duration) / av.time_base
    return max(0.0, duration)


def _frame_to_data_url(frame: av.VideoFrame) -> str | None:
    try:
        image = frame.to_image()
    except Exception:
        log.debug("Cover frame could not be converted", exc_info=True)
        return None
    return _image_to_data_url(image)


def round_cover(image: Image.Image) -> Image.Image:
    """Return an RGBA copy with the transparent rounded-corner silhouette."""
    image = image.convert("RGBA")
    width, height = image.size
    if width <= 0 or height <= 0:
        return image
    radius = max(6, int(round(min(width, height) * COVER_RADIUS_RATIO)))
    radius = min(radius, min(width, height) // 2)
    mask = Image.new("L", (width, height), 0)
    ImageDraw.Draw(mask).rounded_rectangle(
        (0, 0, max(0, width - 1), max(0, height - 1)),
        radius=radius,
        fill=255,
    )
    existing_alpha = image.getchannel("A")
    image.putalpha(ImageChops.multiply(existing_alpha, mask))
    return image


def _image_to_data_url(image: Image.Image) -> str | None:
    try:
        # Preserve aspect ratio and never upscale.
        image = ImageOps.exif_transpose(image)
        image.thumbnail((COVER_SIZE, COVER_SIZE), Image.Resampling.LANCZOS)
        image = round_cover(image)
        encoded = io.BytesIO()
        # PNG keeps the rounded corners genuinely transparent.  A photo cover
        # at 512 px is still only a few kilobytes and the state frame is sent
        # only when the track changes.
        image.save(encoded, format="PNG", optimize=True)
        payload = base64.b64encode(encoded.getvalue()).decode("ascii")
        return f"data:image/png;base64,{payload}"
    except Exception:
        log.debug("Cover encoding failed", exc_info=True)
        return None


def _extract_attached_picture(container: av.container.InputContainer) -> str | None:
    attached = int(av.stream.Disposition.attached_pic)
    for stream in container.streams.video:
        try:
            disposition = int(getattr(stream, "disposition", 0) or 0)
        except (TypeError, ValueError):
            disposition = 0
        if not (disposition & attached):
            continue
        try:
            for frame in container.decode(stream):
                if isinstance(frame, av.VideoFrame):
                    return _frame_to_data_url(frame)
        except Exception:
            log.debug("Embedded cover stream could not be decoded", exc_info=True)
    return None


def _folder_cover(path: Path) -> str | None:
    """Fallback for libraries that keep artwork next to the audio file."""
    folder = path.parent
    try:
        for name in _FOLDER_COVERS:
            candidate = folder / name
            if not candidate.is_file():
                continue
            try:
                with Image.open(candidate) as image:
                    image.load()
                    return _image_to_data_url(image)
            except Exception:
                log.debug("Folder artwork %s could not be read", candidate, exc_info=True)
    except OSError:
        pass
    return None


def _clip(value: str, limit: int) -> str:
    value = value.strip()
    return value if len(value) <= limit else value[: limit - 1] + "…"


def read_track_info(path: str, *, want_cover: bool = True) -> TrackInfo:
    """Open a media file and return display metadata plus an optional cover.

    This is intended to be called from the decoder worker: it can take a few
    milliseconds for large containers and never runs on the UI thread.
    """
    file_path = Path(path)
    container = av.open(str(file_path))
    try:
        if not container.streams.audio:
            raise ValueError(tr("В файле нет аудиодорожки"))
        audio = container.streams.audio[0]
        tags = _tags(container, audio)
        duration = _container_duration(container, audio)

        tag_title = _tag(tags, "title", "tracktitle", "name")
        if _is_video_file(container) or _is_junk_title(tag_title):
            tag_title = ""
        title = _clip(tag_title or file_path.stem, 300)
        artist = _clip(_tag(tags, "artist", "album_artist", "performer", "author"), 160)
        album = _clip(_tag(tags, "album", "recordtitle"), 160)
        codec = getattr(audio.codec_context, "name", "") or ""
        sample_rate = int(audio.rate or 0)
        channels = int(getattr(audio.codec_context, "channels", 0) or 0)
        bit_rate = int(getattr(audio, "bit_rate", 0) or 0)
        if not bit_rate and container.bit_rate:
            bit_rate = int(container.bit_rate)

        cover_url: str | None = None
        cover_origin = ""
        if want_cover:
            override = get_override(str(file_path))
            if override is not None and override[0] == "removed":
                cover_origin = "removed"
            elif override is not None and override[1] is not None:
                try:
                    with Image.open(override[1]) as custom:
                        custom.load()
                        cover_url = _image_to_data_url(custom)
                    cover_origin = "custom" if cover_url else ""
                except Exception:
                    log.debug("Custom cover unreadable", exc_info=True)
            if cover_url is None and cover_origin != "removed":
                cover_url = _extract_attached_picture(container)
                cover_origin = "embedded" if cover_url else ""
                if cover_url is None:
                    cover_url = _folder_cover(file_path)
                    cover_origin = "folder" if cover_url else ""

        return TrackInfo(
            path=str(file_path),
            title=title,
            artist=artist,
            album=album,
            duration=duration,
            sample_rate=sample_rate,
            channels=channels,
            codec=codec,
            container=(container.format.name if container.format else "") or file_path.suffix.lstrip("."),
            bit_rate=bit_rate,
            cover_data_url=cover_url,
            cover_origin=cover_origin,
            cover_restorable=want_cover and has_backup(str(file_path)),
        )
    finally:
        try:
            container.close()
        except Exception:
            pass


def placeholder_cover_data_url() -> str:
    """A tiny generated placeholder shown when no artwork exists."""
    image = round_cover(Image.new("RGB", (32, 32), (30, 33, 43)))
    encoded = io.BytesIO()
    image.save(encoded, format="PNG", optimize=True)
    return "data:image/png;base64," + base64.b64encode(encoded.getvalue()).decode("ascii")
