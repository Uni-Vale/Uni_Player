import QtQuick
import QtQuick.Layouts
import UniKit
import "."

// Track properties: file name always, title / artist / album when the
// container accepts tags.
FocusScope {
    id: root
    readonly property bool isOverlay: true
    visible: false
    z: 410

    property var props: ({})
    readonly property bool tagsOk: props.tags_supported === true

    signal accepted(string filename, string title, string artist, string album)

    function show(values) {
        props = values || ({});
        nameField.text = props.filename || "";
        titleField.text = props.title || "";
        artistField.text = props.artist || "";
        albumField.text = props.album || "";
        visible = true;
        nameField.forceActiveFocus();
        nameField.selectAll();
    }
    function close() { visible = false; }
    function confirm() {
        if (nameField.text.trim().length === 0) return;
        accepted(nameField.text.trim(), titleField.text.trim(), artistField.text.trim(), albumField.text.trim());
        close();
    }

    Keys.onEscapePressed: root.close()
    onActiveFocusChanged: if (visible && !activeFocus)
        Qt.callLater(function () { if (root.visible && !root.activeFocus) nameField.forceActiveFocus(); })
    // Nothing typed here may reach the player behind (Tab would move focus
    // to its buttons and pop their hints).
    Keys.onTabPressed: function (e) { e.accepted = true; }
    Keys.onBacktabPressed: function (e) { e.accepted = true; }

    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusWindow
        color: "#CC050810"
        MouseArea { anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.AllButtons; onClicked: root.close() }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 48, 520)
        height: col.implicitHeight + 36
        radius: Theme.radiusLarge
        color: "#F2101722"
        border.width: 1
        border.color: "#33FFFFFF"
        MouseArea { anchors.fill: parent }

        ColumnLayout {
            id: col
            anchors.fill: parent
            anchors.margins: 18
            spacing: 10

            Text {
                Layout.fillWidth: true
                text: Tr.s("Свойства трека")
                color: Theme.textPrimary
                font.family: Theme.fontFamily
                font.pixelSize: 13
            }

            component Field: ColumnLayout {
                id: fld
                property alias text: input.text
                property string label: ""
                property string suffix: ""
                property bool editable: true
                property Item next: null
                property Item prev: null
                readonly property Item input: input
                Layout.fillWidth: true
                spacing: 4
                function selectAll() { input.selectAll(); }
                function forceActiveFocus() { input.forceActiveFocus(); }
                Text {
                    text: fld.label
                    color: Theme.textMuted
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 36
                    radius: 10
                    color: "#14FFFFFF"
                    opacity: fld.editable ? 1 : 0.45
                    border.width: 1
                    border.color: input.activeFocus ? "#80FFB45E" : "#22FFFFFF"
                    // The whole box is a click target, not just the text line.
                    MouseArea {
                        anchors.fill: parent
                        enabled: fld.editable
                        cursorShape: Qt.IBeamCursor
                        onPressed: function (m) {
                            input.forceActiveFocus();
                            input.cursorPosition = input.length;
                            m.accepted = true;
                        }
                    }
                    TextInput {
                        id: input
                        objectName: "propsInput"
                        anchors.left: parent.left
                        anchors.right: suffixText.left
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: 12
                        anchors.rightMargin: 4
                        enabled: fld.editable
                        color: Theme.textPrimary
                        selectionColor: Theme.accentDeep
                        font.family: Theme.fontFamily
                        font.pixelSize: 13
                        clip: true
                        selectByMouse: true
                        activeFocusOnTab: true
                        Keys.onTabPressed: function (e) { if (fld.next) fld.next.forceActiveFocus(); e.accepted = true; }
                        Keys.onBacktabPressed: function (e) { if (fld.prev) fld.prev.forceActiveFocus(); e.accepted = true; }
                        Keys.onDownPressed: if (fld.next) fld.next.forceActiveFocus()
                        Keys.onUpPressed: if (fld.prev) fld.prev.forceActiveFocus()
                        onAccepted: root.confirm()
                    }
                    Text {
                        id: suffixText
                        anchors.right: parent.right
                        anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        text: fld.suffix
                        color: Theme.textMuted
                        font.family: Theme.fontFamily
                        font.pixelSize: 13
                    }
                }
            }

            Field { id: nameField; label: Tr.s("Имя файла"); suffix: root.props.ext || ""
                    next: titleField.input; prev: albumField.input }
            Field { id: titleField; label: Tr.s("Название"); editable: root.tagsOk
                    next: artistField.input; prev: nameField.input }
            Field { id: artistField; label: Tr.s("Исполнитель"); editable: root.tagsOk
                    next: albumField.input; prev: titleField.input }
            Field { id: albumField; label: Tr.s("Альбом"); editable: root.tagsOk
                    next: nameField.input; prev: artistField.input }

            Text {
                Layout.fillWidth: true
                visible: !root.tagsOk
                text: Tr.s("Этот формат не поддерживает теги: можно изменить только имя файла")
                color: Theme.textMuted
                font.family: Theme.fontFamily
                font.pixelSize: 11
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 10
                Item { Layout.fillWidth: true }
                Rectangle {
                    Layout.preferredWidth: 96
                    Layout.preferredHeight: 38
                    radius: 12
                    color: cm.containsMouse ? "#22FFFFFF" : "#14FFFFFF"
                    Text { anchors.centerIn: parent; text: Tr.s("Отмена"); color: Theme.textPrimary
                           font.family: Theme.fontFamily; font.pixelSize: 13 }
                    MouseArea { id: cm; anchors.fill: parent; hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor; onClicked: root.close() }
                }
                Rectangle {
                    Layout.preferredWidth: 140
                    Layout.preferredHeight: 38
                    radius: 12
                    color: om.containsMouse ? Theme.accentSoft : Theme.accent
                    Text { anchors.centerIn: parent; text: Tr.s("Сохранить"); color: "#1A1208"
                           font.family: Theme.fontFamily; font.pixelSize: 13; font.weight: Font.DemiBold }
                    MouseArea { id: om; anchors.fill: parent; hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor; onClicked: root.confirm() }
                }
            }
        }
    }
}
