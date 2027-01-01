import QtQuick
import QtQuick.Templates as T
import Noctara

T.ScrollBar {
    id: control

    // Space kept free at the start/end (a list that runs under top/bottom chrome keeps its bar clear of it).
    property real startInset: 0
    property real endInset: 0
    // Driven by SmoothScroll while wheel inertia glides (direct contentY updates do not toggle Flickable.moving).
    property bool smoothScrollActive: false

    implicitWidth: 10 * Theme.scale
    implicitHeight: 10 * Theme.scale
    padding: 2 * Theme.scale
    topPadding: padding + (orientation === Qt.Vertical ? startInset : 0)
    bottomPadding: padding + (orientation === Qt.Vertical ? endInset : 0)
    minimumSize: 0.08
    visible: policy !== T.ScrollBar.AlwaysOff && size < 1.0

    contentItem: Rectangle {
        radius: width / 2
        color: control.pressed ? Theme.colors.textSecondary : Theme.colors.textTertiary
        opacity: (control.active || control.hovered || control.smoothScrollActive) ? 0.8 : 0.0
        Behavior on opacity { NumberAnimation { duration: Theme.motion.slow } }
    }
}
