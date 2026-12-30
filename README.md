# UNI Audio

<p align="center">
  <img src="docs/images/uni-audio-preview.webp" alt="UNI Audio — player interface" width="100%">
</p>

<p align="center">
  <strong>Lightweight desktop audio player with a custom Qt Quick interface, real-time DSP effects and an independent playback backend.</strong>
</p>

<p align="center">
  <a href="#русский">Русский</a> · <a href="#english">English</a>
</p>

---

## Русский

### О проекте

**UNI Audio** — настольный аудиоплеер с собственным интерфейсом на PySide6 / Qt Quick (QML). Приложение разделено на два процесса: интерфейс отвечает за отображение и управление, а отдельный backend — за декодирование, обработку и воспроизведение звука. Процессы взаимодействуют через локальный IPC.

Проект ориентирован на относительно лёгкий интерфейс, гибкую настройку воспроизведения и работу с различными аудиоустройствами. Это авторский проект, который разрабатывался одним человеком.

### Возможности

- Воспроизведение аудиофайлов и аудиодорожек из видеофайлов. Видеоизображение не декодируется и не воспроизводится.
- Поддержка распространённых аудиоформатов и контейнеров: MP3, FLAC, WAV, OGG/Opus, AAC/M4A, AIFF, ALAC, WMA, APE и других. Также принимаются контейнеры вроде MP4, MKV, MOV, WebM, AVI и MPEG — воспроизводится первая аудиодорожка.
- Очередь воспроизведения, добавление файлов и папок, сканирование музыкальных каталогов и отслеживание изменений в них.
- Управление воспроизведением: пауза, продолжение, остановка, переход между треками и перемотка.
- Регулировка громкости и скорости воспроизведения (в пределах 0.5×–2.0×).
- Режимы повтора и перемешивания очереди.
- DSP-эффекты в реальном времени: **Reverb** и **Echo**, с настройкой параметров.
- Плавное затухание при паузе и возобновлении, а также ограничитель пикового уровня (limiter).
- Чтение метаданных и обложек, редактирование основных тегов, установка/кадрирование обложки.
- Экспорт обработанного аудио с учётом выбранной скорости и эффектов.
- Выбор аудиоустройства вывода, автоматическое отслеживание системного устройства по умолчанию и попытки восстановления после его отключения или смены.
- Управление мультимедийными клавишами клавиатуры и совместимыми кнопками гарнитур. На Windows используется интеграция с System Media Transport Controls (SMTC) и горячими клавишами; на Linux предусмотрен MPRIS, а для X11 — резервный механизм.
- Системный трей и управление воспроизведением без постоянно открытого главного окна.
- Встроенный HTTP-аудиостриминг в MP3, с настройкой битрейта и отдельной громкости. По умолчанию сервер доступен только локально (`127.0.0.1`); доступ из локальной сети включается отдельно.
- Настраиваемый внешний вид, полупрозрачный интерфейс, анимация обложки и внутреннее размытие фона.
- Русский и английский интерфейс.

> Список форматов в интерфейсе — не жёсткий перечень возможностей декодера: фактическая поддержка зависит от сборки FFmpeg, используемой PyAV, и доступных кодеков.

### Оптимизация выбора GPU

UNI Audio старается определить, **какой графический адаптер обслуживает основной дисплей**, и учитывать это при выборе графического backend Qt Quick. Это особенно важно для ноутбуков с гибридной графикой: встроенный экран часто подключён к интегрированному GPU, даже если в системе установлена и дискретная видеокарта.

Изначальная реализация определения GPU использовала инициализацию Vulkan. На практике это заметно увеличивало время запуска приложения, поскольку графический API поднимался лишь ради получения информации об адаптере. Поэтому на Windows механизм был переделан: теперь для определения используются системные вызовы ОС, без предварительной инициализации Vulkan, OpenGL или DirectX. Для Linux предусмотрен отдельный системный путь:

- в Windows используется перечисление дисплейных адаптеров через системные интерфейсы User32;
- в Linux предусмотрено определение по метаданным подключённого DRM-коннектора в `/sys/class/drm`.

