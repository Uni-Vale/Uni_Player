import QtQuick
import QtQuick.Layouts
import UniKit
import "."

// About: logo, name, version, author, links and a copyable e-mail.
FocusScope {
    id: root
    readonly property bool isOverlay: true
    visible: false
    z: 410

    readonly property var info: bridge.aboutInfo
    property bool copied: false

    function show() { copied = false; visible = true; forceActiveFocus(); }
    function close() { visible = false; }

    Keys.onEscapePressed: root.close()
    Keys.onTabPressed: function (e) { e.accepted = true; }
    Keys.onBacktabPressed: function (e) { e.accepted = true; }

    Timer { id: copiedTimer; interval: 1600; onTriggered: root.copied = false }

    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusWindow
        color: "#CC050810"
        MouseArea { anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.AllButtons; onClicked: root.close() }
    }

    component LinkButton: Rectangle {
        id: btn
        property string text: ""
        signal clicked()
        Layout.fillWidth: true
        Layout.preferredHeight: 34
        radius: Theme.radiusMedium
        color: area.containsMouse ? "#26FFB45E" : "#0EFFFFFF"
        border.width: 1
        border.color: area.containsMouse ? "#66FFB45E" : "#1DFFFFFF"
        Behavior on color { ColorAnimation { duration: Theme.animations ? 120 : 0 } }
        Text {
            anchors.centerIn: parent
            text: btn.text
            color: Theme.textPrimary
            font.family: Theme.fontFamily
            font.pixelSize: 12
            font.weight: Font.DemiBold
        }
        MouseArea {
            id: area
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: btn.clicked()
        }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 48, 380)
        height: col.implicitHeight + 40
        radius: Theme.radiusLarge
        color: "#F2101722"
        border.width: 1
        border.color: "#33FFFFFF"
        MouseArea { anchors.fill: parent }

        ColumnLayout {
            id: col
            anchors.fill: parent
            anchors.margins: 20
            spacing: 10

            Image {
                Layout.alignment: Qt.AlignHCenter
                Layout.preferredWidth: 84
                Layout.preferredHeight: 84
                source: root.info.icon || ""
                visible: status === Image.Ready
                sourceSize.width: 168
                sourceSize.height: 168
                fillMode: Image.PreserveAspectFit
                smooth: true
            }
            Text {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                text: root.info.name || ""
                color: Theme.textPrimary
                font.family: Theme.fontFamily
                font.pixelSize: 22
                font.weight: Font.DemiBold
            }
            Text {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                text: Tr.s("Версия") + " " + (root.info.version || "")
                color: Theme.textMuted
                font.family: Theme.monoFamily
                font.pixelSize: 11
            }
            Text {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                visible: !!root.info.author
                text: Tr.s("Автор") + ": " + (root.info.author || "")
                color: Theme.textSecondary
                font.family: Theme.fontFamily
                font.pixelSize: 12
            }

            Rectangle { Layout.fillWidth: true; Layout.topMargin: 4; height: 1; color: "#18FFFFFF" }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                LinkButton {
                    visible: !!root.info.telegram
                    text: "Telegram"
                    onClicked: bridge.openExternal(root.info.telegram)
                }
                LinkButton {
                    visible: !!root.info.github
                    text: "GitHub"
                    onClicked: bridge.openExternal(root.info.github)
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 40
                visible: !!root.info.email
                radius: Theme.radiusMedium
                color: "#0EFFFFFF"
                border.width: 1
                border.color: "#1DFFFFFF"
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 12
                    anchors.rightMargin: 6
                    spacing: 8
                    Text {
                        Layout.fillWidth: true
                        text: root.info.email || ""
                        color: Theme.accentSoft
                        font.family: Theme.monoFamily
                        font.pixelSize: 12
                        elide: Text.ElideRight
                    }
                    Rectangle {
                        Layout.preferredWidth: copyLabel.implicitWidth + 24
                        Layout.preferredHeight: 28
                        radius: 8
                        color: copyArea.containsMouse ? "#26FFB45E" : "#14FFFFFF"
                        border.width: 1
                        border.color: root.copied ? "#66FFB45E" : "#22FFFFFF"
                        Text {
                            id: copyLabel
                            anchors.centerIn: parent
                            text: root.copied ? Tr.s("Скопировано") : Tr.s("Копировать")
                            color: Theme.textPrimary
                            font.family: Theme.fontFamily
                            font.pixelSize: 11
                        }
                        MouseArea {
                            id: copyArea
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                bridge.copyToClipboard(root.info.email);
                                root.copied = true;
                                copiedTimer.restart();
                            }
                        }
                    }
                }
            }

            LinkButton {
                Layout.topMargin: 4
                text: Tr.s("Закрыть")
                onClicked: root.close()
            }
        }
    }
}
