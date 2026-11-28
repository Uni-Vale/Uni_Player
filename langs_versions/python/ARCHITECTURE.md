# Архитектура UNI Audio

## 1. Цели и принципы

1. **Backend — источник истины.** Очередь, текущий трек, позиция, настройки DSP и
   устройство вывода живут в backend-процессе. UI не хранит аудиологику.
2. **Два независимых процесса.** Падение/закрытие UI не останавливает музыку.
   Backend может работать с иконкой в трее или headless.
3. **Минимальная нагрузка.** Никакого декодирования видео, никакой обработки
   сэмплов в UI, один преаллоцированный ring buffer, DSP только при включённом
   эффекте, обновления UI с ограниченной частотой.
4. **Честные ограничения платформы.** Vulkan, DWM acrylic, Wayland blur и смена
   аудиоустройства обрабатываются с fallback и понятным логированием, а не
   падением.

## 2. Схема процессов

```
┌──────────────────────── Backend process ────────────────────────┐
│ Qt/CoreApplication (main)                                        │
│  ├─ BackendController — очередь, repeat/shuffle, настройки        │
│  ├─ TrayController — QSystemTrayIcon (опционально)               │
│  └─ QTimer 50 ms: команды + poll событий двигателя               │
│                                                                   │
│ IpcServerThread (asyncio)                  AudioEngine            │
│  ├─ receive: JSON-команды                 ├─ DecoderWorker       │
│  ├─ publish: state/progress (10 Hz)       │   PyAV → resample    │
│  └─ send: acks/errors                     └─ PortAudio callback  │
│                                               ring → speed DSP   │
└───────────────────────────────┬───────────────────────────────────┘
                                │  scripts/data_transfer.py
                                │  pynng.Pair0, JSON
┌───────────────────────────────┴───────────────────────────────────┐
│ UI process (PySide6/QML)                                          │
│  ├─ UiIpcClient (asyncio thread, auto-reconnect)                  │
│  ├─ UiBridge (QObject) — свойства/команды/QueueModel              │
│  ├─ graphics bootstrap — Vulkan/D3D/GL + выбор GPU                │
│  ├─ window_effects — DWM/KWin blur, прозрачность                  │
│  └─ QML: только отрисовка, без QWebEngine                         │
└───────────────────────────────────────────────────────────────────┘
```

## 3. Транспорт и протокол

### 3.1 `scripts/data_transfer.py`

Класс `DataTransfer` — обёртка над `pynng.Pair0` с JSON-сообщениями, asyncio-lock
для одновременной отправки из receive/send/publish задач и зачисткой endpoint.

Платформенная особенность:

- **Linux/macOS** — `ipc://` (Unix domain socket).
- **Windows** — wheel-пакет `pynng 0.9.0` не реализует `ipc://`/`winpipe://`.
  Поэтому transport автоматически использует **loopback TCP**
  `tcp://127.0.0.1:<port>`. Backend выбирает свободный порт и атомарно публикует
  его в JSON-endpoint-файле (`%TEMP%\uni_audio_player.ipc`); UI читает порт при
  каждом переподключении. Это тот же локальный IPC, только другой транспорт.

### 3.2 Конверт

```json
{
  "v": 1,
  "kind": "command | hello | state | progress | ack | error",
  "id": "request-id",
  "cmd": "seek",
  "data": { "...": "..." },
  "ts": 1234567890.0
}
```

Команды:

`play`, `pause`, `toggle`, `stop`, `next`, `previous`, `seek`,
`set_speed`, `set_volume`, `set_fade`, `set_reverb`, `set_echo`, `open_paths`,
`play_index`, `remove_index`, `clear_queue`, `set_repeat`, `set_shuffle`,
`request_state`, `shutdown`.

Валидация и нормализация находятся в `uni_audio/protocol.py`: whitelist команд,
версия протокола, проверка типов, ограничение speed/volume/параметров эффектов,
защита от bool-как-числа, лимит длины путей и количества элементов.

### 3.3 Что и когда отправляется

