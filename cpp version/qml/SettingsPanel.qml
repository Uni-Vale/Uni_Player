import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "."

// Settings drawer: pause fade, reverb / echo, HTTP stream and language.
Rectangle {
    id: root
    readonly property bool isOverlay: true
    signal closeRequested()
    signal aboutRequested()
    signal glassPreview(real value)
    signal stylePreview(string key, real value)
    // key of the style slider being dragged ("" = none); held briefly after release
    property string draggingKey: ""
    property bool draggingOpacity: false

    readonly property var app: bridge.player.app

    // ---- UI style ---------------------------------------------------------
    // The style decides which "view" settings exist at all.  They are not
    // disabled, they are absent: each row collapses to zero height.  The
    // collapse is animated only if animations are on in the style being
    // switched TO (root.app already holds that style's effective values) and
    // takes that style's own transition time.
    readonly property string styleId: app.ui_style || "standard"
    readonly property var styleSpec: {
        var list = bridge.uiStyles;
        for (var i = 0; i < list.length; i++)
            if (list[i].id === styleId) return list[i];
        return list.length > 0 ? list[0] : ({ id: "standard", name: "Standard", hint: "", visible_settings: null, transition_ms: 0 });
    }
    // null = every view setting exists in this style
    function rowShown(key) {
        var v = styleSpec.visible_settings;
        return v === null || v === undefined || v.indexOf(key) >= 0;
    }
    function revealMs() { return app.animations ? styleSpec.transition_ms : 0; }

    component Reveal: Item {
        id: rv
        property var panel: null
        property string key: ""
        default property alias content: inner.data
        property real reveal: 1
        readonly property bool shown: panel ? panel.rowShown(key) : true
        readonly property real fullHeight: inner.implicitHeight > 0 ? inner.implicitHeight + 10 : 0

        // The row always stays in the layout (a zero-height row costs nothing,
        // there is no spacing).  Hiding it with `visible` would also freeze the
        // inner layout, so its height - and the group's - went stale.  A
        // collapsed row is disabled instead: no clicks, no keyboard focus.
        width: parent ? parent.width : 0
        height: fullHeight * reveal
        enabled: shown
        opacity: reveal
        clip: true

        onShownChanged: {
            var ms = panel ? panel.revealMs() : 0;
            anim.stop();
            if (ms <= 0) { reveal = shown ? 1 : 0; return; }
            anim.duration = ms;
            anim.to = shown ? 1 : 0;
            anim.restart();
        }
        Component.onCompleted: reveal = shown ? 1 : 0
        NumberAnimation { id: anim; target: rv; property: "reveal"; easing.type: Easing.InOutCubic }

        ColumnLayout {
            id: inner
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            spacing: 0
        }
    }

    // Keep the live preview value until the backend echoes the committed one.
    Timer { id: holdTimer; interval: 600; onTriggered: root.draggingOpacity = false }
    Timer { id: styleHold; interval: 600; onTriggered: root.draggingKey = "" }

    component ToggleRow: RowLayout {
        id: row
        property string text: ""
        property string hint: ""
        property alias checked: sw.checked
        signal toggled()
        Layout.fillWidth: true
        spacing: 10
        opacity: enabled ? 1 : 0.4
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 1
            Text {
                Layout.fillWidth: true
                text: row.text
                color: Theme.textPrimary
                font.family: Theme.fontFamily
                font.pixelSize: 12
                elide: Text.ElideRight
            }
            Text {
                Layout.fillWidth: true
                visible: row.hint.length > 0
                text: row.hint
                color: Theme.textMuted
                font.family: Theme.fontFamily
                font.pixelSize: 10
                wrapMode: Text.WordWrap
            }
        }
        PillSwitch {
            id: sw
            toolTip: row.hint
            hintBelow: false
            onToggled: row.toggled()
        }
    }

    readonly property var player: bridge.player
    readonly property var stream: root.player.stream
    readonly property string streamUrl: "http://" + (stream.lan ? Tr.s("<IP компьютера>") : "localhost") + ":" + stream.port + "/stream"

    width: 430
    radius: 20
    color: Qt.rgba(0.035, 0.047, 0.069, 0.96)
    border.width: 1
    border.color: "#2EFFFFFF"

    component Group: Rectangle {
        default property alias items: groupCol.data
        Layout.fillWidth: true
        implicitHeight: groupCol.implicitHeight + 24
        radius: 14
        color: "#0AFFFFFF"
        border.width: 1
        border.color: "#14FFFFFF"
        ColumnLayout {
            id: groupCol
            anchors.fill: parent
            anchors.margins: 12
            spacing: 10
        }
    }

    component SectionTitle: Text {
        Layout.fillWidth: true
        Layout.topMargin: 6
        color: Theme.textMuted
        font.family: Theme.fontFamily
        font.pixelSize: 10
        font.weight: Font.DemiBold
        font.letterSpacing: 1.4
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 18
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Text {
                text: Tr.s("Настройки")
                color: Theme.textPrimary
                font.family: Theme.fontFamily
                font.pixelSize: 20
                font.weight: Font.DemiBold
                Layout.fillWidth: true
            }
            MiniButton {
                icon: "close"
                toolTip: Tr.s("Закрыть настройки")
                hintAlign: "right"
                onClicked: root.closeRequested()
            }
        }

        Rectangle { Layout.fillWidth: true; height: 1; color: "#18FFFFFF" }

        Flickable {
            id: flick
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            contentWidth: width
            contentHeight: content.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            ColumnLayout {
                id: content
                width: flick.width - 10
                spacing: 10

                SectionTitle { text: Tr.s("ИНТЕРФЕЙС") }
                Group {

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8
                    Repeater {
                        model: bridge.uiStyles
                        delegate: Rectangle {
                            required property var modelData
                            readonly property bool current: root.styleId === modelData.id
                            Layout.fillWidth: true
                            Layout.preferredHeight: 36
                            radius: Theme.radiusMedium
                            color: current ? "#26FFB45E" : "#0EFFFFFF"
                            border.width: 1
                            border.color: current ? "#66FFB45E" : "#1DFFFFFF"
                            Text {
                                anchors.centerIn: parent
                                text: modelData.name
                                color: parent.current ? Theme.textPrimary : Theme.textSecondary
                                font.family: Theme.fontFamily
                                font.pixelSize: 12
                                font.weight: Font.DemiBold
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                enabled: bridge.connected
                                onClicked: bridge.setUiStyle(modelData.id)
                            }
                        }
                    }
                }
                Text {
                    Layout.fillWidth: true
                    text: Tr.s(root.styleSpec.hint)
                    color: Theme.textMuted
                    font.family: Theme.fontFamily
                    font.pixelSize: 10
                    wrapMode: Text.WordWrap
                }

                // A plain Column (not a layout): its implicitHeight follows the
                // animated row heights reliably, so the group shrinks to fit.
                Column {
                    id: viewCol
                    Layout.fillWidth: true
                    readonly property real rowsHeight: {
                        var h = 0;
                        for (var i = 0; i < children.length; ++i) h += children[i].height;
                        return h;
                    }
                    Layout.preferredHeight: rowsHeight
                    Layout.minimumHeight: rowsHeight
                    Layout.maximumHeight: rowsHeight
                    Layout.topMargin: rowsHeight > 0.5 ? 0 : -10   // no gap under the hint when empty
                    spacing: 0

                    Reveal {
                        panel: root; key: "glass"
                        ToggleRow {
                            text: Tr.s("Прозрачность окна")
                            hint: Tr.s("Выключите, чтобы окно было полностью непрозрачным")
                            checked: root.app.glass
                            onToggled: bridge.setAppFlag("glass", !root.app.glass)
                        }
                    }
                    Reveal {
                        panel: root; key: "glass_opacity"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            visible: root.app.glass
                            label: Tr.s("Степень прозрачности")
                            toolTip: Tr.s("Чем больше значение, тем плотнее фон окна")
                            from: 0.35
                            to: 0.95
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.glass_opacity
                            enabled: bridge.connected
                            onMoved: function(value) { root.glassPreview(value); }
                            onCommitted: function(value) { bridge.setGlassOpacity(value); }
                            onDraggingChanged: { if (dragging) { holdTimer.stop(); root.draggingOpacity = true; } else holdTimer.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "blur"
                        ToggleRow {
                            text: Tr.s("Размытие фона по обложке")
                            hint: Tr.s("Размытая обложка за интерфейсом (нужна прозрачность)")
                            enabled: root.app.glass
                            checked: root.app.blur
                            onToggled: bridge.setAppFlag("blur", !root.app.blur)
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_haze"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Свечение обложки")
                            toolTip: Tr.s("Насколько сильно размытая обложка окрашивает и подсвечивает тело окна")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_haze
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_haze", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_haze", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_haze"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_scatter"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Рассеяние света")
                            toolTip: Tr.s("Яркость голубого света по краям и мягких свечений внутри")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_scatter
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_scatter", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_scatter", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_scatter"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_warmth"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Температура света")
                            toolTip: Tr.s("От холодного голубого (0%) к тёплому янтарному (100%)")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_warmth
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_warmth", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_warmth", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_warmth"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_grain"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Зерно")
                            toolTip: Tr.s("Мелкая текстура по краям окна, как на срезе аэрогеля")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_grain
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_grain", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_grain", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_grain"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_blur"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Мягкость дымки")
                            toolTip: Tr.s("Насколько сильно размыта обложка в теле окна")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_blur
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_blur", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_blur", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_blur"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_rim"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Блеск края")
                            toolTip: Tr.s("Яркость светлой кромки и верхней грани окна")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_rim
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_rim", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_rim", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_rim"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_shine"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Блик")
                            toolTip: Tr.s("Сила медленного светового блика; 0 — выключен")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_shine
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_shine", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_shine", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_shine"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_flow"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Дрейф дымки")
                            toolTip: Tr.s("Скорость смещения дымки; 0 — неподвижна (меньше нагрузка на GPU)")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_flow
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_flow", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_flow", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_flow"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "aero_veil"
                        ParamSlider {
                            Layout.fillWidth: true
                            compact: true
                            label: Tr.s("Подложка под текст")
                            toolTip: Tr.s("Затемнение под элементами для читаемости")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.app.aero_veil
                            enabled: bridge.connected
                            onMoved: function(value) { root.stylePreview("aero_veil", value); }
                            onCommitted: function(value) { bridge.setStyleParam("aero_veil", value); }
                            onDraggingChanged: { if (dragging) { styleHold.stop(); root.draggingKey = "aero_veil"; } else styleHold.restart(); }
                        }
                    }
                    Reveal {
                        panel: root; key: "rounded"
                        ToggleRow {
                            text: Tr.s("Скруглённые углы окна")
                            hint: Tr.s("Выключите, если рамка вашего оконного менеджера скруглена иначе")
                            checked: root.app.rounded
                            onToggled: bridge.setAppFlag("rounded", !root.app.rounded)
                        }
                    }
                    Reveal {
                        panel: root; key: "cover_pulse"
                        ToggleRow {
                            text: Tr.s("Реакция обложки на звук")
                            hint: Tr.s("Обложка «дышит» в такт громкости")
                            checked: root.app.cover_pulse
                            onToggled: bridge.setAppFlag("cover_pulse", !root.app.cover_pulse)
                        }
                    }
                    Reveal {
                        panel: root; key: "animations"
                        ToggleRow {
                            text: Tr.s("Анимации интерфейса")
                            hint: Tr.s("Выключите, чтобы все переходы и эффекты происходили мгновенно")
                            checked: root.app.animations
                            onToggled: bridge.setAppFlag("animations", !root.app.animations)
                        }
                    }
                }

                }

                SectionTitle { text: Tr.s("ВОСПРОИЗВЕДЕНИЕ") }
                Group {

                ParamSlider {
                    Layout.fillWidth: true
                    label: Tr.s("ПЛАВНОСТЬ ПАУЗЫ")
                    toolTip: Tr.s("Время затухания перед паузой и нарастания при продолжении (0 — без плавности)")
                    from: 0
                    to: 1000
                    stepSize: 10
                    decimals: 0
                    suffix: Tr.s(" мс")
                    backendValue: root.player.fade_ms !== undefined ? root.player.fade_ms : 180
                    enabled: bridge.connected
                    onCommitted: function(value) { bridge.setFade(value); }
                }

                ToggleRow {
                    text: Tr.s("Хвост эффектов после паузы")
                    hint: Tr.s("Звук затухает, а реверберация и эхо доигрывают до конца")
                    checked: root.app.fx_tail
                    onToggled: bridge.setAppFlag("fx_tail", !root.app.fx_tail)
                }
                ToggleRow {
                    text: Tr.s("Перенос эффектов между треками")
                    hint: Tr.s("Реверберация и эхо предыдущего трека затихают поверх следующего, при любом способе переключения")
                    checked: root.app.fx_carry
                    onToggled: bridge.setAppFlag("fx_carry", !root.app.fx_carry)
                }
                ToggleRow {
                    text: Tr.s("Бесшовный переход эффектов")
                    hint: Tr.s("Плавно смешивает звук при включении, выключении и изменении эффектов, без щелчков")
                    checked: root.app.fx_smooth
                    onToggled: bridge.setAppFlag("fx_smooth", !root.app.fx_smooth)
                }

                }

                SectionTitle { text: Tr.s("УСТРОЙСТВО ВЫВОДА") }
                Group {

                ToggleRow {
                    text: Tr.s("Автовыбор устройства")
                    hint: Tr.s("Следовать за устройством по умолчанию. Вручную: нажмите на название устройства внизу главного экрана")
                    checked: root.app.output_auto
                    onToggled: {
                        bridge.refreshOutputs();
                        bridge.setAppFlag("output_auto", !root.app.output_auto);
                    }
                }
                Text {
                    Layout.fillWidth: true
                    visible: !!bridge.player.output_lost
                    text: bridge.player.output_lost ? bridge.player.output_lost + Tr.s(". Выберите другое устройство или включите автовыбор") : ""
                    color: "#FFB4A8"
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                    wrapMode: Text.WordWrap
                }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: deviceCol.implicitHeight + 24
                    radius: Theme.radiusMedium
                    color: "#0EFFFFFF"
                    border.width: 1
                    border.color: "#1DFFFFFF"
                    ColumnLayout {
                        id: deviceCol
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.margins: 12
                        spacing: 4
                        Text {
                            Layout.fillWidth: true
                            text: root.player.device ? root.player.device.name : Tr.s("устройство не найдено")
                            color: Theme.textPrimary
                            font.family: Theme.fontFamily
                            font.pixelSize: 13
                            font.weight: Font.DemiBold
                            elide: Text.ElideRight
                        }
                        Text {
                            Layout.fillWidth: true
                            visible: !!root.player.device
                            text: root.player.device
                                  ? "API: " + root.player.device.hostapi + "  ·  " + root.player.device.sample_rate
                                    + Tr.s(" Гц") + "  ·  " + root.player.device.channels + Tr.s(" кан.")
                                  : ""
                            color: Theme.accentSoft
                            font.family: Theme.monoFamily
                            font.pixelSize: 11
                            elide: Text.ElideRight
                        }
                        Text {
                            Layout.fillWidth: true
                            visible: bridge.graphicsInfo.length > 0
                            text: Tr.s("Графика: ") + bridge.graphicsInfo
                            color: Theme.textMuted
                            font.family: Theme.monoFamily
                            font.pixelSize: 10
                            elide: Text.ElideRight
                        }
                    }
                }

                }

                SectionTitle { text: Tr.s("СИСТЕМА") }
                Group {

                ToggleRow {
                    text: Tr.s("Значок в трее")
                    hint: Tr.s("Значок аудио-сервера возле часов. Без него закрыть плеер можно кнопкой ниже")
                    checked: root.app.tray
                    onToggled: bridge.setAppFlag("tray", !root.app.tray)
                }
                ToggleRow {
                    text: Tr.s("Медиаклавиши")
                    hint: Tr.s("Реакция на кнопки Play/Pause/Next/Prev клавиатуры и наушников")
                    checked: root.app.media_keys
                    onToggled: bridge.setAppFlag("media_keys", !root.app.media_keys)
                }
                ToggleRow {
                    visible: Qt.platform.os === "windows"
                    text: Tr.s("Скруглённая обложка в панели Windows")
                    hint: Tr.s("Прозрачные скруглённые углы обложки в мультимедийной панели (нужны медиаклавиши)")
                    enabled: root.app.media_keys
                    checked: root.app.smtc_round
                    onToggled: bridge.setAppFlag("smtc_round", !root.app.smtc_round)
                }
                ToggleRow {
                    visible: Qt.platform.os === "windows"
                    text: Tr.s("Реакция обложки на звук в панели Windows")
                    hint: Tr.s("Экспериментально: обложка в мультимедийной панели меняет размер в такт звуку")
                    enabled: root.app.media_keys
                    checked: root.app.smtc_pulse
                    onToggled: bridge.setAppFlag("smtc_pulse", !root.app.smtc_pulse)
                }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 34
                    radius: Theme.radiusMedium
                    color: aboutArea.containsMouse ? "#22FFB45E" : "#0EFFFFFF"
                    border.width: 1
                    border.color: "#1DFFFFFF"
                    Text {
                        anchors.centerIn: parent
                        text: Tr.s("О программе")
                        color: Theme.textSecondary
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                    }
                    MouseArea {
                        id: aboutArea
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.aboutRequested()
                    }
                }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 34
                    radius: Theme.radiusMedium
                    color: quitArea.containsMouse ? "#22FF6B6B" : "#0EFFFFFF"
                    border.width: 1
                    border.color: "#1DFFFFFF"
                    enabled: bridge.connected
                    opacity: enabled ? 1 : 0.4
                    Text {
                        anchors.centerIn: parent
                        text: Tr.s("Полностью закрыть плеер (остановить звук)")
                        color: Theme.textSecondary
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                    }
                    MouseArea {
                        id: quitArea
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: bridge.shutdownBackend()
                    }
                }

                }

                SectionTitle { text: Tr.s("ТРАНСЛЯЦИЯ ПО HTTP") }
                Group {

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: streamCol.implicitHeight + 30
                    radius: Theme.radiusMedium
                    color: "#0EFFFFFF"
                    border.width: 1
                    border.color: "#1DFFFFFF"

                    ColumnLayout {
                        id: streamCol
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.margins: 15
                        spacing: 6

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 10
                            IconGlyph {
                                width: 18
                                height: 18
                                autoHover: true
                                name: "broadcast"
                                color: root.stream.running ? Theme.accent : Theme.textMuted
                                lineWidth: 1.6
                            }
                            ColumnLayout {
                                spacing: 1
                                Text {
                                    text: Tr.s("ИНТЕРНЕТ-РАДИО")
                                    color: Theme.textPrimary
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 11
                                    font.weight: Font.DemiBold
                                    font.letterSpacing: 1.1
                                }
                                Text {
                                    text: root.stream.running
                                          ? Tr.s("слушателей: ") + root.stream.listeners
                                          : Tr.s("выключено")
                                    color: Theme.textMuted
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 9
                                }
                            }
                            Item { Layout.fillWidth: true }
                            PillSwitch {
                                id: streamSwitch
                                toolTip: Tr.s("Запустить / остановить трансляцию")
                                checked: root.stream.enabled
                                enabled: bridge.connected
                                onToggled: bridge.setStreamEnabled(!checked)
                            }
                        }

                        ParamSlider {
                            Layout.fillWidth: true
                            Layout.topMargin: 6
                            compact: true
                            label: Tr.s("Громкость трансляции")
                            toolTip: Tr.s("Громкость звука для слушателей (не влияет на громкость плеера)")
                            from: 0
                            to: 1
                            stepSize: 0.01
                            decimals: 0
                            displayScale: 100
                            suffix: "%"
                            backendValue: root.stream.volume
                            enabled: bridge.connected
                            onCommitted: function(value) { bridge.setStreamVolume(value); }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            Layout.topMargin: 4
                            spacing: 6
                            Text {
                                text: Tr.s("Битрейт")
                                color: Theme.textSecondary
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                                Layout.rightMargin: 4
                            }
                            Repeater {
                                model: [96, 128, 160, 192, 256, 320]
                                delegate: Rectangle {
                                    required property int modelData
                                    readonly property bool current: root.stream.bitrate === modelData
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: 26
                                    radius: 8
                                    color: current ? "#26FFB45E" : "#0EFFFFFF"
                                    border.width: 1
                                    border.color: current ? "#66FFB45E" : "#1DFFFFFF"
                                    Text {
                                        anchors.centerIn: parent
                                        text: modelData
                                        color: parent.current ? Theme.textPrimary : Theme.textSecondary
                                        font.family: Theme.monoFamily
                                        font.pixelSize: 10
                                    }
                                    MouseArea {
                                        anchors.fill: parent
                                        cursorShape: Qt.PointingHandCursor
                                        enabled: bridge.connected
                                        onClicked: bridge.setStreamBitrate(modelData)
                                    }
                                }
                            }
                            Text {
                                text: Tr.s("кбит/с")
                                color: Theme.textMuted
                                font.family: Theme.fontFamily
                                font.pixelSize: 10
                            }
                        }

                        Text {
                            Layout.fillWidth: true
                            text: Tr.s("Адрес потока (MP3):")
                            color: Theme.textSecondary
                            font.family: Theme.fontFamily
                            font.pixelSize: 11
                        }
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 30
                            radius: 8
                            color: "#14FFFFFF"
                            border.width: 1
                            border.color: "#22FFFFFF"
                            TextInput {
                                anchors.fill: parent
                                anchors.leftMargin: 10
                                anchors.rightMargin: 10
                                verticalAlignment: TextInput.AlignVCenter
                                readOnly: true
                                selectByMouse: true
                                text: root.streamUrl
                                color: root.stream.running ? Theme.accentSoft : Theme.textMuted
                                font.family: Theme.monoFamily
                                font.pixelSize: 11
                                clip: true
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 10
                            Text {
                                text: Tr.s("Порт")
                                color: Theme.textSecondary
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                            }
                            Rectangle {
                                Layout.preferredWidth: 84
                                Layout.preferredHeight: 28
                                radius: 8
                                color: "#14FFFFFF"
                                border.width: 1
                                border.color: portInput.activeFocus ? "#80FFB45E" : "#22FFFFFF"
                                TextInput {
                                    id: portInput
                                    anchors.fill: parent
                                    anchors.leftMargin: 8
                                    anchors.rightMargin: 8
                                    verticalAlignment: TextInput.AlignVCenter
                                    inputMethodHints: Qt.ImhDigitsOnly
                                    validator: IntValidator { bottom: 1; top: 65535 }
                                    selectByMouse: true
                                    color: Theme.textPrimary
                                    font.family: Theme.monoFamily
                                    font.pixelSize: 12
                                    text: String(root.stream.port)
                                    onEditingFinished: {
                                        var v = parseInt(text);
                                        if (isNaN(v) || v === root.stream.port) { text = String(root.stream.port); return; }
                                        bridge.setStreamPort(v);
                                    }
                                    Connections {
                                        target: root
                                        function onStreamChanged() { if (!portInput.activeFocus) portInput.text = String(root.stream.port); }
                                    }
                                }
                            }
                            Item { Layout.fillWidth: true }
                            Text {
                                text: Tr.s("Доступ из сети")
                                color: Theme.textSecondary
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                            }
                            PillSwitch {
                                toolTip: Tr.s("Разрешить подключения с других устройств в локальной сети")
                                checked: root.stream.lan
                                enabled: bridge.connected
                                onToggled: bridge.setStreamLan(!checked)
                            }
                        }

                        Text {
                            Layout.fillWidth: true
                            visible: root.stream.lan
                            wrapMode: Text.WordWrap
                            text: Tr.s("Поток открыт для всех устройств вашей сети без пароля.")
                            color: Theme.accent
                            font.family: Theme.fontFamily
                            font.pixelSize: 10
                        }
                        Text {
                            Layout.fillWidth: true
                            visible: root.stream.error.length > 0
                            wrapMode: Text.WordWrap
                            text: Tr.s("Не удалось запустить трансляцию (порт занят?): ") + root.stream.error
                            color: Theme.danger
                            font.family: Theme.fontFamily
                            font.pixelSize: 10
                        }
                    }
                }

                }

                SectionTitle { text: Tr.s("ЯЗЫК") }
                Group {

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8
                    Repeater {
                        model: [ { code: "ru", name: "Русский" }, { code: "en", name: "English" } ]
                        delegate: Rectangle {
                            required property var modelData
                            readonly property bool current: bridge.language === modelData.code
                            Layout.fillWidth: true
                            Layout.preferredHeight: 36
                            radius: Theme.radiusMedium
                            color: current ? "#26FFB45E" : "#0EFFFFFF"
                            border.width: 1
                            border.color: current ? "#66FFB45E" : "#1DFFFFFF"
                            Text {
                                anchors.centerIn: parent
                                text: modelData.name
                                color: parent.current ? Theme.textPrimary : Theme.textSecondary
                                font.family: Theme.fontFamily
                                font.pixelSize: 12
                                font.weight: Font.DemiBold
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: bridge.setLanguage(modelData.code)
                            }
                        }
                    }
                }

                Item { Layout.preferredHeight: 6 }
                }
            }
        }
    }
}
