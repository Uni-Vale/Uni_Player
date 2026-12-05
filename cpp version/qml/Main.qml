import QtQuick
import QtQuick.Window
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Effects
import Qt5Compat.GraphicalEffects
import "."

Window {
    id: appWindow
    width: 1180
    height: 760
    minimumWidth: 980
    minimumHeight: 650
    visible: false
    color: "transparent"
    flags: Qt.Window | Qt.FramelessWindowHint
    title: "UNI Audio"

    // Application settings come from the backend (persisted); glassOpacity is
    // the live value while the slider is dragged.
    readonly property var appCfg: bridge.player.app
    property real glassOpacity: 0.74
    readonly property bool glassOn: appCfg.glass
    readonly property real surfaceAlpha: glassOn ? glassOpacity : 1.0
    readonly property bool inAppBlur: appCfg.blur && glassOn
    readonly property bool aerogel: appCfg.ui_style === "aerogel"
    // 0 = standard body, 1 = Aerogel body.  Cross-fades only if animations are
    // on in the style being switched TO, over that style's transition time.
    // Deliberately a plain property, not a binding: the backend replaces
    // appCfg on every state push (~10 Hz), and a live binding would snap the
    // value back on each push and cut the cross-fade short.
    property real aeroMix: 0
    Component.onCompleted: aeroMix = aerogel ? 1 : 0
    NumberAnimation { id: aeroAnim; target: appWindow; property: "aeroMix"; easing.type: Easing.InOutCubic }
    onAerogelChanged: {
        var ms = 0;
        if (appCfg.animations) {
            var list = bridge.uiStyles;
            for (var i = 0; i < list.length; i++)
                if (list[i].id === appCfg.ui_style) ms = list[i].transition_ms;
        }
        aeroAnim.stop();
        if (ms <= 0) { aeroMix = aerogel ? 1 : 0; return; }
        aeroAnim.duration = ms;
        aeroAnim.to = aerogel ? 1 : 0;
        aeroAnim.restart();
    }
    property bool playlistOpen: false
    readonly property bool overlayOpen: settingsOpen || playlistOpen || browser.visible
    readonly property bool anyModal: overlayOpen || cropDialog.visible || propsDialog.visible || aboutDialog.visible
    Binding { target: Theme; property: "baseBlocked"; value: appWindow.anyModal }
    onAnyModalChanged: Theme.hintEpoch++
                                        || cropDialog.visible || propsDialog.visible || aboutDialog.visible
    onOverlayOpenChanged: if (overlayOpen) coverMenu.close()
    property bool settingsOpen: false

    onSettingsOpenChanged: Theme.hintEpoch++
    onPlaylistOpenChanged: Theme.hintEpoch++
    onActiveChanged: Theme.hintEpoch++

    Binding { target: Tr; property: "lang"; value: bridge.language }
    Binding { target: Tr; property: "dict"; value: bridge.translations }
    Binding { target: Theme; property: "animations"; value: appWindow.appCfg.animations }
    Binding { target: Theme; property: "aeroMix"; value: appWindow.aeroMix }
    Binding { target: Theme; property: "radiusWindow"; value: appWindow.appCfg.rounded ? 24 : 0 }

    // Compositors (tiling WMs) may force a window smaller than the layout's
    // minimum.  Instead of letting texts collapse onto each other, the whole
    // interface is scaled down uniformly to fit.
    readonly property real uiFit: Math.max(0.4, Math.min(1, width / 980, height / 650))
    Binding {
        target: appWindow
        property: "glassOpacity"
        value: appWindow.appCfg.glass_opacity
        when: !settingsPanel.draggingOpacity
        restoreMode: Binding.RestoreNone
    }

    // Aerogel settings: follow the backend, except while a slider is dragged
    // (then the live preview value is shown until the commit is echoed).
    property real aeroHaze: 0.60
    property real aeroScatter: 0.60
    property real aeroWarmth: 0.50
    property real aeroGrain: 0.50
    property real aeroBlur: 0.75
    property real aeroRim: 0.55
    property real aeroShine: 0.6
    property real aeroFlow: 0.5
    property real aeroVeil: 0.5
    Binding { target: appWindow; property: "aeroHaze"; value: appWindow.appCfg.aero_haze; when: settingsPanel.draggingKey !== "aero_haze"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroScatter"; value: appWindow.appCfg.aero_scatter; when: settingsPanel.draggingKey !== "aero_scatter"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroWarmth"; value: appWindow.appCfg.aero_warmth; when: settingsPanel.draggingKey !== "aero_warmth"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroGrain"; value: appWindow.appCfg.aero_grain; when: settingsPanel.draggingKey !== "aero_grain"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroBlur"; value: appWindow.appCfg.aero_blur; when: settingsPanel.draggingKey !== "aero_blur"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroRim"; value: appWindow.appCfg.aero_rim; when: settingsPanel.draggingKey !== "aero_rim"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroShine"; value: appWindow.appCfg.aero_shine; when: settingsPanel.draggingKey !== "aero_shine"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroFlow"; value: appWindow.appCfg.aero_flow; when: settingsPanel.draggingKey !== "aero_flow"; restoreMode: Binding.RestoreNone }
    Binding { target: appWindow; property: "aeroVeil"; value: appWindow.appCfg.aero_veil; when: settingsPanel.draggingKey !== "aero_veil"; restoreMode: Binding.RestoreNone }

    readonly property var player: bridge.player
    readonly property var track: player.track
    readonly property string status: player.status || "idle"
    readonly property bool playing: status === "playing"
    readonly property bool hasTrack: track !== null && track !== undefined
    readonly property real position: player.position || 0
    readonly property real duration: player.duration || 0
    readonly property bool busy: player.buffering || player.scanning || status === "loading"

    readonly property color statusColor: {
        if (bridge.backendStarting) return Theme.blue;
        if (!bridge.connected) return Theme.danger;
        if (status === "error") return Theme.danger;
        if (status === "playing") return Theme.success;
        if (status === "paused") return Theme.accent;
        if (status === "loading") return Theme.blue;
        return Theme.textMuted;
    }

    readonly property string statusText: {
        if (bridge.backendStarting) return Tr.s("запуск backend");
        if (!bridge.connected) return "backend offline";
        if (player.scanning) return Tr.s("сканирование");
        if (status === "playing") return Tr.s("воспроизведение");
        if (status === "paused") return Tr.s("пауза");
        if (status === "loading") return Tr.s("подготовка");
        if (status === "ended") return Tr.s("завершено");
        if (status === "error") return Tr.s("ошибка");
        return Tr.s("готово");
    }

    readonly property string repeatLabel: player.repeat === "one" ? "1" : (player.repeat === "all" ? "∞" : "")

    function fmtTime(seconds) {
        if (!isFinite(seconds) || seconds < 0) seconds = 0;
        var total = Math.floor(seconds + 0.5);
        var h = Math.floor(total / 3600);
        var m = Math.floor((total % 3600) / 60);
        var s = total % 60;
        var mm = (h > 0 && m < 10 ? "0" : "") + m;
        var ss = (s < 10 ? "0" : "") + s;
        return h > 0 ? h + ":" + mm + ":" + ss : m + ":" + ss;
    }

    function titleText() {
        if (hasTrack && track.title) return track.title;
        return Tr.s("Тишина тоже звучит");
    }

    function artistText() {
        if (!hasTrack) return Tr.s("Перетащите файл или папку, чтобы начать");
        var parts = [];
        if (track.artist) parts.push(track.artist);
        if (track.album) parts.push(track.album);
        return parts.length > 0 ? parts.join("  ·  ") : Tr.s("Неизвестный исполнитель");
    }

    function metaLine() {
        if (!hasTrack) return Tr.s("WAV · FLAC · MP3 · OGG · MP4/MKV · и другие");
        var parts = [];
        if (track.codec) parts.push(String(track.codec).toUpperCase());
        if (track.sample_rate) parts.push((track.sample_rate / 1000).toFixed(1) + Tr.s(" кГц"));
        if (track.channels) parts.push(track.channels + Tr.s(" кан."));
        if (track.bit_rate) parts.push(Math.round(track.bit_rate / 1000) + " kbps");
        if (track.container && String(track.container).toUpperCase() !== String(track.codec).toUpperCase())
            parts.push(String(track.container).toUpperCase());
        return parts.join("  ·  ");
    }

    function playOrPause() {
        bridge.togglePlay();
    }

    // ---- in-app file browser (replaces the native dialogs) -----------------
    property string browseAction: ""
    readonly property var audioFormats: [
        { label: "MP3 320 kbps", ext: "mp3" },
        { label: Tr.s("FLAC без потерь"), ext: "flac" },
        { label: "WAV", ext: "wav" }
    ]

    function openPathList() { browseFiles(); }

    function browseFiles() {
        browseAction = "files";
        browser.show({ mode: "files", kind: "audio", folder: bridge.lastDir("queue"), title: Tr.s("Открыть аудио или видео"), confirm: Tr.s("Открыть") });
    }
    function browseFolder() {
        browseAction = "folder";
        browser.show({ mode: "folder", folder: bridge.lastDir("queue"), title: Tr.s("Добавить папку с музыкой"), confirm: Tr.s("Выбрать эту папку") });
    }
    function browseExport() {
        var suggestion = fs.fromUrl(bridge.exportSuggestion());
        browseAction = "export";
        browser.show({
            mode: "save", kind: "audio", title: Tr.s("Сохранить трек с текущей скоростью и эффектами"),
            folder: fs.dirname(suggestion), name: fs.basename(suggestion),
            formats: audioFormats, confirm: Tr.s("Сохранить")
        });
    }
    function browseCoverSave() {
        var suggestion = fs.fromUrl(bridge.coverSuggestion());
        browseAction = "coverSave";
        browser.show({
            mode: "save", kind: "image", title: Tr.s("Сохранить обложку"),
            folder: fs.dirname(suggestion), name: fs.basename(suggestion), confirm: Tr.s("Сохранить")
        });
    }
    function browseCoverPick() {
        browseAction = "coverPick";
        browser.show({ mode: "image", kind: "image", folder: bridge.lastDir("cover"), title: Tr.s("Выбрать обложку"), confirm: Tr.s("Выбрать") });
    }

    Item {
        id: surface
        TapHandler {
            acceptedButtons: Qt.AllButtons
            gesturePolicy: TapHandler.DragThreshold
            grabPermissions: PointerHandler.ApprovesTakeOverByAnything
            onPressedChanged: if (pressed) Theme.hintEpoch++
        }

        width: appWindow.width / appWindow.uiFit
        height: appWindow.height / appWindow.uiFit
        scale: appWindow.uiFit
        transformOrigin: Item.TopLeft
        clip: true

        // Top layer for hint plates: above every panel, never clipped by them.
        Item {
            id: hintLayer
            anchors.fill: parent
            z: 100000
            enabled: false
            Component.onCompleted: Theme.hintLayer = hintLayer
        }

        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.NoButton
            onWheel: function(wheel) { }
        }

        // One rounded mask for every full-window background layer.  Previously
        // the glass base was rounded but the gradient overlays and the glow
        // stayed square, which showed grey/unmasked corners above DWM acrylic.
        Rectangle {
            id: windowMask
            anchors.fill: parent
            radius: Theme.radiusWindow
            color: "white"
            visible: false
            layer.enabled: true
        }

        Item {
            id: backdrop
            anchors.fill: parent
            layer.enabled: true
            layer.effect: OpacityMask {
                maskSource: windowMask
            }

            Item {
                id: standardLayers
                anchors.fill: parent
                opacity: 1.0 - appWindow.aeroMix
                visible: opacity > 0.001

                Rectangle {
                    id: glassBase
                    anchors.fill: parent
                    radius: Theme.radiusWindow
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: Qt.rgba(0.055, 0.072, 0.105, appWindow.surfaceAlpha) }
                        GradientStop { position: 0.55; color: Qt.rgba(0.030, 0.040, 0.059, appWindow.surfaceAlpha) }
                        GradientStop { position: 1.0; color: Qt.rgba(0.022, 0.030, 0.046, appWindow.surfaceAlpha) }
                    }
                    border.width: 1
                    border.color: "#2BFFFFFF"
                }

                Rectangle {
                    id: bgMask
                    anchors.fill: parent
                    radius: Theme.radiusWindow
                    visible: false
                    layer.enabled: true
                }

                Image {
                    id: bgArt
                    anchors.fill: parent
                    source: bridge.coverSource
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    cache: true
                    visible: false
                }

                MultiEffect {
                    id: bgBlur
                    anchors.fill: parent
                    source: bgArt
                    visible: appWindow.inAppBlur && bridge.coverSource.length > 0
                    opacity: 0.34
                    blurEnabled: true
                    blur: 0.9
                    blurMax: 64
                    saturation: -0.25
                    layer.enabled: true
                    layer.effect: OpacityMask {
                        maskSource: bgMask
                    }
                }

                Rectangle {
                    anchors.fill: parent
                    radius: Theme.radiusWindow
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: Qt.rgba(0.02, 0.032, 0.055, 0.28) }
                        GradientStop { position: 0.45; color: Qt.rgba(0.02, 0.029, 0.047, 0.55) }
                        GradientStop { position: 1.0; color: Qt.rgba(0.012, 0.019, 0.031, 0.84) }
                    }
                }

                // A very soft highlight in the upper-right corner; static, cheap.
                Rectangle {
                    width: 520
                    height: 320
                    x: parent.width - width * 0.45
                    y: -height * 0.55
                    radius: width / 2
                    rotation: -18
                    color: Qt.rgba(1.0, 0.70, 0.36, 0.035)
                }

                Rectangle {
                    anchors.fill: parent
                    radius: Theme.radiusWindow
                    color: "transparent"
                    border.width: 1
                    border.color: "#30FFFFFF"
                }
            }

            AerogelBackdrop {
                id: aerogelLayer
                anchors.fill: parent
                opacity: appWindow.aeroMix
                visible: opacity > 0.001
                density: appWindow.glassOpacity
                haze: appWindow.aeroHaze
                scatter: appWindow.aeroScatter
                warmth: appWindow.aeroWarmth
                grainAmount: appWindow.aeroGrain
                blurAmount: appWindow.aeroBlur
                rim: appWindow.aeroRim
                shine: appWindow.aeroShine
                flow: appWindow.aeroFlow
                veil: appWindow.aeroVeil
                cover: bridge.coverSource
                grain: bridge.grainSource
                animated: appCfg.animations && appWindow.visible && appWindow.visibility !== Window.Minimized
                cornerRadius: Theme.radiusWindow
            }
        }

        // ------------------------------------------------------------------
        // Top bar
        // ------------------------------------------------------------------
        Item {
            id: topBar
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            height: 58

            MouseArea {
                id: dragArea
                anchors.fill: parent
                acceptedButtons: Qt.LeftButton
                onPressed: bridge.startWindowMove()
            }

            Row {
                anchors.left: parent.left
                anchors.leftMargin: 22
                anchors.verticalCenter: parent.verticalCenter
                spacing: 10

                Rectangle {
                    width: 30
                    height: 30
                    radius: 9
                    color: "#141C29"
                    border.width: 1
                    border.color: "#2BFFFFFF"

                    Row {
                        anchors.centerIn: parent
                        spacing: 2
                        Repeater {
                            model: [10, 17, 13, 19, 8]
                            Rectangle {
                                width: 2
                                height: modelData
                                radius: 1
                                color: Theme.accent
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                    }
                }

                Column {
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: -1
                    Text {
                        text: "UNI AUDIO"
                        color: Theme.textPrimary
                        font.family: Theme.fontFamily
                        font.pixelSize: 13
                        font.weight: Font.DemiBold
                        font.letterSpacing: 2.0
                    }
                    Text {
                        text: "lightweight player"
                        color: Theme.textMuted
                        font.family: Theme.fontFamily
                        font.pixelSize: 9
                        font.letterSpacing: 0.8
                    }
                }

                Rectangle {
                    width: 1
                    height: 18
                    color: "#20FFFFFF"
                    anchors.verticalCenter: parent.verticalCenter
                }

                Rectangle {
                    width: 7
                    height: 7
                    radius: 4
                    color: appWindow.statusColor
                    anchors.verticalCenter: parent.verticalCenter
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: appWindow.statusText
                    color: Theme.textSecondary
                    font.family: Theme.fontFamily
                    font.pixelSize: 10
                    font.letterSpacing: 0.4
                }
            }

            Row {
                anchors.right: parent.right
                anchors.rightMargin: 16
                anchors.verticalCenter: parent.verticalCenter
                spacing: 4

                MiniButton {
                    icon: "plus"
                    toolTip: Tr.s("Открыть файлы (Ctrl+O)")
                    hintBelow: true
                    onClicked: appWindow.browseFiles()
                }
                MiniButton {
                    icon: "folder"
                    toolTip: Tr.s("Добавить папку")
                    hintBelow: true
                    onClicked: appWindow.browseFolder()
                }
                Item { width: 6; height: 1 }
                MiniButton {
                    icon: "download"
                    toolTip: Tr.s("Сохранить трек с текущей скоростью и эффектами…")
                    hintBelow: true
                    enabled: bridge.connected && appWindow.hasTrack && bridge.exportInfo.state !== "running"
                    onClicked: {
                        appWindow.browseExport();
                    }
                }
                MiniButton {
                    icon: "settings"
                    toolTip: Tr.s("Настройки")
                    active: appWindow.settingsOpen
                    hintBelow: true
                    hintAlign: "right"
                    onClicked: { appWindow.playlistOpen = false; appWindow.settingsOpen = !appWindow.settingsOpen; }
                }
                MiniButton {
                    icon: "minimize"
                    toolTip: Tr.s("Свернуть")
                    hintBelow: true
                    hintAlign: "right"
                    onClicked: bridge.minimizeWindow()
                }
                MiniButton {
                    icon: "close"
                    toolTip: Tr.s("Закрыть UI (воспроизведение продолжится)")
                    hintBelow: true
                    hintAlign: "right"
                    onClicked: bridge.closeWindow()
                }
            }
        }

        // ------------------------------------------------------------------
        // Main content
        // ------------------------------------------------------------------
        Item {
            id: content
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: topBar.bottom
            anchors.bottom: bottomBar.top
            anchors.leftMargin: 30
            anchors.rightMargin: 30
            anchors.topMargin: 4
            anchors.bottomMargin: 8

            Item {
                id: leftColumn
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                width: Math.min(372, parent.width * 0.36)

                Rectangle {
                    id: coverCard
                objectName: "coverCardObj"
                    // Reserve room for the metadata block and the quick-help
                    // card below; that keeps the square cover from pushing
                    // them into/under the bottom bar at the minimum height.
                    width: Math.min(parent.width, Math.max(210, parent.height - 82 - 18 - 104))
                    height: width
                    radius: Theme.radiusCover
                    color: "#111827"
                    border.width: 1
                    border.color: "#28FFFFFF"
                    clip: true

                    // Loudness-driven "breathing".  bridge.level arrives at ~30 Hz
                    // and only when it visibly changes; the Behavior interpolates
                    // between samples so the scale moves smoothly at full frame
                    // rate.  The whole card (artwork or placeholder, outline and
                    // status dot) scales together; layout is not affected.
                    readonly property real pulseTarget:
                        (bridge.pulseEnabled && appWindow.appCfg.cover_pulse && appWindow.playing) ? bridge.level : 0.0
                    property real pulse: pulseTarget
                    Behavior on pulse { NumberAnimation { duration: Theme.animations ? 70 : 0; easing.type: Easing.OutQuad } }
                    transformOrigin: Item.Center
                    scale: 1.0 + 0.07 * pulse

                    Rectangle {
                        id: coverMask
                        anchors.fill: parent
                        radius: Theme.radiusCover
                        color: "white"
                        visible: false
                        layer.enabled: true
                    }

                    // Placeholder fill.  It needs the same radius as the card:
                    // Item.clip only clips to the bounding rectangle, so a square
                    // fill showed up as dark corners around the rounded cover.
                    Rectangle {
                        anchors.fill: parent
                        radius: Theme.radiusCover
                        visible: bridge.coverSource.length === 0 || coverImage.status !== Image.Ready
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#1A273A" }
                            GradientStop { position: 0.50; color: "#111A29" }
                            GradientStop { position: 1.0; color: "#0A101A" }
                        }
                    }

                    IconGlyph {
                        visible: bridge.coverSource.length === 0
                        anchors.centerIn: parent
                        width: 74
                        height: 74
                        autoHover: true
                        name: "wave"
                        color: Qt.rgba(1.0, 0.70, 0.37, 0.40)
                        lineWidth: 1.2
                    }

                    Text {
                        visible: bridge.coverSource.length === 0
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.top: parent.verticalCenter
                        anchors.topMargin: 48
                        text: appWindow.hasTrack ? Tr.s("НЕТ ОБЛОЖКИ") : Tr.s("ПЕРЕТАЩИТЕ ТРЕК")
                        color: Theme.textMuted
                        font.family: Theme.fontFamily
                        font.pixelSize: 9
                        font.letterSpacing: 2.0
                    }

                    Image {
                        id: coverImage
                        anchors.fill: parent
                        source: bridge.coverSource
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        cache: true
                        visible: false
                    }

                    OpacityMask {
                        anchors.fill: parent
                        visible: bridge.coverSource.length > 0
                        source: coverImage
                        maskSource: coverMask
                    }

                    Rectangle {
                        anchors.fill: parent
                        color: "transparent"
                        radius: Theme.radiusCover
                        border.width: 1
                        border.color: "#32FFFFFF"
                    }

                    // Rotating vinyl highlight is purely static; it does not
                    // repaint every audio sample.
                    Rectangle {
                        visible: appWindow.hasTrack
                        width: 8
                        height: 8
                        radius: 4
                        x: parent.width - 34
                        y: 26
                        color: appWindow.playing ? Theme.success : Theme.textMuted
                        opacity: 0.9
                    }

                    // Right click: cover actions.
                    MouseArea {
                        anchors.fill: parent
                        acceptedButtons: Qt.RightButton
                        enabled: !appWindow.overlayOpen
                        onClicked: function(mouse) {
                            var pt = coverCard.mapToItem(surface, mouse.x, mouse.y);
                            coverMenu.openAt(pt.x, pt.y);
                        }
                    }
                }

                Item {
                    id: coverMeta
                    anchors.top: coverCard.bottom
                    anchors.topMargin: 16
                    anchors.left: parent.left
                    anchors.right: parent.right
                    // The block grows only when the format chips wrap; the
                    // cover width above already reserves this space.
                    height: Math.max(74, metaColumn.implicitHeight)
                    clip: true

                    Column {
                        id: metaColumn
                        width: parent.width
                        spacing: 6

                        Text {
                            width: parent.width
                            text: appWindow.metaLine()
                            color: Theme.textSecondary
                            font.family: Theme.monoFamily
                            font.pixelSize: 10
                            elide: Text.ElideRight
                            maximumLineCount: 1
                        }

                        // A Flow wraps the chips at narrow widths instead of
                        // letting the fixed-width Row run past the left cell.
                        Flow {
                            id: formatFlow
                            width: parent.width
                            height: childrenRect.height
                            spacing: 6

                            Rectangle {
                                height: 24
                                width: Math.min(112, Math.max(64, containerChip.implicitWidth + 18))
                                radius: 8
                                color: "#12FFFFFF"
                                border.width: 1
                                border.color: "#20FFFFFF"
                                Text {
                                    id: containerChip
                                    anchors.centerIn: parent
                                    width: parent.width - 10
                                    text: appWindow.hasTrack && appWindow.track.container
                                          ? String(appWindow.track.container).toUpperCase()
                                          : "—"
                                    color: Theme.textSecondary
                                    font.family: Theme.monoFamily
                                    font.pixelSize: 9
                                    font.letterSpacing: 0.8
                                    elide: Text.ElideRight
                                    horizontalAlignment: Text.AlignHCenter
                                }
                            }

                            Rectangle {
                                height: 24
                                width: Math.min(96, Math.max(64, durationChip.implicitWidth + 18))
                                radius: 8
                                color: "#12FFFFFF"
                                border.width: 1
                                border.color: "#20FFFFFF"
                                Text {
                                    id: durationChip
                                    anchors.centerIn: parent
                                    width: parent.width - 10
                                    text: appWindow.hasTrack ? appWindow.fmtTime(appWindow.duration) : "0:00"
                                    color: Theme.textSecondary
                                    font.family: Theme.monoFamily
                                    font.pixelSize: 9
                                    horizontalAlignment: Text.AlignHCenter
                                }
                            }

                            Rectangle {
                                height: 24
                                width: Math.min(104, Math.max(70, bitrateChip.implicitWidth + 18))
                                radius: 8
                                color: "#12FFFFFF"
                                border.width: 1
                                border.color: "#20FFFFFF"
                                Text {
                                    id: bitrateChip
                                    anchors.centerIn: parent
                                    width: parent.width - 10
                                    text: appWindow.hasTrack && appWindow.track.bit_rate
                                          ? Math.round(appWindow.track.bit_rate / 1000) + " kbps"
                                          : "lossless"
                                    color: Theme.textSecondary
                                    font.family: Theme.monoFamily
                                    font.pixelSize: 9
                                    elide: Text.ElideRight
                                    horizontalAlignment: Text.AlignHCenter
                                }
                            }
                        }

                        Text {
                            width: parent.width
                            text: appWindow.hasTrack ? (appWindow.track.folder || "") : Tr.s("Поддерживаются аудио и видеоконтейнеры")
                            color: Theme.textMuted
                            font.family: Theme.fontFamily
                            font.pixelSize: 9
                            elide: Text.ElideMiddle
                            maximumLineCount: 1
                        }
                    }
                }

                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: 82
                    radius: 14
                    color: "#0AFFFFFF"
                    border.width: 1
                    border.color: "#16FFFFFF"

                    Column {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: 14
                        anchors.rightMargin: 14
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 6

                        Text {
                            text: Tr.s("БЫСТРОЕ УПРАВЛЕНИЕ")
                            color: Theme.textMuted
                            font.family: Theme.fontFamily
                            font.pixelSize: 8
                            font.letterSpacing: 1.4
                        }

                        Row {
                            width: parent.width
                            spacing: 6
                            Rectangle {
                                width: 44; height: 19; radius: 5; color: "#14FFFFFF"; border.width: 1; border.color: "#20FFFFFF"
                                Text { anchors.centerIn: parent; text: "SPACE"; color: Theme.textSecondary; font.family: Theme.monoFamily; font.pixelSize: 8 }
                            }
                            Text {
                                width: Math.max(0, parent.width - 50)
                                anchors.verticalCenter: parent.verticalCenter
                                text: Tr.s("пауза / старт")
                                color: Theme.textMuted
                                font.family: Theme.fontFamily
                                font.pixelSize: 9
                                elide: Text.ElideRight
                            }
                        }
                        Row {
                            width: parent.width
                            spacing: 6
                            Rectangle {
                                width: 44; height: 19; radius: 5; color: "#14FFFFFF"; border.width: 1; border.color: "#20FFFFFF"
                                Text { anchors.centerIn: parent; text: "← →"; color: Theme.textSecondary; font.family: Theme.monoFamily; font.pixelSize: 8 }
                            }
                            Text {
                                width: Math.max(0, parent.width - 50)
                                anchors.verticalCenter: parent.verticalCenter
                                text: Tr.s("перемотка на 5 секунд")
                                color: Theme.textMuted
                                font.family: Theme.fontFamily
                                font.pixelSize: 9
                                elide: Text.ElideRight
                            }
                        }
                    }
                }
            }

            ColumnLayout {
                id: rightColumn
                anchors.left: leftColumn.right
                anchors.leftMargin: 32
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                spacing: 0

                // Track title block
                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 104
                    spacing: 5

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8

                        Text {
                            text: Tr.s("СЕЙЧАС ВОСПРОИЗВОДИТСЯ")
                            color: Theme.textMuted
                            font.family: Theme.fontFamily
                            font.pixelSize: 9
                            font.letterSpacing: 1.8
                        }

                        Rectangle {
                            Layout.preferredWidth: 1
                            Layout.preferredHeight: 10
                            color: "#26FFFFFF"
                        }

                        Text {
                            text: appWindow.player.scanning ? Tr.s("сканирование папки") : "UNI AUDIO / LOCAL"
                            color: Theme.textMuted
                            font.family: Theme.monoFamily
                            font.pixelSize: 9
                        }

                        Item { Layout.fillWidth: true }

                        Rectangle {
                            visible: appWindow.busy
                            implicitWidth: busyText.implicitWidth + 16
                            implicitHeight: 22
                            radius: 7
                            color: "#18FFB45E"
                            border.width: 1
                            border.color: "#35FFB45E"
                            Text {
                                id: busyText
                                anchors.centerIn: parent
                                text: appWindow.player.scanning ? Tr.s("СКАНИРОВАНИЕ") : Tr.s("БУФЕРИЗАЦИЯ")
                                color: Theme.accent
                                font.family: Theme.fontFamily
                                font.pixelSize: 8
                                font.letterSpacing: 0.8
                            }
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        Layout.topMargin: 4
                        text: appWindow.titleText()
                        color: Theme.textPrimary
                        font.family: Theme.fontFamily
                        font.pixelSize: 32
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                        maximumLineCount: 1
                    }

                    Text {
                        Layout.fillWidth: true
                        text: appWindow.artistText()
                        color: appWindow.hasTrack ? Theme.textSecondary : Theme.textMuted
                        font.family: Theme.fontFamily
                        font.pixelSize: 14
                        elide: Text.ElideRight
                    }
                }

                SeekSlider {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 54
                    position: appWindow.position
                    duration: appWindow.duration
                    enabled: appWindow.hasTrack && bridge.connected
                }

                // Transport controls
                Item {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 82
                    implicitHeight: 82

                    Row {
                        anchors.centerIn: parent
                        spacing: 18

                        TransportButton {
                            icon: "prev"
                            toolTip: Tr.s("Предыдущий трек")
                            enabled: bridge.connected && appWindow.hasTrack
                            onClicked: bridge.previousTrack()
                            anchors.verticalCenter: parent.verticalCenter
                        }

                        TransportButton {
                            primary: true
                            icon: appWindow.playing ? "pause" : "play"
                            toolTip: appWindow.playing ? Tr.s("Пауза (Space)") : Tr.s("Воспроизвести (Space)")
                            enabled: bridge.connected
                            onClicked: appWindow.playOrPause()
                            anchors.verticalCenter: parent.verticalCenter
                        }

                        TransportButton {
                            icon: "next"
                            toolTip: Tr.s("Следующий трек")
                            enabled: bridge.connected && appWindow.hasTrack
                            onClicked: bridge.nextTrack()
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.top: parent.verticalCenter
                        anchors.topMargin: 41
                        text: appWindow.busy ? Tr.s("поток декодируется и буферизуется") : (appWindow.hasTrack ? appWindow.metaLine() : Tr.s("аудио готово к загрузке"))
                        color: Theme.textMuted
                        font.family: Theme.fontFamily
                        font.pixelSize: 9
                        elide: Text.ElideRight
                        width: Math.min(implicitWidth, parent.width - 40)
                        horizontalAlignment: Text.AlignHCenter
                    }
                }

                // Speed / volume
                RowLayout {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 58
                    spacing: 26

                    ParamSlider {
                        Layout.fillWidth: true
                        label: Tr.s("СКОРОСТЬ")
                        toolTip: Tr.s("Скорость воспроизведения")
                        from: 0.5
                        to: 2.0
                        stepSize: 0.05
                        decimals: 2
                        suffix: "×"
                        backendValue: appWindow.player.speed
                        enabled: bridge.connected
                        onCommitted: function(value) { bridge.setSpeed(value); }
                    }

                    Rectangle {
                        Layout.preferredWidth: 1
                        Layout.fillHeight: true
                        Layout.topMargin: 10
                        Layout.bottomMargin: 10
                        color: "#18FFFFFF"
                    }

                    ParamSlider {
                        Layout.fillWidth: true
                        label: Tr.s("ГРОМКОСТЬ")
                        toolTip: Tr.s("Громкость плеера")
                        from: 0
                        to: 1
                        stepSize: 0.01
                        decimals: 0
                        displayScale: 100
                        suffix: "%"
                        backendValue: appWindow.player.volume
                        enabled: bridge.connected
                        onCommitted: function(value) { bridge.setVolume(value); }
                    }

                }

                Item { Layout.preferredHeight: 12 }

                // Effect cards
                RowLayout {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.minimumHeight: 185
                    spacing: 12

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        radius: Theme.radiusMedium
                        color: "#0EFFFFFF"
                        border.width: 1
                        border.color: "#1DFFFFFF"

                        ColumnLayout {
                            anchors.fill: parent
                            anchors.margins: 15
                            spacing: 2

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                IconGlyph {
                                    width: 18
                                    height: 18
                                    autoHover: true
                                    name: "wave"
                                    color: appWindow.player.reverb.enabled ? Theme.accent : Theme.textMuted
                                    lineWidth: 1.6
                                }
                                ColumnLayout {
                                    spacing: 1
                                    Text {
                                        text: "REVERB"
                                        color: Theme.textPrimary
                                        font.family: Theme.fontFamily
                                        font.pixelSize: 11
                                        font.weight: Font.DemiBold
                                        font.letterSpacing: 1.1
                                    }
                                    Text {
                                        text: Tr.s("пространство")
                                        color: Theme.textMuted
                                        font.family: Theme.fontFamily
                                        font.pixelSize: 9
                                    }
                                }
                                Item { Layout.fillWidth: true }
                                PillSwitch {
                                    id: reverbSwitch
                                    toolTip: Tr.s("Включить / выключить reverb")
                                    checked: appWindow.player.reverb.enabled
                                    onToggled: {
                                        bridge.setReverb(!checked,
                                                         appWindow.player.reverb.room_size,
                                                         appWindow.player.reverb.damping,
                                                         appWindow.player.reverb.wet_level);
                                    }
                                }
                            }

                            ParamSlider {
                                Layout.fillWidth: true
                                compact: true
                                decimals: 2
                                label: Tr.s("Помещение")
                                toolTip: Tr.s("Размер виртуального помещения")
                                backendValue: appWindow.player.reverb.room_size
                                enabled: reverbSwitch.checked
                                onCommitted: function(value) {
                                    bridge.setReverb(reverbSwitch.checked, value,
                                                     appWindow.player.reverb.damping,
                                                     appWindow.player.reverb.wet_level);
                                }
                            }
                            ParamSlider {
                                Layout.fillWidth: true
                                compact: true
                                decimals: 2
                                label: Tr.s("Демпфирование")
                                toolTip: Tr.s("Затухание высоких частот")
                                backendValue: appWindow.player.reverb.damping
                                enabled: reverbSwitch.checked
                                onCommitted: function(value) {
                                    bridge.setReverb(reverbSwitch.checked,
                                                     appWindow.player.reverb.room_size,
                                                     value,
                                                     appWindow.player.reverb.wet_level);
                                }
                            }
                            ParamSlider {
                                Layout.fillWidth: true
                                compact: true
                                decimals: 2
                                label: Tr.s("Глубина")
                                toolTip: Tr.s("Доля обработанного сигнала")
                                backendValue: appWindow.player.reverb.wet_level
                                enabled: reverbSwitch.checked
                                onCommitted: function(value) {
                                    bridge.setReverb(reverbSwitch.checked,
                                                     appWindow.player.reverb.room_size,
                                                     appWindow.player.reverb.damping,
                                                     value);
                                }
                            }
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        radius: Theme.radiusMedium
                        color: "#0EFFFFFF"
                        border.width: 1
                        border.color: "#1DFFFFFF"

                        ColumnLayout {
                            anchors.fill: parent
                            anchors.margins: 15
                            spacing: 2

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                IconGlyph {
                                    width: 18
                                    height: 18
                                    autoHover: true
                                    name: "effects"
                                    color: appWindow.player.echo.enabled ? Theme.accent : Theme.textMuted
                                    lineWidth: 1.6
                                }
                                ColumnLayout {
                                    spacing: 1
                                    Text {
                                        text: "ECHO"
                                        color: Theme.textPrimary
                                        font.family: Theme.fontFamily
                                        font.pixelSize: 11
                                        font.weight: Font.DemiBold
                                        font.letterSpacing: 1.1
                                    }
                                    Text {
                                        text: Tr.s("задержка")
                                        color: Theme.textMuted
                                        font.family: Theme.fontFamily
                                        font.pixelSize: 9
                                    }
                                }
                                Item { Layout.fillWidth: true }
                                PillSwitch {
                                    id: echoSwitch
                                    toolTip: Tr.s("Включить / выключить echo")
                                    checked: appWindow.player.echo.enabled
                                    onToggled: {
                                        bridge.setEcho(!checked,
                                                       appWindow.player.echo.delay_seconds,
                                                       appWindow.player.echo.feedback,
                                                       appWindow.player.echo.mix);
                                    }
                                }
                            }

                            ParamSlider {
                                Layout.fillWidth: true
                                compact: true
                                label: Tr.s("Задержка")
                                toolTip: Tr.s("Время задержки эха")
                                from: 0.01
                                to: 2.0
                                stepSize: 0.01
                                decimals: 2
                                suffix: Tr.s(" с")
                                backendValue: appWindow.player.echo.delay_seconds
                                enabled: echoSwitch.checked
                                onCommitted: function(value) {
                                    bridge.setEcho(echoSwitch.checked, value,
                                                   appWindow.player.echo.feedback,
                                                   appWindow.player.echo.mix);
                                }
                            }
                            ParamSlider {
                                Layout.fillWidth: true
                                compact: true
                                decimals: 2
                                label: Tr.s("Обратная связь")
                                toolTip: Tr.s("Количество повторов эха")
                                backendValue: appWindow.player.echo.feedback
                                enabled: echoSwitch.checked
                                onCommitted: function(value) {
                                    bridge.setEcho(echoSwitch.checked,
                                                   appWindow.player.echo.delay_seconds,
                                                   value,
                                                   appWindow.player.echo.mix);
                                }
                            }
                            ParamSlider {
                                Layout.fillWidth: true
                                compact: true
                                decimals: 2
                                label: Tr.s("Смешивание")
                                toolTip: Tr.s("Баланс сухого и обработанного звука")
                                backendValue: appWindow.player.echo.mix
                                enabled: echoSwitch.checked
                                onCommitted: function(value) {
                                    bridge.setEcho(echoSwitch.checked,
                                                   appWindow.player.echo.delay_seconds,
                                                   appWindow.player.echo.feedback,
                                                   value);
                                }
                            }
                        }
                    }
                }
            }
        }

        // ------------------------------------------------------------------
        // Bottom status bar
        // ------------------------------------------------------------------
        Item {
            id: bottomBar
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 58

            Rectangle {
                anchors.fill: parent
                anchors.leftMargin: 18
                anchors.rightMargin: 18
                anchors.bottomMargin: 10
                anchors.topMargin: 4
                radius: 14
                color: "#0BFFFFFF"
                border.width: 1
                border.color: "#16FFFFFF"
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                anchors.bottomMargin: 10
                anchors.topMargin: 4
                spacing: 6

                MiniButton {
                    icon: "queue"
                    active: appWindow.playlistOpen
                    toolTip: Tr.s("Очередь")
                    onClicked: { appWindow.settingsOpen = false; appWindow.playlistOpen = !appWindow.playlistOpen; }
                }

                Row {
                    spacing: 0
                    MiniButton {
                        icon: "repeat"
                        repeatMode: appWindow.player.repeat === "all" ? 1 : (appWindow.player.repeat === "one" ? 2 : 0)
                        active: appWindow.player.repeat !== "off"
                        toolTip: Tr.s("Повтор: ") + (appWindow.player.repeat === "one" ? Tr.s("один трек") : appWindow.player.repeat === "all" ? Tr.s("вся очередь") : Tr.s("выкл"))
                        onClicked: bridge.cycleRepeat()
                    }
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: appWindow.repeatLabel
                        visible: appWindow.repeatLabel.length > 0
                        color: Theme.accent
                        font.family: Theme.monoFamily
                        font.pixelSize: 8
                        font.weight: Font.Bold
                    }
                }

                MiniButton {
                    icon: "shuffle"
                    shuffleOn: appWindow.player.shuffle
                    active: appWindow.player.shuffle
                    toolTip: Tr.s("Перемешать")
                    onClicked: bridge.toggleShuffle()
                }

                MiniButton {
                    icon: "stop"
                    toolTip: Tr.s("Стоп (в начало трека)")
                    enabled: bridge.connected && appWindow.hasTrack
                    onClicked: bridge.stopPlayback()
                }

                Text {
                    text: queueModel.count + Tr.s(" в очереди")
                    color: Theme.textMuted
                    font.family: Theme.fontFamily
                    font.pixelSize: 9
                    Layout.leftMargin: 6
                }

                Item { Layout.fillWidth: true }

                IconGlyph {
                    width: 13
                    height: 13
                    autoHover: true
                    name: "speaker"
                    color: Theme.textMuted
                    lineWidth: 1.5
                }

                Text {
                    id: deviceLabel
                    Layout.maximumWidth: 190
                    text: appWindow.player.device ? appWindow.player.device.name : Tr.s("устройство не найдено")
                    color: deviceMouse.containsMouse || devicePopup.visible ? Theme.textPrimary : Theme.textMuted
                    font.family: Theme.fontFamily
                    font.pixelSize: 9
                    elide: Text.ElideMiddle
                    MouseArea {
                        id: deviceMouse
                        anchors.fill: parent
                        anchors.margins: -4
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: { bridge.refreshOutputs(); devicePopup.open(); }
                    }
                    Popup {
                        id: devicePopup
                        parent: Overlay.overlay
                        property point anchorPt: Qt.point(0, 0)
                        onAboutToShow: anchorPt = deviceLabel.mapToItem(Overlay.overlay, deviceLabel.width / 2, 0)
                        width: Math.min(340, appWindow.width - 32)
                        x: Math.max(16, Math.min(appWindow.width - width - 16, anchorPt.x - width / 2))
                        y: anchorPt.y - height - 12
                        padding: 6
                        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
                        background: Rectangle {
                            radius: 12
                            color: "#F2121824"
                            border.width: 1
                            border.color: "#33FFFFFF"
                        }
                        contentItem: Column {
                            spacing: 2
                            Repeater {
                                model: [{ "key": "", "name": Tr.s("Автоматически (как в системе)"), "api": "" }]
                                    .concat(appWindow.player.outputs)
                                delegate: Rectangle {
                                    required property var modelData
                                    readonly property bool picked: modelData.key === ""
                                        ? appWindow.player.app.output_auto
                                        : (!appWindow.player.app.output_auto
                                           && modelData.key === appWindow.player.app.output_device)
                                    width: devicePopup.width - 12
                                    height: 30
                                    radius: 8
                                    color: picked ? "#26FFFFFF" : (rowMouse.containsMouse ? "#14FFFFFF" : "transparent")
                                    Text {
                                        anchors.fill: parent
                                        anchors.leftMargin: 10
                                        anchors.rightMargin: 10
                                        verticalAlignment: Text.AlignVCenter
                                        text: modelData.name
                                        color: picked ? Theme.accentSoft : Theme.textPrimary
                                        font.family: Theme.fontFamily
                                        font.pixelSize: 11
                                        elide: Text.ElideRight
                                    }
                                    MouseArea {
                                        id: rowMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: {
                                            if (modelData.key === "") {
                                                bridge.setAppFlag("output_auto", true);
                                            } else {
                                                bridge.setOutputDevice(modelData.key);
                                                bridge.setAppFlag("output_auto", false);
                                            }
                                            devicePopup.close();
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                Rectangle {
                    width: 1
                    height: 16
                    color: "#18FFFFFF"
                }

                Text {
                    text: bridge.graphicsInfo
                    color: bridge.connected ? Theme.textMuted : Theme.danger
                    font.family: Theme.monoFamily
                    font.pixelSize: 8
                    elide: Text.ElideRight
                    Layout.maximumWidth: 170
                }

            }
        }

        // ------------------------------------------------------------------
        // Disconnected banner
        // ------------------------------------------------------------------
        Rectangle {
            id: offlineBanner
            z: 60
            // While autostart is in progress this is a transient status, not
            // an error; do not flash the offline banner during normal startup.
            visible: !bridge.connected && !bridge.backendStarting
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: topBar.bottom
            anchors.topMargin: 6
            width: Math.min(720, parent.width - 80)
            height: 52
            radius: 14
            color: "#F2161C27"
            border.width: 1
            border.color: "#55FF7A7A"

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 10
                spacing: 10
                Rectangle {
                    width: 8
                    height: 8
                    radius: 4
                    color: Theme.danger
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 1
                    Text {
                        text: Tr.s("Backend недоступен")
                        color: Theme.textPrimary
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }
                    Text {
                        Layout.fillWidth: true
                        text: Tr.s("Запустите backend — UI переподключится автоматически.")
                        color: Theme.textMuted
                        font.family: Theme.fontFamily
                        font.pixelSize: 9
                        elide: Text.ElideRight
                    }
                }

                Rectangle {
                    implicitWidth: 118
                    implicitHeight: 30
                    radius: 9
                    color: launchHover.containsMouse ? Theme.accentSoft : Theme.accent
                    Text {
                        anchors.centerIn: parent
                        text: Tr.s("Запустить backend")
                        color: "#17120A"
                        font.family: Theme.fontFamily
                        font.pixelSize: 10
                        font.weight: Font.DemiBold
                    }
                    MouseArea {
                        id: launchHover
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: bridge.launchBackend()
                    }
                }

                MiniButton {
                    icon: "chevronDown"
                    toolTip: Tr.s("Повторить подключение")
                    onClicked: bridge.requestState()
                }
            }
        }

        // ------------------------------------------------------------------
        // Error toast
        // ------------------------------------------------------------------
        Rectangle {
            id: errorToast
            z: 200
            visible: bridge.errorText.length > 0
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: topBar.bottom
            anchors.topMargin: bridge.connected ? 6 : 64
            width: Math.min(760, parent.width - 100)
            // Keep enough room for the 28 px close control plus vertical padding.
            height: Math.max(44, errorText.implicitHeight + 16)
            radius: 12
            color: "#F21A1116"
            border.width: 1
            border.color: "#66FF7A7A"

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 12
                anchors.rightMargin: 12
                anchors.topMargin: 8
                anchors.bottomMargin: 8
                spacing: 10
                IconGlyph {
                    Layout.preferredWidth: 16
                    Layout.preferredHeight: 16
                    Layout.alignment: Qt.AlignVCenter
                    width: 16
                    height: 16
                    name: "close"
                    color: Theme.danger
                    lineWidth: 1.7
                }
                Text {
                    id: errorText
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    text: bridge.errorText
                    color: "#F2D6D6"
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                    verticalAlignment: Text.AlignVCenter
                    wrapMode: Text.WordWrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }
                MiniButton {
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    Layout.alignment: Qt.AlignVCenter
                    implicitWidth: 28
                    implicitHeight: 28
                    icon: "close"
                    toolTip: Tr.s("Скрыть")
                    onClicked: bridge.clearError()
                }
            }

            Timer {
                id: errorTimer
                interval: 6500
                repeat: false
                onTriggered: bridge.clearError()
            }

            Connections {
                target: bridge
                function onErrorTextChanged() {
                    if (bridge.errorText.length > 0) errorTimer.restart();
                }
            }
        }

        // ------------------------------------------------------------------
        // Info toast: export progress and short confirmations
        // ------------------------------------------------------------------
        Rectangle {
            id: infoToast
            z: 190
            readonly property bool exporting: bridge.exportInfo.state === "running"
            visible: exporting || bridge.noticeText.length > 0
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: topBar.bottom
            anchors.topMargin: (errorToast.visible ? errorToast.height + 12 : 6)
            width: Math.min(520, parent.width - 100)
            height: exporting ? 64 : 46
            radius: 12
            color: "#F2101820"
            border.width: 1
            border.color: "#55FFB45E"
            opacity: visible ? 1 : 0
            Behavior on height { NumberAnimation { duration: Theme.animations ? 140 : 0; easing.type: Easing.OutCubic } }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 8
                anchors.topMargin: 8
                anchors.bottomMargin: 8
                spacing: 10
                IconGlyph {
                    width: 16
                    height: 16
                    name: infoToast.exporting ? "download" : "check"
                    color: Theme.accent
                    lineWidth: 1.7
                    hovered: infoToast.exporting
                    onHoveredChanged: if (hovered) restartPulse(false)
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 6
                    Text {
                        Layout.fillWidth: true
                        text: infoToast.exporting
                              ? Tr.s("Экспорт… ") + Math.round(bridge.exportInfo.progress * 100) + "%"
                              : bridge.noticeText
                        color: Theme.textPrimary
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                        elide: Text.ElideMiddle
                    }
                    Rectangle {
                        visible: infoToast.exporting
                        Layout.fillWidth: true
                        Layout.preferredHeight: 4
                        radius: 2
                        color: "#22FFFFFF"
                        Rectangle {
                            width: parent.width * Math.max(0.02, bridge.exportInfo.progress)
                            height: parent.height
                            radius: 2
                            color: Theme.accent
                            Behavior on width { NumberAnimation { duration: Theme.animations ? 200 : 0 } }
                        }
                    }
                }
                MiniButton {
                    // Fits inside the toast (the default 34 px plate overflowed it).
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    Layout.alignment: Qt.AlignVCenter | Qt.AlignRight
                    implicitWidth: 28
                    implicitHeight: 28
                    icon: "close"
                    hintBelow: true
                    hintAlign: "right"
                    toolTip: infoToast.exporting ? Tr.s("Отменить экспорт") : Tr.s("Скрыть")
                    onClicked: infoToast.exporting ? bridge.cancelExport() : bridge.clearNotice()
                }
            }

            Timer {
                id: noticeTimer
                interval: 4500
                repeat: false
                onTriggered: bridge.clearNotice()
            }
            Connections {
                target: bridge
                function onNoticeTextChanged() {
                    if (bridge.noticeText.length > 0) noticeTimer.restart();
                }
            }
        }

        // ------------------------------------------------------------------
        // Cover context menu (right click on the artwork)
        // ------------------------------------------------------------------
        MouseArea {
            id: coverMenuShade
            z: 250
            anchors.fill: parent
            visible: false
            acceptedButtons: Qt.AllButtons
            onPressed: coverMenu.close()
        }

        Rectangle {
            id: coverMenu
            objectName: "coverMenuObj"
            z: 260
            visible: false
            width: 236
            height: menuColumn.implicitHeight + 12
            radius: 12
            color: "#F2121A24"
            border.width: 1
            border.color: "#40FFFFFF"
            opacity: 0
            scale: 0.96
            transformOrigin: Item.TopLeft
            readonly property bool hasCover: bridge.coverSource.length > 0
            readonly property string origin: appWindow.track && appWindow.track.cover_origin ? appWindow.track.cover_origin : ""
            readonly property bool restorable: appWindow.track && appWindow.track.cover_restorable ? true : false

            function openAt(px, py) {
                x = Math.max(8, Math.min(surface.width - width - 8, px));
                y = Math.max(8, Math.min(surface.height - height - 8, py));
                visible = true;
                coverMenuShade.visible = true;
                opacity = 1;
                scale = 1;
            }
            function close() {
                opacity = 0;
                scale = 0.96;
                coverMenuShade.visible = false;
                hideTimer.restart();
            }
            Timer { id: hideTimer; interval: 130; onTriggered: coverMenu.visible = false }
            Behavior on opacity { NumberAnimation { duration: Theme.animations ? 120 : 0 } }
            Behavior on scale { NumberAnimation { duration: Theme.animations ? 140 : 0; easing.type: Easing.OutCubic } }

            Column {
                id: menuColumn
                anchors.fill: parent
                anchors.margins: 6
                spacing: 2

                Repeater {
                    model: [
                        { label: Tr.s("Сохранить обложку…"), icon: "download", need: "cover", act: "export" },
                        { label: Tr.s("Выбрать свою обложку…"), icon: "plus", need: "track", act: "pick" },
                        { label: Tr.s("Удалить обложку"), icon: "close", need: "cover", act: "remove" },
                        { label: Tr.s("Вернуть исходную"), icon: "repeat", need: "custom", act: "reset" },
                        { label: Tr.s("Свойства трека…"), icon: "queue", need: "track", act: "props" }
                    ]
                    delegate: Rectangle {
                        required property var modelData
                        readonly property bool allowed:
                            !appWindow.hasTrack ? false
                            : modelData.need === "cover" ? coverMenu.hasCover
                            : modelData.need === "custom" ? (coverMenu.origin === "custom" || coverMenu.origin === "removed" || coverMenu.restorable)
                            : true
                        width: menuColumn.width
                        height: 34
                        radius: 8
                        color: allowed && itemMouse.containsMouse ? "#22FFFFFF" : "transparent"
                        opacity: allowed ? 1.0 : 0.38
                        Behavior on color { ColorAnimation { duration: Theme.animations ? 100 : 0 } }

                        Row {
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.left: parent.left
                            anchors.leftMargin: 10
                            spacing: 10
                            IconGlyph {
                                width: 16
                                height: 16
                                name: modelData.icon
                                color: Theme.textSecondary
                                lineWidth: 1.6
                                hovered: allowed && itemMouse.containsMouse
                            }
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                text: modelData.label
                                color: Theme.textPrimary
                                font.family: Theme.fontFamily
                                font.pixelSize: 12
                            }
                        }
                        MouseArea {
                            id: itemMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            enabled: allowed
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                coverMenu.close();
                                if (modelData.act === "export") {
                                    appWindow.browseCoverSave();
                                } else if (modelData.act === "pick") {
                                    appWindow.browseCoverPick();
                                } else if (modelData.act === "remove") {
                                    bridge.removeCover();
                                } else if (modelData.act === "reset") {
                                    bridge.resetCover();
                                } else if (modelData.act === "props") {
                                    propsDialog.show(bridge.trackProps());
                                }
                            }
                        }
                    }
                }
            }
        }

        // ------------------------------------------------------------------
        // Playlist drawer
        // ------------------------------------------------------------------
        Rectangle {
            id: playlistShade
            z: 90
            anchors.fill: parent
            visible: appWindow.playlistOpen
            radius: Theme.radiusWindow
            color: "#66060A11"
            opacity: appWindow.playlistOpen ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: Theme.animations ? 160 : 0 } }

            MouseArea {
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.AllButtons
                onClicked: appWindow.playlistOpen = false
            }
        }

        PlaylistPanel {
            id: playlistPanel
            z: 100
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.topMargin: 14
            anchors.bottomMargin: 14
            x: appWindow.playlistOpen ? surface.width - width - 14 : surface.width + 24
            visible: x < surface.width + 24
            Behavior on x { NumberAnimation { duration: Theme.animations ? 200 : 0; easing.type: Easing.OutCubic } }

            onCloseRequested: appWindow.playlistOpen = false
            onClearRequested: bridge.clearQueue()
            onTrackActivated: function(index) {
                bridge.playQueueIndex(index);
            }
        }

        // ------------------------------------------------------------------
        // Settings drawer
        // ------------------------------------------------------------------
        Rectangle {
            id: settingsShade
            z: 90
            anchors.fill: parent
            visible: appWindow.settingsOpen
            radius: Theme.radiusWindow
            color: "#66060A11"
            opacity: appWindow.settingsOpen ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: Theme.animations ? 160 : 0 } }

            MouseArea {
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.AllButtons
                onClicked: appWindow.settingsOpen = false
            }
        }

        SettingsPanel {
            id: settingsPanel
            z: 100
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.topMargin: 14
            anchors.bottomMargin: 14
            x: appWindow.settingsOpen ? surface.width - width - 14 : surface.width + 24
            visible: x < surface.width + 24
            Behavior on x { NumberAnimation { duration: Theme.animations ? 200 : 0; easing.type: Easing.OutCubic } }
            onCloseRequested: appWindow.settingsOpen = false
            onAboutRequested: aboutDialog.show()
            onGlassPreview: function(value) { appWindow.glassOpacity = value; }
            onStylePreview: function(key, value) {
                if (key === "aero_haze") appWindow.aeroHaze = value;
                else if (key === "aero_scatter") appWindow.aeroScatter = value;
                else if (key === "aero_warmth") appWindow.aeroWarmth = value;
                else if (key === "aero_grain") appWindow.aeroGrain = value;
                else if (key === "aero_blur") appWindow.aeroBlur = value;
                else if (key === "aero_rim") appWindow.aeroRim = value;
                else if (key === "aero_shine") appWindow.aeroShine = value;
                else if (key === "aero_flow") appWindow.aeroFlow = value;
                else if (key === "aero_veil") appWindow.aeroVeil = value;
            }
        }

        // ------------------------------------------------------------------
        // Drag & drop
        // ------------------------------------------------------------------
        DropArea {
            id: dropArea
            anchors.fill: parent
            z: 40

            onEntered: function(drag) {
                if (drag.hasUrls) dropOverlay.visible = true;
            }
            onExited: dropOverlay.visible = false
            onDropped: function(drop) {
                dropOverlay.visible = false;
                if (drop.hasUrls) {
                    var dropped = [];
                    for (var i = 0; i < drop.urls.length; ++i) dropped.push(drop.urls[i].toString());
                    bridge.openPaths(dropped);
                }
            }
        }

        Rectangle {
            id: dropOverlay
            z: 41
            anchors.fill: parent
            visible: false
            color: "#D90A0F18"
            radius: Theme.radiusLarge
            border.width: 2
            border.color: "#80FFB45E"

            Rectangle {
                anchors.fill: parent
                anchors.margins: 18
                radius: Theme.radiusLarge - 8
                color: "transparent"
                border.width: 1
                border.color: "#40FFB45E"
            }

            Column {
                anchors.centerIn: parent
                spacing: 14
                IconGlyph {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 54
                    height: 54
                    name: "folder"
                    color: Theme.accent
                    lineWidth: 1.4
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: Tr.s("Отпустите, чтобы играть")
                    color: Theme.textPrimary
                    font.family: Theme.fontFamily
                    font.pixelSize: 22
                    font.weight: Font.DemiBold
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: Tr.s("Файлы и папки · аудио и видео (только звуковая дорожка)")
                    color: Theme.textSecondary
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                }
            }
        }

        // ------------------------------------------------------------------
        // Resize handles (frameless window)
        // ------------------------------------------------------------------
        MouseArea {
            z: 500
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 5
            cursorShape: Qt.SizeHorCursor
            onPressed: bridge.startWindowResize("right")
        }
        MouseArea {
            z: 500
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 5
            cursorShape: Qt.SizeHorCursor
            onPressed: bridge.startWindowResize("left")
        }
        MouseArea {
            z: 500
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            height: 5
            cursorShape: Qt.SizeVerCursor
            onPressed: bridge.startWindowResize("bottom")
        }
        MouseArea {
            z: 501
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            width: 14
            height: 14
            cursorShape: Qt.SizeFDiagCursor
            onPressed: bridge.startWindowResize("bottomRight")
        }
        MouseArea {
            z: 501
            anchors.left: parent.left
            anchors.bottom: parent.bottom
            width: 14
            height: 14
            cursorShape: Qt.SizeBDiagCursor
            onPressed: bridge.startWindowResize("bottomLeft")
        }
    }

    // ------------------------------------------------------------------
    // Shortcuts and dialogs
    // ------------------------------------------------------------------
    Shortcut {
        sequence: "Space"
        context: Qt.WindowShortcut
        onActivated: appWindow.playOrPause()
    }
    Shortcut {
        sequence: "Left"
        context: Qt.WindowShortcut
        onActivated: bridge.seekTo(Math.max(0, appWindow.position - 5))
    }
    Shortcut {
        sequence: "Right"
        context: Qt.WindowShortcut
        onActivated: bridge.seekTo(Math.min(appWindow.duration, appWindow.position + 5))
    }
    Shortcut {
        sequence: "Ctrl+O"
        context: Qt.WindowShortcut
        onActivated: appWindow.browseFiles()
    }
    Shortcut {
        sequence: "Ctrl+Shift+O"
        context: Qt.WindowShortcut
        onActivated: appWindow.browseFolder()
    }
    Shortcut {
        sequence: "Escape"
        context: Qt.WindowShortcut
        enabled: !browser.visible && !cropDialog.visible && !propsDialog.visible && !aboutDialog.visible
        onActivated: { appWindow.playlistOpen = false; appWindow.settingsOpen = false; }
    }

    BrowserDialog {
        id: browser
        objectName: "browserDlg"
        onVisibleChanged: Theme.hintEpoch++
        anchors.fill: parent
        onAccepted: function (paths, ext) {
            if (appWindow.browseAction === "files" || appWindow.browseAction === "folder")
                bridge.openPaths(paths);
            else if (appWindow.browseAction === "export")
                bridge.exportAudio(paths[0], ext);
            else if (appWindow.browseAction === "coverSave")
                bridge.exportCover(paths[0]);
            else if (appWindow.browseAction === "coverPick")
                cropDialog.show(paths[0]);
        }
    }

    CropDialog {
        id: cropDialog
        anchors.fill: parent
        onVisibleChanged: Theme.hintEpoch++
        onAccepted: function (path, crop) { bridge.setCoverCropped(path, crop); }
    }

    PropsDialog {
        id: propsDialog
        objectName: "propsDlg"
        anchors.fill: parent
        onVisibleChanged: Theme.hintEpoch++
        onAccepted: function (filename, title, artist, album) { bridge.editTrack(filename, title, artist, album); }
    }

    AboutDialog {
        id: aboutDialog
        anchors.fill: parent
        onVisibleChanged: Theme.hintEpoch++
    }

}