- **state** — полный снимок, только при смене `state_version` (трек, очередь,
  настройки, устройство, ошибка). Содержит cover PNG data-URL со скруглёнными
  прозрачными углами.
- **progress** — позиция/статус/buffering каждые 100 мс при активном
  воспроизведении, 500 мс в idle.
- **ack/error** — на каждую команду с `id`.
- **hello** — UI при подключении; backend форсирует полный state, поэтому
  переподключение всегда синхронизирует актуальную позицию и обложку.

UI-поток отправляет команды в очередь; поток IPC клиента имеет независимый
receive-loop и при потере heartbeat/сокета пересоздаёт dialer с экспоненциальным
backoff. Backend после send-failure считает UI отключённым и перестаёт
публиковать, пока не придёт новый `hello`.

## 4. Backend

### 4.1 Потоки

1. **Qt main** — команды от tray/IPC, pump событий двигателя (50 мс), настройка
   очереди, tray. Все мутации состояния контроллера выполняются здесь, поэтому
   логика repeat/shuffle не требует тяжёлых блокировок.
2. **ipc-server** — asyncio-loop; receive → валидация → `SimpleQueue`
   контроллера; публикация state/progress; acks.
3. **audio-decoder** — PyAV demux/decode только выбранной аудиодорожки; ресемплинг
   в частоту активного устройства; prebuffer 0.30 с; запись в ring buffer.
4. **PortAudio callback** — единственный realtime-поток: читает ring, делает
   линейную интерполяцию для скорости, применяет DSP, громкость, clip и пишет
   в выходной буфер. Не делает I/O и не ждёт декодер.
5. **device-watcher** — раз в 1.8 с опрашивает *настоящее* системное
   устройство вывода по умолчанию (Windows Core Audio `IMMDeviceEnumerator`,
   Linux `pactl`/`wpctl`). Сравнивает стабильную подпись endpoint-а, а не
   закэшированный PortAudio-индекс; при смене переоткрывает поток и, если
   sample rate изменился, перезапускает декодер с сохранением позиции. Если
   PortAudio ещё не видит новый endpoint, список устройств один раз
   перестраивается (`sd._terminate`/`_initialize`) и выбирается fallback.
6. **media-keys** — Windows: SMTC-сессия (`winrt`, кнопки Bluetooth-гарнитур/AVRCP)
   + `RegisterHotKey` для клавиатуры в отдельном message-loop потоке, дубли
   от двух источников отбрасываются;
   Linux MPRIS 2 (QtDBus) с X11 `XGrabKey` fallback. Кнопки гарнитуры
   складываются в очередь и выполняются в Qt main.
7. **path-scan (ThreadPoolExecutor, 1 worker)** — разворачивает Drag & Drop
   папки, не блокируя Qt main.

### 4.2 Ring buffer и декодирование

`AudioRingBuffer` — преаллоцированный float32-массив `2.2 s × sample_rate × 2 ch`.
Внутри — короткий mutex только на копирование. Есть `generation`:
callback делает `peek_into` → вычисляет блок → `discard`; если между ними был
seek/flush, `discard` не срабатывает и блок глушится, а не проигрывает старые
данные.

Декодер:

- `container.demux(audio_stream)` — видео-пакеты не демультируются;
- `av.AudioResampler(format="flt", layout="stereo", rate=device_rate)`;
- `attached_pic` декодируется только для обложки, обычные video streams не
  трогаются;
- seek: `container.seek(position × AV_TIME_BASE)`, новый resampler, обрезка
  первых сэмплов по timestamp кадра;
- токены (`token`) на load/seek: события от старого трека отбрасываются;
- каждое событие — `loaded`/`ready`/`eof`/`error`, EOF фиксируется только
  после flush resampler.

### 4.3 Позиция и скорость

Позиция = `base_position + consumed_source_frames / output_rate`. Callback
увеличивает `consumed` на число исходных кадров после интерполяции. При скорости
`1.5×` за секунду аудиовыхода потребляется 1.5 секунды исходного таймлайна, что
совпадает с поведением varispeed. Позиция ограничивается длительностью.

