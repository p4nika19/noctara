import QtQuick
import Noctara

// Mutually exclusive options. model: [{id, label, enabled, reason}]. When given more width than it needs
// (e.g. full-width in settings), segments share it equally.
//
// Segment geometry is computed from the labels' font metrics and the control's width, not read back from the
// delegates: the pill then follows resizes exactly, and a model refresh (which recreates the delegates) with
// the same labels changes nothing, so the pill never jumps.
FocusScope {
    id: root

    property var model: []
    property string currentId
    signal activated(string id)

    readonly property int currentIndex: {
        for (let i = 0; i < model.length; ++i)
            if (model[i].id === currentId) return i
        return -1
    }
    readonly property real inset: 3 * Theme.scale
    readonly property var naturalWidths: model.map(m => Math.ceil(metrics.advanceWidth(m.label)) + Theme.space.lg * 2)
    readonly property real naturalSegment: naturalWidths.reduce((a, b) => Math.max(a, b), 0)
    readonly property var segmentWidths: {
        const share = (width - inset * 2) / Math.max(1, model.length)
        return naturalWidths.map(w => Math.max(w, share))
    }
    readonly property real pillX: {
        let x = inset
        for (let i = 0; i < currentIndex; ++i) x += segmentWidths[i]
        return x
    }

    FontMetrics {
        id: metrics
        font: Theme.font.label
    }

    implicitWidth: naturalSegment * model.length + inset * 2
    implicitHeight: Theme.space.controlHeight - 4 * Theme.scale
    activeFocusOnTab: true
    Accessible.role: Accessible.PageTabList

    Keys.onLeftPressed: step(-1)
    Keys.onRightPressed: step(1)
    function step(delta) {
        for (let i = currentIndex + delta; i >= 0 && i < model.length; i += delta) {
            if (model[i].enabled !== false) { activated(model[i].id); return }
        }
    }

    // Recessed translucent track so the sliding active capsule reads clearly as an elevated glass pill (Apple HIG).
    Rectangle {
        id: track
        anchors.fill: parent
        radius: Math.min(Theme.radius.button, height / 2)
        color: Theme.dark ? Qt.rgba(0, 0, 0, 0.22) : Qt.rgba(0, 0, 0, 0.055)
        border.width: Theme.space.hairline
        border.color: Theme.dark ? Qt.rgba(1, 1, 1, 0.09) : Qt.rgba(0, 0, 0, 0.08)
    }
    Item {
        id: pill
        visible: root.currentIndex >= 0 && width > 0
        x: root.pillX
        y: root.inset
        width: root.currentIndex >= 0 ? root.segmentWidths[root.currentIndex] : 0
        height: root.height - root.inset * 2
        Behavior on x { NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard } }
        Behavior on width { NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard } }

        Shadow {
            anchors.fill: parent
            z: -2
            active: Graphics.hardware && !Theme.glass.flat
            radius: pillFill.radius
            blur: 10 * Theme.scale
            spread: -2 * Theme.scale
            offsetY: 2 * Theme.scale
            color: Theme.dark ? Qt.rgba(0, 0, 0, 0.32) : Qt.rgba(0, 0, 0, 0.10)
        }
        Shadow {
            anchors.fill: parent
            z: -1
            radius: pillFill.radius
            blur: 18 * Theme.scale
            spread: -6 * Theme.scale
            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                           Theme.glass.glowControls ? Theme.glass.glow * 0.65 : 0)
        }
        Rectangle {
            id: pillFill
            anchors.fill: parent
            radius: Math.max(0, track.radius - root.inset)
            color: Theme.dark
                ? Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.26)
                : Qt.rgba(1, 1, 1, 0.90)
            border.width: Theme.space.hairline
            border.color: Theme.dark
                ? Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.48)
                : Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.32)
        }
        RimLight {
            anchors.fill: parent
            radius: pillFill.radius
            reach: height * 0.5
            visible: !Theme.glass.flat
            color: Theme.dark ? Qt.rgba(1, 1, 1, 0.24) : Qt.rgba(1, 1, 1, 0.95)
        }
    }
    FocusRing { target: root; targetRadius: track.radius; visible: root.activeFocus }

    Row {
        x: root.inset
        anchors.verticalCenter: parent.verticalCenter
        Repeater {
            id: repeater
            model: root.model
            delegate: Item {
                id: segment
                required property var modelData
                required property int index
                readonly property bool selected: index === root.currentIndex
                readonly property bool available: modelData.enabled !== false
                width: root.segmentWidths[index] || 0
                height: root.height - root.inset * 2
                Accessible.role: Accessible.PageTab
                Accessible.name: modelData.label
                Accessible.checked: selected

                Text {
                    id: label
                    anchors.centerIn: parent
                    width: Math.max(0, segment.width - Theme.space.sm)
                    horizontalAlignment: Text.AlignHCenter
                    text: segment.modelData.label
                    font: Theme.font.label
                    elide: Text.ElideRight
                    color: segment.selected ? Theme.colors.textPrimary
                                            : (area.containsMouse ? Theme.colors.textPrimary : Theme.colors.textSecondary)
                    opacity: segment.available ? 1 : 0.4
                }
                MouseArea {
                    id: area
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: segment.available ? Qt.PointingHandCursor : Qt.ForbiddenCursor
                    onClicked: if (segment.available) root.activated(segment.modelData.id)
                }
                LazyTooltip {
                    host: segment
                    shown: area.containsMouse && !segment.available && (segment.modelData.reason || "").length > 0
                    text: segment.modelData.reason || ""
                }
            }
        }
    }
}
