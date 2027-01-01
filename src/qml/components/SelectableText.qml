import QtQuick
import QtQuick.Window
import Noctara

// Read-only selectable plain text for full detail pages (titles, artist/owner names, descriptions and bios).
// Supports mouse drag / double-click selection, Ctrl+C (including Cyrillic layout), Ctrl+A, Escape to deselect,
// right-click glass ContextMenu ("Copy") when text is selected, optional line clamping with `truncated` for
// "Show more / Show less", and optional single-click navigation (`clickable: true`) without blocking drag selection.
Item {
    id: root

    property string text: ""
    property font font: Theme.font.body
    property color color: Theme.colors.textPrimary
    property color hoverColor: Theme.colors.accent
    property bool clickable: false
    property int wrapMode: TextEdit.Wrap
    property int maxLines: 0
    property int horizontalAlignment: TextEdit.AlignLeft
    property int accessibleRole: Accessible.StaticText
    property var extraContextActions: []

    readonly property bool truncated: maxLines > 0 && edit.lineCount > maxLines
    readonly property string selectedText: edit.selectedText
    readonly property bool hasSelection: edit.selectedText.length > 0
    readonly property real contentWidth: edit.contentWidth
    readonly property real contentHeight: edit.contentHeight
    readonly property real lineStep: edit.lineCount > 0 && edit.contentHeight > 0
                                     ? edit.contentHeight / edit.lineCount
                                     : Math.max(1, fontMetrics.lineSpacing)

    property bool menuActive: false

    signal activated()

    function deselect() {
        edit.deselect()
        if (edit.activeFocus)
            edit.focus = false
    }

    function copySelected() {
        if (edit.selectedText.length === 0)
            return false
        if (typeof App !== "undefined" && App && App.copyText)
            App.copyText(edit.selectedText)
        else
            edit.copy()
        return true
    }

    implicitWidth: Math.ceil(edit.contentWidth)
    implicitHeight: text.length === 0 ? 0
                  : (truncated ? Math.ceil(maxLines * lineStep) : Math.ceil(edit.contentHeight))
    clip: truncated

    FontMetrics {
        id: fontMetrics
        font: root.font
    }

    FocusDismiss {
        target: edit
        active: edit.activeFocus && !root.menuActive
    }

    readonly property bool overLinkText: root.clickable && root.text.length > 0 && textHover.hovered
                                         && textHover.point.position.x <= edit.contentWidth

    TextEdit {
        id: edit
        objectName: "selectableTextEdit"
        width: root.width
        text: root.text
        font: root.font
        color: root.overLinkText && !root.hasSelection ? root.hoverColor : root.color
        selectionColor: Theme.colors.selection
        selectedTextColor: root.color
        readOnly: true
        selectByMouse: true
        selectByKeyboard: true
        persistentSelection: true
        cursorVisible: false
        activeFocusOnTab: false
        textFormat: TextEdit.PlainText
        wrapMode: root.wrapMode
        horizontalAlignment: root.horizontalAlignment
        topPadding: 0
        bottomPadding: 0
        leftPadding: 0
        rightPadding: 0
        Accessible.role: root.accessibleRole
        Accessible.name: root.text

        onActiveFocusChanged: {
            if (!activeFocus && !root.menuActive)
                deselect()
        }

        Keys.onPressed: event => {
            const ctrl = (event.modifiers & Qt.ControlModifier) !== 0
            const lower = event.text ? event.text.toLowerCase() : ""
            if (event.matches(StandardKey.Copy) || (ctrl && (event.key === Qt.Key_C || lower === "c" || lower === "с"))) {
                if (root.copySelected())
                    event.accepted = true
                return
            }
            if (event.matches(StandardKey.SelectAll) || (ctrl && (event.key === Qt.Key_A || lower === "a" || lower === "ф"))) {
                edit.selectAll()
                event.accepted = true
                return
            }
            if (event.key === Qt.Key_Escape && edit.selectedText.length > 0) {
                root.deselect()
                event.accepted = true
            }
        }

        HoverHandler {
            id: textHover
            cursorShape: root.overLinkText && !root.hasSelection ? Qt.PointingHandCursor : Qt.IBeamCursor
        }

        // Single-click navigation on clickable artist/owner links without interfering with TextEdit drag selection.
        TapHandler {
            enabled: root.clickable && root.text.length > 0
            acceptedButtons: Qt.LeftButton
            gesturePolicy: TapHandler.DragThreshold
            onTapped: eventPoint => {
                if (edit.selectedText.length === 0 && eventPoint.position.x <= edit.contentWidth)
                    root.activated()
            }
        }

        // Right-click opens Noctara's glass context menu with "Copy" whenever text is selected.
        TapHandler {
            acceptedButtons: Qt.RightButton
            onTapped: eventPoint => {
                const selected = edit.selectedText
                if (selected.length === 0)
                    return
                const win = root.Window.window
                if (win && win.showTextMenu) {
                    root.menuActive = true
                    win.showTextMenu(selected, root, eventPoint.position, root.extraContextActions, () => {
                        root.menuActive = false
                        if (!edit.activeFocus)
                            edit.deselect()
                    })
                }
            }
        }
    }
}