Для seek callback на время prebuffer глушится (`buffering`), декодер очищает
ring и присылает `ready`; позиция выставляется на целевое значение.

### 4.4 DSP

`DspChain` создаётся в control-потоке и атомарно подменяется ссылкой. Старая
цепочка живёт до завершения текущего callback; параметры никогда не меняются
во время `process()`. Reverb и Delay — `pedalboard`. При отключённых эффектах
обработка полностью пропускается. Громкость сглаживается по блоку. Включение
эффектов не влияет на декодирование.

Порядок в callback: интерполяция скорости → короткий fade после seek → метр уровня
→ громкость → reverb/echo → **fade паузы (gate)** → **limiter** → вывод.

**Анти-клиппинг** (`uni_audio/limiter.py`). Жёсткий `np.clip` заменён look-ahead лимитером:
требуемое усиление `g = min(1, ceiling/peak)` по каждому сэмплу → скользящий минимум за
6 мс → два каскадных скользящих среднего (треугольное ядро: плавный изогнутый спуск,
достигающий нужного усиления ровно на пике; звук задерживается на 6 мс) → экспоненциальный
release 150 мс через `cummax` (без цикла по сэмплам). Потолок 0.99, то есть лимитер
включается только при реальном выходе за 0 dBFS; ниже потолка сигнал проходит бит-в-бит.
Потолок 0.95 и короткая атака 3 мс красили звук на плотных мастерах и басе — отказались.
Гарантия «выход ≤ потолок» проверена тестами.

**Скорость 1.0.** При нормальной скорости сэмплы копируются без интерполяции, а дробная
фаза сбрасывается. Раньше после любого изменения скорости дробная фаза оставалась навсегда,
и линейная интерполяция с постоянной долей работала как ФНЧ — тембр глох до перезагрузки трека.
Если сигнал ниже потолка, блок проходит только через линию задержки. При паузе/seek
состояние лимитера сбрасывается, чтобы старый звук не попал в новый трек. Тот же лимитер
стоит в `exporter.py`.

**Очередь и папки** (`uni_audio/library.py`). `walk_folder` отдаёт файлы папки в порядке
«свои файлы, затем подпапки по именам, рекурсивно»; каждый `ScannedTrack` помнит `root` и
`rel_dir`, группа = имя последней папки (`group_label`). `FolderWatcher` — поток-опрос:
сравнивает *множество* медиафайлов между сканами (поэтому правка тегов/обложки не
вызывает реакции), новый файл подтверждается, когда его размер не меняется два скана
подряд (идёт копирование), пропажа — после двух сканов и `os.path.exists`; недоступный
корень не считается массовым удалением. Файлы, созданные самим плеером (экспорт),
передаются в `is_ignored` и не добавляются. Изменения применяются в `pump()` на основном
потоке, текущий трек сохраняет позицию в очереди. `play_index(direction=±1)` пропускает
отсутствующие файлы не более одного круга; явный клик по отсутствующему только сообщает.

**Плавная пауза.** `_gate` (0…1) — прогресс fade. Пока `desired_play` истинно, callback
поднимает его к 1, после паузы опускает к 0 за `fade_ms` (smoothstep-кривая); fade
применяется *после* эффектов, поэтому хвост reverb затухает вместе с сухим сигналом.
Пока `_gate > 0`, callback продолжает читать ring, так что позиция остаётся точной.
Новый трек (`load`) начинается с `_gate = 0`, т. е. тоже нарастает. `stop` ставит
отложенную перемотку: `poll()` делает `seek(0)`, когда fade дошёл до нуля.
Длительность — настройка `fade_ms` (команда `set_fade`, 0–1500 мс, хранится в settings.json).

**Метр для обложки.** `AudioEngine._update_level` считает не абсолютную громкость, а
превышение быстрой огибающей (самый громкий ~5 мс срез блока, release 80 мс) над
медленным средним (τ = 1.6 с) в dB, плюс небольшая доля абсолютной громкости. Громкий
плотный трек больше не «залипает» на 1.0, а каждый удар поднимает значение. Максимум
между двумя чтениями удерживается (peak-hold), UI получает уровень с частотой ~30 Гц.