Такой подход соответствует первоначальной задумке проекта: не привязывать определение GPU к конкретному графическому API. Разные системы и конфигурации могут по-разному поддерживать Vulkan, OpenGL, DirectX и другие интерфейсы, а для определения адаптера предпочтительно использовать доступную информацию самой ОС.

Полученный результат влияет на предпочтительный порядок графических backend'ов Qt. Например, если основной дисплей обслуживается NVIDIA, приложение предпочитает OpenGL из-за особенностей прозрачности Qt Quick / Direct3D 11 на некоторых конфигурациях. В остальных случаях применяется платформенный приоритет с резервными вариантами.

**Важно:** это не универсальная принудительная привязка каждого графического вызова к конкретному физическому GPU. Приложение определяет адаптер основного дисплея и выбирает предпочтительный backend Qt; фактическое распределение рендеринга также зависит от ОС, драйвера, Qt и конфигурации дисплеев. Цель — по возможности использовать GPU, который уже обслуживает дисплей, и не задействовать дискретную видеокарту без необходимости. Это особенно актуально для ноутбуков с гибридной графикой и может уменьшить лишний трафик через межадаптерную шину и энергопотребление.

### Платформы и статус тестирования

| Платформа | Статус |
|---|---|
| Windows 11 | Основная и протестированная платформа разработки |
| Linux | Поддержка предусмотрена в коде для ряда компонентов; полноценное тестирование не проводилось. Запуск возможен, но не гарантируется |
| Другие ОС | Не тестировались; совместимость не заявляется |

На Linux многое зависит от графической сессии (Wayland/X11), рабочего стола/композитора, аудиосистемы, драйверов и установленных системных библиотек. Например, стандартного универсального клиентского API для запроса blur за окном в Wayland нет, поэтому там используется внутреннее размытие.

### Проверенные конфигурации

**Ноутбук**

- Acer Nitro V15 ANV15-51
- Intel Core i5-13420H
- 16 GB DDR5 RAM
- NVIDIA GeForce RTX 2050, 4 GB VRAM
- Windows 11 (build 26100.1742)
- Python 3.10.6
- Сценарий: гибридная графика, встроенный GPU обслуживает дисплей

**Настольный ПК**

- AMD FX-4300
- 16 GB DDR3 RAM
- NVIDIA GeForce RTX 3050, 8 GB VRAM
- Windows 11

Это конфигурации, на которых приложение запускалось и проверялось. Они не являются минимальными или рекомендуемыми системными требованиями и не гарантируют работу на любом аналогичном оборудовании.

### Требования

- Python **3.10 или новее** (в проекте использовался Python 3.10.6).
- Установленные зависимости из `python/requirements.txt`.
- Совместимый аудиовыход и драйвер.
- Для полноценной работы графического интерфейса — совместимые Qt/PySide6 и графические драйверы.

Основные зависимости включают PySide6, PyAV, NumPy, sounddevice, pedalboard, Mutagen, Pillow и pynng. На Windows дополнительно устанавливаются WinRT-пакеты, указанные в requirements-файле.

### Запуск из исходников

Команды ниже рассчитаны на Windows и запуск из корня репозитория:

```powershell
cd python
py -3.10 -m venv .venv
.\.venv\Scripts\Activate.ps1
python -m pip install --upgrade pip
pip install -r requirements.txt
python ui.py
```

