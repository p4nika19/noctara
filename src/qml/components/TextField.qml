import QtQuick
import QtQuick.Templates as T
import Noctara

T.TextField {
    id: control

    property string iconName
    property bool monospace: false
    property bool clearable: false
    property string clearText: qsTr("Clear")
    property bool dismissOnOutsideClick: false
    signal cleared()

    implicitWidth: Math.max(220 * Theme.scale, implicitBackgroundWidth)
    implicitHeight: Theme.space.controlHeight
    leftPadding: iconName.length > 0 ? Theme.space.xl + Theme.space.lg : Theme.space.lg
    rightPadding: clearable && length > 0 ? clearButton.width + Theme.space.xs * 2 : Theme.space.md
    verticalAlignment: TextInput.AlignVCenter
    font: monospace ? Theme.font.mono : Theme.font.body
    color: Theme.colors.textPrimary
    placeholderTextColor: Theme.colors.textTertiary
    selectionColor: Theme.colors.selection
    selectedTextColor: Theme.colors.textPrimary
    hoverEnabled: true
    Accessible.name: placeholderText

    Text {
        x: control.leftPadding
        width: control.width - control.leftPadding - control.rightPadding
        height: control.height
        verticalAlignment: Text.AlignVCenter
        text: control.placeholderText
        font: control.font
        color: control.placeholderTextColor
        elide: Text.ElideRight
        visible: control.length === 0 && !control.preeditText
    }

    // The field's surface (fill, edge, sheen); 0 leaves only the icon and the placeholder (a collapsed FilterField).
    property real chrome: 1

    background: Item {
        // Recessed translucent input well (distinct from elevated glass buttons — no convex top gloss sheen).
        Rectangle {
            anchors.fill: parent
            opacity: control.chrome
            visible: opacity > 0
            radius: Math.min(Theme.radius.button, height / 2)
            color: Theme.dark
                ? Qt.rgba(0, 0, 0, control.activeFocus ? 0.30 : control.hovered ? 0.25 : 0.20)
                : Qt.rgba(1, 1, 1, control.activeFocus ? 0.72 : control.hovered ? 0.62 : 0.52)
            border.width: Theme.space.hairline
            border.color: control.activeFocus ? Theme.colors.focusRing
                        : (Theme.dark ? Qt.rgba(1, 1, 1, control.hovered ? 0.16 : 0.10)
                                      : Qt.rgba(0, 0, 0, control.hovered ? 0.15 : 0.11))
            // Subtle inner top shade and bottom catch strengthen the recessed input cue.
            Rectangle {
                anchors.fill: parent
                anchors.margins: Theme.space.hairline
                radius: Math.max(0, parent.radius - Theme.space.hairline)
                visible: Theme.glass.translucent && !Theme.glass.flat
                gradient: Gradient {
                    GradientStop { position: 0.0; color: Theme.dark ? Qt.rgba(0, 0, 0, 0.14) : Qt.rgba(0, 0, 0, 0.04) }
                    GradientStop { position: 0.25; color: "transparent" }
                    GradientStop { position: 1.0; color: Theme.dark ? Qt.rgba(1, 1, 1, 0.03) : Qt.rgba(1, 1, 1, 0.25) }
                }
            }
        }
        Icon {
            visible: control.iconName.length > 0
            anchors.left: parent.left
            anchors.leftMargin: Theme.space.md + Theme.space.xxs
            anchors.verticalCenter: parent.verticalCenter
            name: control.iconName
            size: Theme.space.iconSizeSmall
            color: Theme.targetColors.iconSecondary
        }
    }

    FocusDismiss {
        target: control
        active: control.dismissOnOutsideClick && control.activeFocus
    }

    IconButton {
        id: clearButton
        objectName: "clearButton"
        anchors.right: parent.right
        anchors.rightMargin: Theme.space.xs
        anchors.verticalCenter: parent.verticalCenter
        width: Theme.space.controlHeightSmall
        height: width
        visible: control.clearable && control.length > 0
        material: "flat"
        iconName: "x"
        iconSize: Theme.space.iconSizeSmall
        text: control.clearText
        onClicked: control.cleared()
    }
}