### 4.5 Смена устройства

`uni_audio/output_devices.py` — отдельный слой выбора вывода:

- `DefaultOutputMonitor` опрашивает реальный системный микшер: Windows Core
  Audio (`IMMDeviceEnumerator::GetDefaultAudioEndpoint` через ctypes COM),
  Linux PipeWire/PulseAudio (`pactl get-default-sink` + описание sink, либо
  `wpctl inspect @DEFAULT_AUDIO_SINK@`). Подсказка — имя + стабильный
  идентификатор, а не PortAudio-индекс.
- `select_candidates()` упорядочивает PortAudio-устройства: системный default
  → PortAudio default → остальные, с предпочтением WASAPI на Windows и
  PipeWire/Pulse на Linux. `UNI_AUDIO_DEVICE` по-прежнему принудительно
  выбирает индекс/имя.
- Для устройства выбирается поддерживаемая частота (по умолчанию, иначе 48/44.1
  кГц), 1–2 канала.

Watcher сравнивает `signature = (hostapi, name, sample_rate)` и подпись
системного default. Если endpoint исчез, индекс PortAudio стал невалидным или
default сменился, поток закрывается и открывается первый доступный кандидат;
при полном провале список PortAudio перестраивается один раз и пробуются
свежие кандидаты. Ошибка отправляется в UI только при изменении текста, чтобы
retry раз в 2.5 с не превращался в поток уведомлений. Если системный default
недоступен, но удалось открыть fallback-устройство, оно удерживается 30 с перед
повторной попыткой, чтобы не рвать звук каждые 1.8 с. Если частота/каналы
совпадают и ring ещё валиден, prebuffer сохраняется; иначе декодер
перезапускается с текущей позицией.

### 4.6 Очередь и метаданные

Папки сканируются по списку медиа-расширений с лимитом 5000 файлов, без
symlink-циклов. Метаданные и обложка извлекаются декодером при загрузке трека.
Обложка уменьшается Pillow до 512 px, получает прозрачные скруглённые углы
(`COVER_RADIUS_RATIO`, тот же радиус, что у карточки в UI) и кодируется PNG с
alpha; передаётся как data-URL. Огромные теги обрезаются.

**Изменение обложки (ПКМ).** `covers.apply_set/apply_remove/apply_reset` переписывают
встроенную картинку самого файла через `mutagen` (ID3 APIC, FLAC picture, MP4 `covr`,
Vorbis/Opus `METADATA_BLOCK_PICTURE`, ASF `WM/Picture`, APEv2). Контроллер выполняет это
в потоке `cover-edit`: `AudioEngine.release_file()` затухает, закрывает дескриптор
декодера (`DecoderWorker.request_release`) — читаемый файл нельзя менять под декодером —
после записи `restore_file()` открывает трек заново с той же позиции и состоянием
play/pause. Перед первой правкой исходная встроенная картинка сохраняется в
`config/covers/<sha1>_orig.*` (или маркер «не было»), откуда её возвращает «Вернуть
исходную». Не поддерживаемый формат или файл только для чтения → откат к player-only
override (`config/covers/<sha1>.*`) и честное уведомление. Экспорт встраивает текущую
обложку (`original_cover`: custom > embedded > folder, «удалена» → без обложки).
Повтор/шаффл/auto-next реализованы в контроллере.

### 4.7 Трей и завершение

`QSystemTrayIcon` с меню Play/Pause, Prev, Next, Open UI, Quit. Если трей
недоступен, backend продолжает работать. `--no-tray` использует
`QCoreApplication` и не требует графической сессии.

Завершение: остановка watcher → остановка декодера → закрытие PortAudio →
остановка IPC-потока → сохранение настроек → снятие lock. UI закрывается
отдельно и backend не останавливает.

### 4.8 HTTP-трансляция (`stream_server.py`)

