# Отличия от Python-версии и что не проверялось

Заменено: PyAV→FFmpeg C API; sounddevice→PortAudio; mutagen→TagLib; Pillow→QImage/QPainter; pedalboard→собственные
Freeverb (JUCE-подобный) и Delay; pynng→QLocalServer/QLocalSocket (тот же JSON-протокол, построчно); winrt→C++/WinRT;
ctypes WinAPI→прямые вызовы; PySide6→Qt C++.

Известные отличия
* Reverb/Echo реализованы по памяти о JUCE::Reverb/pedalboard::Delay — звучание близкое, но не бит-в-бит.
* IPC-сервер работает в главном потоке backend (не в отдельном asyncio-потоке); X11 XGrabKey-фолбэк медиа-клавиш есть (libX11 через dlopen, включается только если MPRIS недоступен).
* Графика: как в Python — выбор GPU по ОС-данным (без Vulkan-перечисления); по умолчанию Windows d3d11, Linux opengl.
* Шум зерна/иконка отличаются на уровне отдельных пикселей; settings.json — ключи по алфавиту.
* Флаг `--screenshot` не перенесён (`--open-playlist` есть).

Проверено на Linux (Qt 6.4, gcc): сборка всех целей, ~96 тестов, headless-прогон backend + клиент, запуск UI offscreen
(с заглушкой QtQuick.Effects, т.к. в 6.4 его нет).
НЕ проверено (нет Windows/MSVC/звуковой карты): все `*_win.cpp`, C++/WinRT (SMTC) часть media_keys_win.cpp, реальный
вывод звука и смена устройства, рендеринг QML на GPU, KWin-blur. Если MSVC выдаст ошибки в этих файлах — они локальные
и небольшие; пришлите лог.
