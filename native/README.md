# UNI Audio — C++ port

Полный перенос Python-приложения «UNI Audio» на C++20 / Qt 6. Сохранены: два независимых процесса, QML-интерфейс
(файлы `qml/` — те же, что в Python-версии), JSON-протокол, настройки, очередь, эффекты, лимитер, экспорт,
HTTP-трансляция, медиа-кнопки, трей.

Исполняемые файлы: **`uni_audio_backend`** (источник истины, звук, трей, IPC-сервер) и **`uni_audio_ui`** (QML-клиент;
сам запускает backend, если он не работает). Параметры командной строки те же (`--no-tray --verbose --no-media-keys`,
`--gfx vulkan|d3d11|d3d12|opengl|software --verbose --no-autostart`, пути файлов).
`--play [пути]` у обоих файлов запускает воспроизведение без окна: без путей продолжается прошлая сессия,
уже работающему backend команда передаётся (backend понимает пути и без `--play`).

## Сборка на Windows 11 (MSVC 2022)
1. Visual Studio 2022 (нагрузка «Разработка классических приложений на C++»), CMake ≥ 3.21, Git.
2. Qt 6.5+ (рекомендуется 6.8 LTS) для **MSVC 2022 64-bit** + модуль **Qt 5 Compatibility Module** (нужен `Qt5Compat.GraphicalEffects`).
3. PowerShell: `.\build_windows.ps1 -QtDir C:\Qt\6.8.1\msvc2022_64`
   Скрипт сам поставит через vcpkg (манифест `vcpkg.json`) FFmpeg(+mp3lame), PortAudio, TagLib (первый раз 15–40 мин),
   соберёт Release и положит готовый комплект с DLL в `dist\`.

## Сборка на Linux
См. `build_linux.sh` (нужен Qt ≥ 6.5 для QtQuick.Effects).

## Тесты
`cmake -DUNI_BUILD_TESTS=ON ...` → `uni_tests` (протокол, настройки, лимитер, декодер, медиа, контроллер/IPC).

Структура: `src/common` (протокол, настройки, i18n, пути), `src/backend` (audio, media, controller, IPC, трей, media keys),
`src/ui` (мост QML, IPC-клиент, диалоги, связка с оболочкой), `qml/`.

Окно, фон, настройки, выбор файлов, выбор рендера и трей берутся из [Uni_GUI](https://github.com/Uni-Vale/Uni_GUI).
CMake использует копию рядом с репозиторием (`../../Uni_GUI`) или скачивает её с GitHub (нужен git);
свой путь: `-DUNI_GUI_DIR=...`. Подробности отличий от Python — в `PORTING_NOTES.md`.
