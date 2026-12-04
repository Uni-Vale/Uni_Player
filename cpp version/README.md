# UNI Audio — C++ port

Полный перенос Python-приложения «UNI Audio» на C++20 / Qt 6. Сохранены: два независимых процесса, QML-интерфейс
(файлы `qml/` — те же, что в Python-версии), JSON-протокол, настройки, очередь, эффекты, лимитер, экспорт,
HTTP-трансляция, медиа-кнопки, трей.

Исполняемые файлы: **`uni_audio_backend`** (источник истины, звук, трей, IPC-сервер) и **`uni_audio_ui`** (QML-клиент;
сам запускает backend, если он не работает). Параметры командной строки те же (`--no-tray --verbose --no-media-keys`,
`--gfx vulkan|d3d11|d3d12|opengl|software --verbose --no-autostart`, пути файлов).

## Сборка на Windows 11 (MSVC)

Нужны только Visual Studio и Git-независимый набор: скрипт сам скачает FFmpeg и соберёт PortAudio/TagLib.

1. **Visual Studio 2022 или новее** с нагрузкой «Разработка классических приложений на C++»
   (компоненты: MSVC x64/x86, Windows 11 SDK, CMake для Windows). CMake и Ninja из комплекта VS скрипт находит сам.
2. **Qt 6.5+** для MSVC 2022 64-bit. Либо установите Qt Online Installer (модули: Qt Quick, Qt 5 Compatibility
   Module, Qt Shader Tools, Qt Image Formats) и передайте путь, либо позвольте скрипту скачать Qt 6.8.2 сам:
   `-DownloadQt`.
3. В терминале (обычном, **не** от администратора):

```powershell
python build_windows.py --qt-dir C:\Qt\6.8.2\msvc2022_64
```

Скрипт (`build_windows.py`, только стандартная библиотека Python 3.8+) сначала проверяет инструменты —
Visual Studio с C++ workload, Windows SDK с C++/WinRT и `WindowsApp.lib`, CMake и генератор VS, `tar.exe`,
Qt 6.5+ с нужными модулями (`QtQuick.Controls`, `Qt5Compat.GraphicalEffects`, `QtQuick.Effects`), свободное
место и доступность сети, — и только потом собирает: зависимости в `.deps` (FFmpeg 7.1 shared prebuilt,
PortAudio 19.7 static, TagLib 2.0.2 static + utfcpp; кэшируются между запусками), конфигурация VS-генератором,
сборка, `windeployqt` в `dist\`. В конце папке `dist` выставляется **средняя целостность** (`icacls
/setintegritylevel`), чтобы обычный пользователь мог с ней работать, и проверяется, доступны ли каталоги
`%LOCALAPPDATA%\UNI Audio` / `%APPDATA%\UNI Audio` для записи.

Полезные параметры: `--check-only` (только проверка инструментов), `--tests` (собрать и прогнать `uni_tests`),
`--skip-deps`, `--clean`, `--no-deploy`, `--fix-appdata` (починить права/целостность каталогов состояния),
`--no-integrity`, `-j N`, `--deps-dir/--build-dir/--dist-dir`, `--config Debug`.

Альтернатива — тот же сценарий на PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File .\build_windows.ps1 -QtDir C:\Qt\6.8.2\msvc2022_64
```

Запуск: `dist\uni_audio_ui.exe`.

Альтернатива для тех, кто собирает зависимости сам: манифест `vcpkg.json` (ffmpeg с mp3lame, portaudio, taglib);
`cmake` подхватит их из toolchain-файла vcpkg.

## Сборка на Linux
См. `build_linux.sh` (нужен Qt ≥ 6.5 для QtQuick.Effects; FFmpeg/PortAudio/TagLib — из пакетов или vcpkg).

## Тесты
`cmake -DUNI_BUILD_TESTS=ON ...` → `uni_tests` (протокол, настройки, лимитер, декодер, медиа, контроллер/IPC).
На Windows: `.\build_windows.ps1 -Tests`, затем `build\tests\Release\uni_tests.exe`.

## Состояние проверки
Windows 11 24H2 (build 26100), MSVC 19.51 (VS 2026 Build Tools), Qt 6.8.2 msvc2022_64, FFmpeg 7.1:
все цели собираются без ошибок, `uni_tests` — **96 тестов, 0 падений**; backend поднимает WASAPI-вывод,
слушает IPC и отвечает на команды (ack/state/progress), регистрирует SMTC; UI запускается на d3d11,
сам стартует backend и рендерит QML. Подробности и что ещё не проверялось — в `PORTING_NOTES.md`.

## Если программа «запускается только от администратора»
Прав администратора она не требует (манифест — `asInvoker`). Раньше при неудаче она **молча выходила**;
теперь показывает диалог с причиной и завершается с кодом 2. Типичные причины:

* Каталог состояния `%LOCALAPPDATA%\UNI Audio` создан запуском **от имени администратора** — обычному
  пользователю он недоступен (владелец `Администраторы`, высокий уровень целостности). Решение:
  закрыть программу и удалить/переименовать этот каталог; настройки лежат отдельно, в
  `%APPDATA%\UNI Audio`, и не пострадают.
* Программа запущена из **песочницы/терминала агента** (низкий уровень целостности) — Windows не даёт
  ей писать в профиль. Запускайте двойным щелчком в Проводнике.
* Уже работает другой экземпляр (включая забытый backend) — закройте его.

Диалог можно отключить для автотестов: `UNI_AUDIO_NO_DIALOG=1`.

Структура: `src/common` (протокол, настройки, i18n, пути), `src/backend` (audio, media, controller, IPC, трей, media keys),
`src/ui` (мост QML, IPC-клиент, графика, эффекты окна), `qml/`. Подробности отличий от Python — в `PORTING_NOTES.md`.