Callback после эффектов и плавной паузы, но *до* громкости устройства, передаёт блок в
`StreamHub.push` (копия в ограниченную очередь; никакого кодирования в real-time потоке).
Громкость устройства применяется после DSP (эффекты линейны), поэтому ответвление видит
сигнал с единичной громкостью. Поток кодировщика применяет громкость трансляции и свой
`LookaheadLimiter`, кодирует MP3 (libmp3lame через PyAV, «сырые» пакеты) и раздаёт
байты слушателям (`ThreadingHTTPServer`: `/stream`, `/`, `/status`). Без слушателей
кодирование не выполняется; при паузе кодировщик по часам генерирует тишину. Медленный
клиент отключается (очередь ограничена), слушателей не более 10, по умолчанию bind на
127.0.0.1.

### 4.9 Локализация и состояние

`i18n.tr()` — русский текст является ключом, английский берётся из `i18n_en.EN`
(тест проверяет полноту таблицы и совпадение плейсхолдеров). QML использует синглтон
`Tr.s()`; его `lang`/`dict` приходят из моста, поэтому все привязки пересчитываются при
смене языка. Всё состояние (`SettingsStore`, атомарная запись) пишет только backend:
UI отправляет `set_language`, `set_stream`, `set_last_dir`. Очередь восстанавливается
из сохранённых источников и последнего трека (на паузе, с позиции).

## 5. UI

### 5.1 Графический bootstrap

`uni_audio/ui/graphics.py` выполняется **до** создания `QGuiApplication`:

1. Если Linux и есть Wayland — задаётся `QT_QPA_PLATFORM=wayland;xcb` (с
   fallback на X11), `QT_QUICK_CONTROLS_STYLE=Basic`.
2. `enumerate_vulkan_devices()` через ctypes/Vulkan loader.
3. Выбор GPU основного монитора:
   - Windows: DXGI `EnumAdapters1/EnumOutputs` → сравнение прямоугольника
     основного монитора → LUID → сопоставление с
     `VkPhysicalDeviceIDProperties.deviceLUID`.
   - Linux: `/sys/class/drm` connected-коннектор (eDP/LVDS/HDMI/DP) →
     PCI vendor/device → Vulkan vendor/device.
4. `QT_VK_PHYSICAL_DEVICE_INDEX=<index>` и `QSG_RHI_BACKEND=vulkan`.
5. Fallback: D3D11 на Windows, OpenGL на Linux, с записью причины.
6. `QQuickWindow.setGraphicsApi(Vulkan)` до создания QML-окна.

`QSG_INFO` не включается по умолчанию, но фактический API (`window.graphicsApi()`)
и backend scene graph логируются; `sceneGraphError` обрабатывается. Если
Vulkan недоступен, приложение не «молча» рисует не тем API, а пишет warning с
подсказкой `--gfx d3d11/opengl`.

Проверено на Windows 11: при наличии Intel UHD и NVIDIA RTX 2050 определяется
Intel UHD как GPU основного монитора, его индекс передаётся Qt через
`QT_VK_PHYSICAL_DEVICE_INDEX`; UI реально запускается с `GraphicsApi.Vulkan` и
рендерит сцену (сняты скриншоты), а выбор backend/устройства прозрачно
логируется.

### 5.2 Окно, прозрачность, blur

- `Window { color: transparent; flags: FramelessWindowHint }`.
- Фон — QML `Rectangle` с настраиваемой альфой; ползунок прозрачности меняет
  коэффициент стеклянной поверхности.
- Единая геометрия: `Theme.radiusWindow` (24 px) используется и QML-маской
  `windowMask`, и нативным регионом окна (`QWindow.setMask` →
  `SetWindowRgn`/X11 shape). Все полноэкранные слои фона (gradient, artwork
  blur, highlight, border) находятся внутри одной `OpacityMask`-группы.
- Windows 11: `DwmSetWindowAttribute(DWMWA_SYSTEMBACKDROP_TYPE=ACRYLIC)`;
  `DWMWCP_DONOTROUND`, чтобы DWM не накладывал свой радиус поверх 24 px
  QML-региона; legacy acrylic через `SetWindowCompositionAttribute`.