The window shell, settings panel, file picker and tray come from [Uni_GUI](https://github.com/Uni-Vale/Uni_GUI); `requirements.txt` installs it from GitHub, so Git must be available.

Также в папке `python` есть `start_uni_audio.bat` для запуска UI через `pythonw` без консольного окна. Если используется виртуальное окружение `python/venv`, скрипт автоматически попробует запустить его `pythonw.exe`; в противном случае будет использован `pythonw` из PATH.

Backend обычно запускается интерфейсом автоматически. Для диагностики его можно запустить отдельно из папки `python`:

```powershell
python backend.py
```

Запуск воспроизведения без открытия окна (файлы или папки; без путей продолжается прошлая сессия):

```powershell
python ui.py --play "C:\Music\track.mp3"
python backend.py --play "C:\Music\Album"
python ui.py --play
```

Если backend уже работает, команда передаётся ему.

### Переменные графической конфигурации

Для диагностики/переопределения выбора графического backend предусмотрена переменная `UNI_AUDIO_GFX`. Поддерживаемые значения: `auto`, `vulkan`, `d3d11`, `d3d12`, `opengl`, `software`.

Например, в PowerShell:

```powershell
$env:UNI_AUDIO_GFX = "auto"
python ui.py
```

Ручное переопределение может повлиять на прозрачность, стабильность и производительность — используйте его для диагностики.

### Архитектура

- `python/uni_audio/ui/` — PySide6, Qt Quick/QML, окно и пользовательский интерфейс.
- `python/uni_audio/backend/` — отдельный процесс backend.
- `python/uni_audio/audio_engine.py`, `decoder.py`, `effects.py` — декодирование, аудиопоток и DSP.
- `python/uni_audio/protocol.py`, `ipc_server.py`, `ui/ipc_client.py` — протокол и межпроцессное взаимодействие.
- `python/uni_audio/stream_server.py` — HTTP-трансляция аудио.
- `python/scripts/` — вспомогательные диагностические и сервисные скрипты.
- `native/` — исходный код C++-версии проекта, публикуемый вместе с этим обновлением.

### Разработка и перенос на C++

Проект был **«навайбкоден»**: при разработке активно использовались AI-инструменты. При этом это не означает, что код просто был сгенерирован и оставлен без проверки: приложение запускалось, тестировалось, поведение и возникавшие проблемы проверялись и исправлялись. Разработку, интеграцию и тестирование вёл **один человек — автор проекта**.

Перенос UNI Audio на C++ уже перешёл из стадии планирования в практическую разработку: **код C++-версии публикуется в Git-репозитории одновременно с этим обновлением README**. Исходный код находится в отдельной папке `native/`.

На текущем этапе приложение собирается и запускается от имени обычного пользователя со средним уровнем целостности (без повышения прав администратора). Основная база приложения работает, однако пара небольших функций пока не функционирует. C++-версия публикуется с этими известными ограничениями: это промежуточная разработка, а не заявление о полностью завершённом и проверенном переносе.

Одна из целей публикации — сделать реализацию доступной большему числу людей. Если проект заинтересует других разработчиков и тестировщиков, это поможет раньше проверить его на большем количестве платформ, конфигураций и вариантов оборудования, быстрее обнаруживать несовместимости и получать обратную связь. Дополнительное тестирование и исправления всё равно необходимы.

Перенос сопровождается техническими и архитектурными трудностями, поэтому срок его завершения не обещается. Python-версия остаётся проверенной основной версией проекта; C++-вариант будет развиваться по мере тестирования и устранения оставшихся проблем.

### Известные ограничения

- Linux-поддержка не подтверждена полноценными тестами.
- Системные эффекты оформления и мультимедийные клавиши зависят от ОС, композитора, рабочего стола и драйверов.
- Поддержка конкретного формата зависит от доступных кодеков в окружении PyAV/FFmpeg.
- Потоковая передача по локальной сети требует явного включения соответствующей настройки; при её включении следует учитывать настройки безопасности своей сети.

### Лицензия

Проект распространяется на условиях лицензии, указанной в файле [`LICENSE`](LICENSE).

---

## English

### About

**UNI Audio** is a desktop audio player with a custom interface built with PySide6 / Qt Quick (QML). It is split into two processes: the UI handles presentation and user interaction, while an independent backend is responsible for decoding, audio processing and playback. The two processes communicate through local IPC.

The project focuses on a lightweight interface, configurable playback and flexible audio-device handling. It is an independent, single-developer project.

### Features

- Plays audio files and audio tracks contained in video files. Video frames are not decoded or displayed.
- Supports common audio formats and containers, including MP3, FLAC, WAV, OGG/Opus, AAC/M4A, AIFF, ALAC, WMA, APE and others. Video containers such as MP4, MKV, MOV, WebM, AVI and MPEG are also accepted; only the first audio stream is played.
- Playback queue, file and folder import, music-folder scanning and folder change monitoring.
- Playback controls: play, pause, stop, next/previous track and seeking.
- Volume and playback-speed controls (0.5×–2.0×).
- Repeat modes and queue shuffle.
- Real-time DSP effects: configurable **Reverb** and **Echo**.
- Smooth pause/resume fades and a peak limiter.
- Metadata and cover-art reading, basic tag editing, cover replacement and cropping.
- Export of processed audio, taking playback speed and enabled effects into account.
- Audio output-device selection, system-default device monitoring and recovery attempts after device changes or disconnects.
- Keyboard and compatible headset media controls. Windows uses System Media Transport Controls (SMTC) and hotkeys; Linux includes MPRIS support and a best-effort X11 fallback.
- System tray integration and playback control without keeping the main window open.
- Built-in HTTP MP3 audio streaming, with configurable bitrate and independent stream volume. The server binds to `127.0.0.1` by default; LAN access must be enabled explicitly.
- Customizable appearance, translucent UI, cover animation and in-app background blur.
- Russian and English UI languages.

> The extensions listed by the UI are not a strict limit of the decoder. Actual format support depends on the FFmpeg build and codecs available to PyAV.

### GPU selection and rendering considerations

UNI Audio attempts to identify **which graphics adapter drives the primary display** and takes that information into account when choosing a preferred Qt Quick graphics backend. This is particularly relevant to hybrid-graphics laptops, where the integrated GPU often drives the internal display even when a discrete GPU is also present.

The original GPU-detection implementation initialized Vulkan just to query the adapter. In practice, starting the graphics API solely for this purpose noticeably increased application startup time. The Windows implementation was therefore changed to use operating-system calls instead, without initializing Vulkan, OpenGL or DirectX just to identify the adapter. Linux has a separate system-level detection path:

- Windows: display-adapter enumeration through OS interfaces such as User32.
- Linux: metadata from the connected DRM connector under `/sys/class/drm`.

This follows the original design goal: GPU detection should not be tightly coupled to one graphics API. Different operating systems and hardware configurations may support Vulkan, OpenGL, DirectX and other interfaces differently, so using information exposed by the OS is a more flexible approach for identifying the display adapter.

The detected adapter influences the preferred Qt graphics-backend order. For example, when an NVIDIA adapter drives the primary display, OpenGL is preferred because Qt Quick / Direct3D 11 may lose per-pixel window transparency on some configurations. Other configurations use a platform-oriented priority with fallback backends.

**Important:** this is not a universal hard binding of every rendering operation to a specific physical GPU. The application detects the primary display adapter and selects a preferred Qt backend; actual GPU scheduling is still controlled by the OS, driver, Qt and display configuration. The goal is to use the GPU already driving the display where possible, avoiding unnecessary use of the discrete GPU. This is especially relevant to hybrid-graphics laptops and may reduce cross-adapter traffic and power consumption.

### Platforms and testing status

| Platform | Status |
|---|---|
| Windows 11 | Main development and tested platform |
| Linux | Some platform-specific code paths are implemented, but the application has not been fully tested there. It may run, but this is not guaranteed |
| Other operating systems | Not tested; compatibility is not claimed |

On Linux, behaviour depends on the display session (Wayland/X11), desktop environment/compositor, audio stack, drivers and installed system libraries. For example, Wayland has no standard client-side protocol for requesting background blur, so the application uses its in-app blur instead.

### Tested configurations

**Laptop**

- Acer Nitro V15 ANV15-51
- Intel Core i5-13420H
- 16 GB DDR5 RAM
- NVIDIA GeForce RTX 2050, 4 GB VRAM
- Windows 11 (build 26100.1742)
- Python 3.10.6
- Hybrid graphics; the integrated GPU drives the display

**Desktop PC**

- AMD FX-4300
- 16 GB DDR3 RAM
- NVIDIA GeForce RTX 3050, 8 GB VRAM
- Windows 11

These are the configurations on which the application was launched and tested. They are not minimum or recommended system requirements and do not guarantee compatibility with every similar system.

### Requirements

- Python **3.10 or newer** (Python 3.10.6 was used during testing).
- Dependencies listed in `python/requirements.txt`.
- A compatible audio output device and driver.
- Compatible Qt/PySide6 and graphics drivers for the graphical interface.

Main dependencies include PySide6, PyAV, NumPy, sounddevice, pedalboard, Mutagen, Pillow and pynng. Additional WinRT packages are installed on Windows through environment markers in the requirements file.

### Running from source

The following commands target Windows and assume the repository root as the starting directory:

```powershell
cd python
py -3.10 -m venv .venv
.\.venv\Scripts\Activate.ps1
python -m pip install --upgrade pip
pip install -r requirements.txt
python ui.py
```

The `python` directory also contains `start_uni_audio.bat`, which launches the UI through `pythonw` without a console window. It first looks for `python/venv/Scripts/pythonw.exe`; otherwise, it uses `pythonw` from PATH.

The UI normally starts the backend automatically. For diagnostics, the backend can also be launched separately from the `python` directory:

```powershell
python backend.py
```

### Graphics configuration overrides

The `UNI_AUDIO_GFX` environment variable can be used to inspect or override the preferred graphics backend. Supported values: `auto`, `vulkan`, `d3d11`, `d3d12`, `opengl`, `software`.

For example, in PowerShell:

```powershell
$env:UNI_AUDIO_GFX = "auto"
python ui.py
```

Overriding the backend may affect transparency, stability and performance. It is primarily intended for troubleshooting.

### Project structure

- `python/uni_audio/ui/` — PySide6, Qt Quick/QML, window and user interface.
- `python/uni_audio/backend/` — separate backend process.
- `python/uni_audio/audio_engine.py`, `decoder.py`, `effects.py` — decoding, audio engine and DSP.
- `python/uni_audio/protocol.py`, `ipc_server.py`, `ui/ipc_client.py` — IPC protocol and communication.
- `python/uni_audio/stream_server.py` — HTTP audio streaming.
- `python/scripts/` — helper, diagnostic and maintenance scripts.
- `native/` — C++ implementation source code, published together with this README update.

### Development approach and C++ port

The project was **"vibe-coded"**, with AI tools used extensively during development. However, the code was not simply generated and left unchecked: the application was run and tested, its behaviour was reviewed, and issues found during development were investigated and fixed. Development, integration and testing were handled by **one person — the project author**.

The UNI Audio C++ port has moved beyond the planning stage: **the C++ implementation is being published in the Git repository together with this README update**. Its source code is located in the separate `native/` directory.

At this stage, the application builds and runs as a regular user process with medium integrity level (without elevation to administrator). The core functionality is working, although a couple of smaller features are not functional yet. The C++ version is being published with these known limitations: it is an ongoing development build, not a claim that the port is complete or fully validated.

One goal of publishing the implementation is to make it available to a wider group of people. If it attracts other developers and testers, they can help test it earlier across more platforms, system configurations and hardware variations, identify compatibility issues sooner and provide feedback. Further testing and fixes will still be necessary.

The port involves technical and architectural challenges, so no completion date is promised. The Python version remains the project's tested primary implementation; the C++ version will continue to evolve as testing progresses and the remaining issues are addressed.

### Known limitations

- Linux support has not been confirmed through full application testing.
- Native window effects and media-key integration depend on the OS, compositor, desktop environment and drivers.
- Actual format support depends on the codecs available to the PyAV/FFmpeg environment.
- LAN streaming must be explicitly enabled; consider your network security before enabling it.

### License

This project is distributed under the license provided in [`LICENSE`](LICENSE).
