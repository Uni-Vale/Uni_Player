# UNI Audio — C++ port: shared spec for all implementers

Original (reference, read-only): `/home/claude/ref_py/`  (Python 3.10: `uni_audio/**`, `scripts/`, `tests/`, `ARCHITECTURE.md`, `README.md`).
Port root: `/home/claude/uni_audio_cpp/`. Goal: **identical behaviour, visuals, constants, texts, thresholds** as the
Python app; Windows 11 (MSVC 2022, C++20) + Linux (GCC/Clang) must both compile. Two executables:
`uni_audio_backend` (no UI, source of truth) and `uni_audio_ui` (Qt Quick/QML thin client).

## Stack / conventions
* Qt 6 (Core, Gui, Widgets [tray only], Network, Quick/Qml/QuickControls2, DBus on Linux). Build must pass on Qt 6.4 (Linux sandbox) and Qt 6.5–6.8 (Windows target).
* FFmpeg (libavformat/libavcodec/libavutil/libswresample, API of FFmpeg 6.x/7.x — use `AVChannelLayout`/`swr_alloc_set_opts2`, NOT removed APIs), PortAudio, TagLib (1.13 and 2.x — keep code compatible with both, e.g. use `TagLib::String(utf8, TagLib::String::UTF8)`), no other third-party libs, no Boost. Windows: C++/WinRT headers from the Windows SDK, Win32/COM directly.
* Dynamic data = `QJsonObject` / `QJsonArray` (replaces Python dicts everywhere: state snapshots, settings, protocol).
* Strings `QString` (UTF-8 source files; MSVC gets `/utf-8`). Russian user-visible strings are KEPT VERBATIM in the code and passed through `uni::i18n::tr(ru, args)` exactly where Python calls `tr(...)`. Placeholders `{name}` as in Python.
* Logging: `qDebug/qInfo/qWarning` (handler installed by `uni::setupLogging`). Message texts as in Python where useful.
* Threads: `std::thread`, `std::mutex`, `std::atomic`; realtime audio callback must not allocate/lock-wait/log/do I/O.
* Namespace `uni`. Headers use `#pragma once`. Include paths: `src/` and `src/backend/` are include roots, so write `#include "common/protocol.h"` and `#include "audio/audio_engine.h"`, `#include "media/metadata.h"`.
* **Do not change existing contract headers** (listed below) in an incompatible way. You MAY add members/functions to headers you own; if you must add to someone else's header, append only and say so in your final report.
* Platform code: file suffix `_win.cpp` is compiled on Windows only, `_linux.cpp` on non-Windows only (CMake filters). Shared code may use `#ifdef _WIN32`.
* CMake uses globbing (`CONFIGURE_DEPENDS`) — **new .cpp/.h files are picked up automatically; do not edit CMakeLists unless you truly need to** (then edit only the one in your own directory and report it).
* Tests: `tests/test_<module>.cpp` using `tests/test_harness.h` (`TEST(name){ CHECK(...); }`). Port the matching Python tests from `/home/claude/ref_py/tests/` where they exist (they test behaviour that must be preserved).
* Verification you MUST do before reporting: compile your files on Linux (`/home/claude/uni_audio_cpp/build` is the shared build dir — to avoid clobbering, build in your own dir, e.g. `cmake -S . -B build_<yourname> -G Ninja -DUNI_BUILD_TESTS=ON` and `cmake --build build_<yourname> --target <target>`; other agents' files may be missing/in flux, so compile just your own translation units, e.g. `ninja -C build_x path/to/file.o` or a direct `g++ -std=c++20 -fsyntax-only` with the flags from `compile_commands.json`). Qt dev packages, ffmpeg, portaudio, taglib, libvulkan are installed in the sandbox. Windows-only files cannot be compiled here: write them very carefully (MSVC-correct includes, no GCC-isms) and, where useful, syntax-check with `x86_64-w64-mingw32-g++` if installed (`apt-get install -y g++-mingw-w64-x86-64` is allowed); C++/WinRT parts can't be checked — keep them small, isolated and conservative.
* Final report (your last message): list of files written, public API additions, deviations from Python behaviour (be honest), what you could/couldn't verify. Keep it under 40 lines.

## Contract headers (already written, owned by the lead; implement them)
`src/common/`: constants.h paths.h i18n.h styles.h protocol.h settings.h log_setup.h icons.h ipc_framing.h
`src/backend/audio/`: limiter.h effects.h audio_engine.h   `src/backend/media/`: metadata.h library.h covers.h tags.h exporter.h stream_server.h

## Process / IPC design (differs from Python only in transport)
* Transport: `QLocalServer` (backend) / `QLocalSocket` (clients); name = `uni::paths::ipcName()`. Frames: newline-delimited compact JSON (`ipc_framing.h`). Envelope/commands/validation identical to `protocol.py`. Backend accepts many connections: the first peer that sends `hello` with `data.client=="ui"` becomes the UI (second UI gets error code `ui_busy`); any other peer is an "external client" (cmd gets internal request id, replies only to that peer, never receives broadcast state/progress/level). Backend broadcasts: `state` (on state_version change, full snapshot, incl. cover data-URL), `progress` (10 Hz while playing, 2 Hz idle), `level` (~30 Hz if cover pulse on), `event` (notify) — to the UI peer only. On `hello` the backend forces a full `state` to that peer.
* Backend is event-driven in the Qt main thread (QTimer 50 ms pump = `controller.pump()` + command processing); engine decoder / PortAudio callback / device watcher / stream encoder / folder watcher / scan / export / cover-edit run on their own `std::thread`s and hand results to the main thread through thread-safe queues exactly as in Python.
* UI: `QGuiApplication`+QML (`qrc:/qml/Main.qml`, context properties `bridge`, `queueModel`, `fs`, same as Python: see `ref_py/uni_audio/ui/app.py`), `UiIpcClient` as a QObject on the UI thread (QLocalSocket with reconnect/backoff), bridge exposes the SAME property/slot/signal names as `ui/bridge.py` so QML files (`/home/claude/uni_audio_cpp/qml/*.qml`, copied verbatim) work unchanged. If a QML change is truly needed, edit `qml/*.qml` minimally and report it.
* Backend autostart: UI launches `uni_audio_backend[.exe]` (same directory as the UI exe, `QProcess::startDetached`, `--` no console) with the same backoff logic as `backend_control.py`.
* Executable names: `uni_audio_backend`, `uni_audio_ui`. CLI flags identical to Python (`--no-tray --verbose --no-media-keys`, `--gfx X --verbose --no-autostart`, positional paths for UI).

## Ownership (one agent per row; stay inside your files)
| Agent | Files |
|---|---|
| A common | `src/common/*.cpp` (+ any extra common helpers), `resources/`, `tests/test_common.cpp` (protocol, settings, styles, i18n table completeness, framing) |
| B audio | `src/backend/audio/*` : limiter.cpp effects.cpp ring_buffer.h decoder.h/.cpp output_devices.h/.cpp (+ `output_devices_win.cpp` Core Audio default endpoint via IMMDeviceEnumerator, `_linux.cpp` pactl/wpctl) audio_engine.cpp ; `tests/test_audio.cpp` |
| C media | `src/backend/media/*.cpp` : metadata tags covers exporter library stream_server ; `tests/test_media.cpp` |
| D backend app | `src/backend/controller.h/.cpp`, `ipc_server.h/.cpp`, `main.cpp` (+ `backend_app.h/.cpp`, tray), `api_client.h/.cpp` (C++ port of `api.py`, blocking client, QLocalSocket) ; `tests/test_controller.cpp` |
| E platform backend | `src/backend/media_keys.h`, `media_keys_win.cpp` (SMTC via C++/WinRT MediaPlayer/SystemMediaTransportControls + `RegisterHotKey` thread), `media_keys_linux.cpp` (MPRIS2 over QtDBus + optional X11 grab skipped if no xcb), `winshell.h`, `winshell_win.cpp` (AppUserModelID + Start-menu shortcut with IShellLink/IPropertyStore, async), `winshell_linux.cpp` (no-ops) |
| F UI | `src/ui/bridge.h/.cpp` (+ bridge_tags), `queue_model`, `ipc_client`, `fs_browser`, `backend_control`, `ui_app.h/.cpp`, `main.cpp`; qml tweaks |
| G UI platform | `src/ui/graphics.h/.cpp` (+ `_win/_linux`), `src/ui/window_effects.h/.cpp` (+ `_win/_linux`) : mirror the Python function names camelCased (`configureGraphics`, `applyToQt`, `logRuntimeGraphics`, `roundedRegion`, `applyWindowRounding`, `prepareWindow`, `applyNativeBlur`, `logWindowDiagnostics`, `setWindowOpacity`, `enableNativeFrameAnimations`, structs `GraphicsSelection`, `VulkanDevice`, `BlurResult` with camelCased fields), namespace `uni::ui`. Write the two headers FIRST (within your first steps) so F can include them. |

`MediaKeys` contract (E implements, D uses) — `src/backend/media_keys.h`:
```cpp
class MediaKeys : public QObject { Q_OBJECT
public:
  explicit MediaKeys(QObject* parent=nullptr);
  bool start();  void stop();
  // metadata for the OS media panel; cover = PNG bytes (may be empty)
  void setMetadata(const QString& title, const QString& artist, const QString& album, const QByteArray& coverPng);
  void setStatus(const QString& status);        // "playing"|"paused"|"stopped"|...
  void setPosition(double pos, double duration);
signals:
  void action(const QString& name);  // "play","pause","toggle","stop","next","previous"
};
```
`winshell.h`: `namespace uni::winshell { void setProcessAppId(); void ensureShortcutAsync(); }`.