- KDE/X11: `_KDE_NET_WM_BLUR_BEHIND_REGION` получает тот же скруглённый
  регион, а не полный прямоугольник.
- Wayland: blur-behind — политика композитора; клиентского стандарта нет.
  UI логирует ограничение и использует GPU-blur обложки (`MultiEffect`) как
  визуальный fallback. Окно остаётся полупрозрачным; QML-маска даёт
  прозрачные скруглённые углы.
- Обложка дополнительно скруглена в Pillow (`round_cover`, PNG с alpha), а в
  UI наложена `OpacityMask` с `Theme.radiusCover` (22 px), поэтому острые
  пиксели не выглядывают даже при сбое эффекта.

### 5.3 QML и мост

`UiBridge(QObject)` отдаёт QML:

- `player` (`QVariantMap`) — статус, позиция, длительность, громкость, скорость,
  эффекты, устройство, трек, ошибка;
- `coverSource` — data-URL;
- `queueModel` (`QAbstractListModel`) + notifying `count`;
- `connected`, `backendStarting`, `errorText`, `graphicsInfo`, `blurInfo`;
- слоты команд (`togglePlay`, `stopPlayback`, `seekTo`, `setReverb`,
  `openPaths`, `launchBackend`, …).

QML не вызывает аудио-библиотеки. Входящие сообщения обрабатываются в GUI-потоке
таймером 25 Гц; обновление прогресса 10 Гц, а не на каждый аудиосэмпл. Очередь
обновляется только при изменении списка. В окне нет `QWebEngineView` и других
браузерных движков.

Ошибки дедуплицируются: повторный снапшот с тем же `error` не открывает
закрытый пользователем toast, а штатные события (`loaded`, `ready`, `device`,
автозапуск) не создают уведомлений. `event`-сообщение считается ошибкой только
при `severity=error`/`level=error`.

### 5.4 Один экземпляр UI

`QLockFile` защищает от второго процесса. Первый UI слушает loopback TCP-порт и
публикует его в state-dir; второй UI подключается к этому порту, просит
`raise_()` и сразу завершается. Loopback используется вместо QLocalServer,
чтобы механизм одинаково работал в Windows и sandbox-окружениях.

При старте UI, если published backend-endpoint не отвечает, `backend_control`
запускает `python -m uni_audio.backend` detached (на Windows — через
`pythonw.exe`). Повторные попытки ограничены backoff-ом, а `QLockFile` backend-а
не даёт создать второй экземпляр. Это фоновое состояние отображается как
`backendStarting`, без toast-уведомления.

## 6. Производительность

- UI обновляет прогресс 10 Гц и только прогресс, не полный snapshot очереди.
- Полный state отправляется только при изменении версии.
- QML-анимации короткие и событийные; нет постоянных таймерных анимаций на
  каждый кадр. Blur и маски — статические слои, перерисовываются только при
  смене обложки/размера.
- Backend callback не делает I/O, не берёт lock на DSP, не копирует весь ring.
- Декодер спит, когда ring заполнен, эффекты обходятся при `enabled=false`.
- Все обновления устройства/дисплея — низкочастотные (1.8 с / 100 мс).

## 7. Надёжность и ошибки

- Повреждённый файл → `error`-событие декодера, состояние ERROR, UI показывает
  toast; backend остаётся жив.
- Обрыв IPC → UI переподключается, backend продолжает воспроизведение.
- Смена/пропажа аудиоустройства → выбор нового default, fallback, refresh
  PortAudio при необходимости, сохранение позиции. Повторяющаяся ошибка не
  спамит UI: состояние меняется только при новом тексте ошибки.
- Медиа-кнопки гарнитуры обрабатываются в backend (Windows `RegisterHotKey`,
  Linux MPRIS/X11), поэтому продолжают работать при закрытом UI.
