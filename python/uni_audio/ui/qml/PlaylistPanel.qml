import QtQuick
import UniKit
import QtQuick.Controls
import QtQuick.Layouts
import "." 

Rectangle {
    id: root
    readonly property bool isOverlay: true
    property bool opened: false
    signal closeRequested()
    signal clearRequested()
    signal trackActivated(int index)

    width: 390
    radius: 20
    color: Qt.rgba(0.035, 0.047, 0.069, 0.94)
    border.width: 1
    border.color: "#2EFFFFFF"

    function fmt(seconds) {
        if (!isFinite(seconds) || seconds < 0) seconds = 0;
        var total = Math.floor(seconds + 0.5);
        var m = Math.floor(total / 60);
        var s = total % 60;
        return m + ":" + (s < 10 ? "0" : "") + s;
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 18
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            ColumnLayout {
                spacing: 2
                Text {
                    text: Tr.s("Очередь")
                    color: Theme.textPrimary
                    font.family: Theme.fontFamily
                    font.pixelSize: 20
                    font.weight: Font.DemiBold
                }
                Text {
                    text: Tr.s("Треков: ") + queueModel.count
                    color: Theme.textMuted
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                }
            }
            Item { Layout.fillWidth: true }
            MiniButton {
                icon: "close"
                toolTip: Tr.s("Закрыть очередь")
                hintAlign: "right"
                onClicked: root.closeRequested()
            }
        }

        Rectangle {
            Layout.fillWidth: true
            height: 1
            color: "#18FFFFFF"
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            ListView {
                id: list
                anchors.fill: parent
                clip: true
                spacing: 4
                model: queueModel
                ScrollBar.vertical: ScrollBar {
                    policy: ScrollBar.AsNeeded
                    width: 6
                }

                // Files lying directly in the opened folder come first with no
                // header; every sub-folder follows as a group named after the
                // folder itself (never a path).
                section.property: "group"
                section.criteria: ViewSection.FullString
                section.delegate: Item {
                    required property string section
                    width: list.width - 10
                    height: section.length > 0 ? 30 : 0
                    visible: section.length > 0
                    Row {
                        anchors.left: parent.left
                        anchors.leftMargin: 4
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 4
                        spacing: 7
                        IconGlyph {
                            anchors.verticalCenter: parent.verticalCenter
                            width: 13
                            height: 13
                            name: "folder"
                            color: Theme.textMuted
                            lineWidth: 1.2
                        }
                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            width: parent.width - 20
                            text: section
                            color: Theme.textSecondary
                            font.family: Theme.fontFamily
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                            elide: Text.ElideRight
                        }
                    }
                }

                delegate: Rectangle {
                    id: row
                    required property string title
                    required property string artist
                    required property real duration
                    required property bool active
                    required property bool missing
                    required property int trackIndex
                    required property int index
                    width: list.width - 10
                    height: 56
                    opacity: missing ? 0.45 : 1.0
                    radius: 11
                    color: active ? "#22FFB45E" : (rowMouse.containsMouse ? "#12FFFFFF" : "transparent")
                    border.width: active ? 1 : 0
                    border.color: "#35FFB45E"

                    MouseArea {
                        id: rowMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.trackActivated(trackIndex)
                    }

                    Text {
                        anchors.left: parent.left
                        anchors.leftMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        width: 22
                        text: (index + 1).toString().padStart(2, "0")
                        color: active ? Theme.accent : Theme.textMuted
                        font.family: Theme.monoFamily
                        font.pixelSize: 10
                    }

                    Column {
                        anchors.left: parent.left
                        anchors.leftMargin: 42
                        anchors.right: durationText.left
                        anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 2
                        MarqueeText {
                            width: parent.width
                            text: title
                            color: active ? Theme.textPrimary : "#D7DEEA"
                            font.family: Theme.fontFamily
                            font.pixelSize: 12
                        }
                        Text {
                            width: parent.width
                            text: missing ? Tr.s("Файл не найден") : (artist.length > 0 ? artist : Tr.s("Неизвестный исполнитель"))
                            color: Theme.textMuted
                            font.family: Theme.fontFamily
                            font.pixelSize: 10
                            elide: Text.ElideRight
                        }
                    }

                    Text {
                        id: durationText
                        anchors.right: parent.right
                        anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        text: root.fmt(duration)
                        color: Theme.textMuted
                        font.family: Theme.monoFamily
                        font.pixelSize: 10
                    }
                }
            }

            Column {
                anchors.centerIn: parent
                spacing: 8
                visible: list.count === 0
                IconGlyph {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 32
                    height: 32
                    name: "queue"
                    color: Theme.textMuted
                    lineWidth: 1.4
                }
                Text {
                    text: Tr.s("Очередь пуста")
                    color: Theme.textMuted
                    font.family: Theme.fontFamily
                    font.pixelSize: 12
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Text {
                Layout.fillWidth: true
                text: Tr.s("Перетащите файлы или папку в окно")
                color: Theme.textMuted
                font.family: Theme.fontFamily
                font.pixelSize: 10
                elide: Text.ElideRight
            }
            Rectangle {
                implicitWidth: 90
                implicitHeight: 28
                radius: 8
                color: clearMouse.containsMouse ? "#22FFFFFF" : "transparent"
                border.width: 1
                border.color: Theme.border
                Text {
                    anchors.centerIn: parent
                    text: Tr.s("Очистить")
                    color: Theme.textSecondary
                    font.family: Theme.fontFamily
                    font.pixelSize: 10
                }
                MouseArea {
                    id: clearMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    enabled: queueModel.count > 0
                    onClicked: root.clearRequested()
                }
                HintPlate {
                    text: Tr.s("Очистить очередь")
                    shown: clearMouse.containsMouse && queueModel.count > 0
                    below: false
                    alignment: "right"
                }
            }
        }
    }
}