- Уведомления/тосты — только ошибки. Штатные события (старт/пауза, смена
  трека, автозапуск backend, смена устройства) не показываются.
- Seek/load во время декодирования защищены токенами и generation ring buffer.
- Ограничение размера IPC-сообщений, валидация всех команд.
- `QLockFile` для одного backend и одного UI; stale-lock recovery.
- Аккуратное завершение потоков с bounded join.

## 8. Структура проекта

```
backend.py / ui.py              тонкие CLI-обёртки
scripts/data_transfer.py        pynng JSON-транспорт + Windows endpoint
uni_audio/
  protocol.py, constants.py     конверт, whitelist команд, лимиты
  decoder.py, ring_buffer.py    PyAV-декодер и SPSC ring
  output_devices.py             Core Audio/PipeWire default + PortAudio выбор
  audio_engine.py               PortAudio callback, hot-swap устройств, позиция
  media_keys.py                 Windows hotkeys, Linux MPRIS/X11
  effects.py                    pedalboard-цепочка
  limiter.py                    look-ahead лимитер (анти-клиппинг, плеер и экспорт)
  metadata.py, icons.py         Pillow: теги, скруглённые обложки, иконка
  covers.py                     обложка: запись в файл (mutagen), бэкап, player-override
  controller.py, settings.py    очередь, auto-next, настройки
  ipc_server.py, backend/app.py IPC-сервер, media-keys и tray backend
  ui/graphics.py                Vulkan/DXGI/DRM bootstrap
  ui/window_effects.py          DWM/KWin blur, единая маска скругления
  ui/backend_control.py         автозапуск backend и liveness-проверка
  ui/ipc_client.py, bridge.py   фоновый клиент и QML-мост
  ui/qml/                       QML-интерфейс и компоненты
tests/test_core.py              unittest без аудиоустройства
```

## 9. Проверки

Автоматически: `python -m unittest discover -s tests -v` (включая прозрачные
скруглённые обложки, запись обложки в MP3/FLAC/WAV, экспорт с обложкой, лимитер,
fade паузы и метр обложки, выбор устройства по системной подсказке).

Вручную проверено на Windows 11 / Python 3.10 / WASAPI:
- запуск backend без UI, старт UI позже и автоматическое подключение;
- закрытие UI во время воспроизведения, backend продолжает играть;
- повторное открытие UI, полная синхронизация;
- seek, speed 1.5×, reverb, auto-next по коротким трекам;
- видео MP4 с H.264+AAC: извлекается только AAC;
- Vulkan на Intel UHD, DWM acrylic, скриншоты UI;
- автозапуск backend из UI и переподключение без toast-уведомлений;
- смена устройства вывода по умолчанию с сохранением позиции; fallback при
  исчезновении Bluetooth-устройства;
- медиа-кнопки гарнитуры при закрытом UI (Windows `RegisterHotKey`);
- скруглённая обложка и общая маска окна/фона;
- чистый shutdown по команде и выход UI по smoke-test.

## Эффектный хвост и выбор вывода

`AudioEngine._audio_callback` при `fx_tail` применяет «gate» паузы до DSP, а `_tail_step` продолжает прогонять тишину через эффекты, пока пик не опустится ниже 1e-4 (или 25 с). Режим вывода задаётся `set_output_mode(auto, key)`; в ручном режиме `_watch_manual` следит за устройством, при потере `_lose_output` ставит паузу, закрывает поток и блокирует `play()`/автозапуск (`output_lost` в состоянии).

## IPC: один UI и внешние клиенты

Транспорт — `pynng.Pair1` в polyamorous-режиме на стороне backend. Первый пир, приславший `hello` с `client: "ui"`, становится UI (`_ui_pipe`); любой другой пир — внешний клиент (`uni_audio/api.py`). Команды внешних клиентов получают внутренний `request_id` (`api-N`); ответы (`ack`/`error`/`state`) адресуются только их пайпу. Состояние, прогресс и уровень рассылаются только UI-пайпу. Освобождение UI-пайпа отслеживается через `add_post_pipe_remove_cb`.
