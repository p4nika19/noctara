import QtQuick
import QtQuick.Window
import Noctara

// The play queue as a list (queue drawer, full-screen player): every item in playing order, the current one
// highlighted. Click plays an item; hovering offers "remove"; right-click opens the item's menu. Dragging a row
// moves it: the other rows make room while it is dragged (only on screen), and the queue itself changes once, when
// it is dropped. Near the top or bottom edge the list scrolls along.
ListView {
    id: list

    // False unloads the rows (the drawer is closed).
    property bool active: true
    // The first rows and a new queue (the model is reset) bring the current item into view; removing, moving or
    // adding items keeps the scroll position.
    property int shownCount: 0
    // Deferred centering when the drawer/panel opens before the view is laid out or populated.
    property bool pendingCenter: false

    // --- Dragging a row --------------------------------------------------------------------------
    readonly property real rowHeight: Theme.space.rowHeight
    property int dragFrom: -1  // the row being dragged, -1 while none is
    property real dragStart: 0  // where the pointer took it, in content coordinates
    property real dragAnchorY: 0  // where inside the row the pointer grabbed it
    property real dragSlotY: 0  // the grabbed delegate's layout y inside contentItem
    property real pointerY: 0  // the pointer, in view coordinates
    property string dragTitle: ""
    property string dragSubtitle: ""
    property string dragThumbnail: ""
    property bool dragCurrent: false
    property bool dragProtected: false
    property bool dragPending: false
    readonly property real dragOffset: dragFrom < 0 ? 0 : pointerY + contentY - dragStart
    readonly property int dragTo: dragFrom < 0 ? -1
                                  : Math.max(0, Math.min(count - 1, dragFrom + Math.round(dragOffset / rowHeight)))
    // Distance from the grabbed delegate's layout slot to the viewport so cacheBuffer keeps its MouseArea alive.
    readonly property real dragSpan: dragFrom < 0 ? 0
        : Math.max(0, contentY - dragSlotY, dragSlotY + rowHeight - (contentY + height))

    // How far a row moves aside to make room for the dragged one.
    function shiftFor(index) {
        if (dragFrom < 0 || index === dragFrom)
            return 0
        if (dragFrom < dragTo && index > dragFrom && index <= dragTo)
            return -rowHeight
        if (dragTo < dragFrom && index >= dragTo && index < dragFrom)
            return rowHeight
        return 0
    }
    function beginDrag(index, y, anchorY, slotY, meta) {
        pointerY = y
        dragAnchorY = anchorY
        dragSlotY = slotY
        dragStart = y + contentY
        dragTitle = meta ? meta.title : ""
        dragSubtitle = meta ? meta.subtitle : ""
        dragThumbnail = meta ? meta.thumbnail : ""
        dragCurrent = meta ? meta.current : false
        dragProtected = meta ? meta.protectedMedia : false
        dragPending = meta ? meta.pending : false
        dragFrom = index
    }
    function moveDrag(y) {
        pointerY = y
    }
    // Drops the row where it is (or puts it back): the rows return to their places at once, as the queue moves.
    function endDrag(drop) {
        const from = dragFrom, to = dragTo
        dragFrom = -1
        if (drop && from >= 0 && to >= 0 && to !== from)
            Player.moveQueueItem(from, to)
    }
    onActiveChanged: {
        if (!active) {
            endDrag(false)
            pendingCenter = false
        } else if (pendingCenter) {
            Qt.callLater(flushCenter)
        }
    }
    Timer {  // scrolls while the dragged row is held near an edge
        interval: 16
        repeat: true
        running: list.dragFrom >= 0
        onTriggered: {
            const edge = list.rowHeight * 0.75
            const speed = list.rowHeight * 0.25
            let step = 0
            if (list.pointerY < edge)
                step = -speed * (1 - Math.max(0, list.pointerY) / edge)
            else if (list.pointerY > list.height - edge)
                step = speed * (1 - Math.max(0, list.height - list.pointerY) / edge)
            if (step !== 0)
                list.contentY = Math.max(list.originY,
                                         Math.min(list.originY + list.contentHeight - list.height, list.contentY + step))
        }
    }

    function centerOnCurrent() {
        if (!active || !Player.queue || count <= 0)
            return
        const idx = Math.max(0, Math.min(count - 1, Player.queue.currentIndex))
        positionViewAtIndex(idx, ListView.Center)
    }
    function scheduleCenterOnCurrent() {
        pendingCenter = true
        Qt.callLater(flushCenter)
    }
    function flushCenter() {
        if (!pendingCenter || !active || !visible || !Player.queue || count <= 0 || height <= 0)
            return
        pendingCenter = false
        forceLayout()
        centerOnCurrent()
    }
    function showCurrent() {
        if (active && Player.queue && count > 0)
            positionViewAtIndex(Math.max(0, Math.min(count - 1, Player.queue.currentIndex)), ListView.Contain)
    }

    clip: true
    reuseItems: true
    boundsBehavior: Flickable.StopAtBounds
    SmoothScroll.enabled: true
    SmoothScroll.scale: Theme.scale
    SmoothScroll.animated: Theme.motion.fast > 0
    // Dragging with the mouse moves rows; the wheel and the scroll bar scroll.
    interactive: dragFrom < 0
    // The dragged row's MouseArea stays alive however far the list scrolls under it (released, it would drop the
    // drag); its visual is drawn by dragProxy below so ListView culling never hides it when its original slot scrolls
    // out of view.
    cacheBuffer: Math.ceil(rowHeight * 6 + dragSpan)
    model: active ? Player.queue : null
    ScrollBar.vertical: ScrollBar {}
    onVisibleChanged: if (visible && pendingCenter) Qt.callLater(flushCenter)
    onHeightChanged: if (height > 0 && pendingCenter) Qt.callLater(flushCenter)
    onCountChanged: {
        if (dragFrom >= 0)
            endDrag(false)
        if (pendingCenter && count > 0)
            Qt.callLater(flushCenter)
        else if (shownCount === 0)
            showCurrent()
        shownCount = count
    }
    Connections {
        target: list.model
        // After the view has rebuilt its rows.
        function onModelReset() {
            if (list.dragFrom >= 0)
                list.endDrag(false)
            Qt.callLater(list.showCurrent)
        }
    }

    delegate: Item {
        id: row
        required property int index
        required property string title
        required property string subtitle
        required property string thumbnail
        required property var duration
        required property bool current
        required property bool protectedMedia
        required property bool pending
        required property string permalink
        required property var artistId
        required property var trackId

        width: ListView.view ? ListView.view.width : 0
        implicitHeight: list.rowHeight
        // While dragged, dragProxy renders the lifted track above the viewport so ListView culling never hides it.
        opacity: dragged ? 0 : 1
        Accessible.role: Accessible.ListItem
        Accessible.name: pending ? qsTr("Loading") : qsTr("%1, %2").arg(title, subtitle)

        readonly property bool dragged: list.dragFrom === index
        readonly property bool canLike: !row.pending && (row.trackId < 0 || (Account.signedIn && row.trackId > 0))
        readonly property bool liked: canLike && Catalog.likedRevision >= 0 && Catalog.isLiked(row.trackId)
        // Making room for the dragged row: animated while it moves, back in place at once when it is dropped
        // (the queue moves in the same moment, so nothing visibly jumps).
        readonly property real targetShift: list.shiftFor(index)
        property real shift: 0
        Component.onCompleted: shift = targetShift
        onTargetShiftChanged: {
            if (list.dragFrom < 0) {
                shiftAnimation.stop()
                shift = 0
            } else {
                shiftAnimation.to = targetShift
                shiftAnimation.restart()
            }
        }
        ListView.onReused: {
            shiftAnimation.stop()
            shift = targetShift
        }
        NumberAnimation {
            id: shiftAnimation
            target: row
            property: "shift"
            duration: Theme.motion.fast
            easing.type: Theme.motion.easingStandard
        }
        transform: Translate { y: row.shift }

        // Concentric with the cover, which sits Theme.space.sm inside the row.
        readonly property real rowRadius: Math.min(height / 2, Theme.radius.sm + Theme.space.sm)
        StateLayer {
            radius: row.rowRadius
            hovered: area.containsMouse || queueLikeButton.hovered || remove.hovered
            pressed: area.pressed && !row.dragged
        }
        Rectangle {
            anchors.fill: parent
            radius: row.rowRadius
            visible: row.current
            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.16)
        }
        MouseArea {
            id: area
            property real pressY: 0
            property bool dragging: false
            property bool moved: false  // the press became a drag: its release is no click
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            preventStealing: true  // a drag moves the row; the list must not take it to scroll
            cursorShape: dragging ? Qt.ClosedHandCursor : Qt.ArrowCursor
            onPressed: mouse => {
                pressY = mouse.y
                moved = false
            }
            onPositionChanged: mouse => {
                if (!pressed || !(pressedButtons & Qt.LeftButton))
                    return
                const y = mapToItem(list, mouse.x, mouse.y).y
                if (!dragging && list.count > 1 && Math.abs(mouse.y - pressY) >= Application.styleHints.startDragDistance) {
                    dragging = true
                    moved = true
                    list.beginDrag(row.index, mapToItem(list, mouse.x, pressY).y, pressY, row.y, {
                        title: row.title,
                        subtitle: row.subtitle,
                        thumbnail: row.thumbnail,
                        current: row.current,
                        protectedMedia: row.protectedMedia,
                        pending: row.pending
                    })
                }
                if (dragging) {
                    if (list.dragFrom !== row.index) {
                        dragging = false
                        return
                    }
                    list.moveDrag(y)
                }
            }
            onReleased: {
                if (dragging) {
                    dragging = false
                    if (list.dragFrom === row.index)
                        list.endDrag(true)
                }
            }
            onCanceled: {
                if (dragging) {
                    dragging = false
                    if (list.dragFrom === row.index)
                        list.endDrag(false)
                }
            }
            onClicked: mouse => {
                if (moved)
                    return
                if (mouse.button === Qt.RightButton)
                    Window.window.showQueueMenu(row.index, row.permalink, row.artistId, row.trackId, row,
                                                Qt.point(mouse.x, mouse.y))
                else
                    Player.playQueueItem(row.index)
            }
        }
        CoverArt {
            id: art
            anchors.left: parent.left
            anchors.leftMargin: Theme.space.sm
            anchors.verticalCenter: parent.verticalCenter
            width: row.height - Theme.space.sm * 2
            height: width
            source: row.thumbnail
        }
        Column {
            anchors.left: art.right
            anchors.leftMargin: Theme.space.md
            anchors.right: queueLikeButton.visible ? queueLikeButton.left : trailing.left
            anchors.rightMargin: Theme.space.sm
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.space.xxs
            Text {
                width: parent.width
                text: row.pending ? qsTr("Loading…") : row.title
                font: row.current ? Theme.font.bodyStrong : Theme.font.body
                color: row.current ? Theme.colors.accent : Theme.colors.textPrimary
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
            Text {
                width: parent.width
                text: row.protectedMedia ? qsTr("%1 · Protected").arg(row.subtitle) : row.subtitle
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
        }
        IconButton {
            id: queueLikeButton
            objectName: "queueLikeButton"
            anchors.right: trailing.left
            anchors.rightMargin: Theme.space.xxs
            anchors.verticalCenter: parent.verticalCenter
            width: Theme.space.controlHeightSmall
            height: width
            visible: row.canLike && (row.liked || area.containsMouse || hovered || activeFocus || remove.hovered)
                     && list.dragFrom < 0
            material: "flat"
            iconName: row.liked ? "heart-filled" : "heart"
            iconSize: Theme.space.iconSizeSmall
            checked: row.liked
            glowScale: 0.75
            text: row.liked ? qsTr("Remove from likes") : qsTr("Like")
            onClicked: Catalog.toggleLike(row.trackId)
        }
        Item {
            id: trailing
            anchors.right: parent.right
            anchors.rightMargin: Theme.space.xs
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(time.implicitWidth, remove.width + (grip.visible ? grip.width + Theme.space.xxs : 0))
            height: remove.height
            Icon {  // the row can be dragged
                id: grip
                anchors.right: remove.left
                anchors.rightMargin: Theme.space.xxs
                anchors.verticalCenter: parent.verticalCenter
                visible: list.count > 1 && (area.containsMouse || row.dragged) && !remove.hovered
                name: "grip-vertical"
                size: Theme.space.iconSizeSmall
                color: Theme.targetColors.iconSecondary
            }
            Text {
                id: time
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                visible: !area.containsMouse && !remove.hovered && !row.dragged && row.duration > 0
                text: Format.revision >= 0 ? Format.duration(row.duration) : ""
                font: Theme.font.numeric
                color: Theme.colors.textTertiary
            }
            IconButton {
                id: remove
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                width: Theme.space.controlHeightSmall
                height: width
                material: "flat"
                iconName: "x"
                iconSize: Theme.space.iconSizeSmall
                visible: (area.containsMouse || hovered || activeFocus) && list.dragFrom < 0
                text: qsTr("Remove from queue")
                onClicked: Player.removeQueueItem(row.index)
            }
        }
    }

    // Floating visual of the dragged row, parented to the ListView itself (outside contentItem) so Qt's ListView
    // delegate culling never hides it once its original layout slot scrolls out of the viewport.
    Item {
        id: dragProxy
        objectName: "dragProxy"
        visible: list.dragFrom >= 0
        z: 2
        x: 0
        y: Math.max(0, Math.min(Math.max(0, list.height - height), list.pointerY - list.dragAnchorY))
        width: list.width
        height: list.rowHeight

        readonly property real rowRadius: Math.min(height / 2, Theme.radius.sm + Theme.space.sm)

        Rectangle {
            anchors.fill: parent
            radius: dragProxy.rowRadius
            color: Theme.colors.solidOverlay
            border.width: Theme.space.hairline
            border.color: Theme.colors.edge
        }
        StateLayer {
            radius: dragProxy.rowRadius
            hovered: true
            pressed: false
        }
        Rectangle {
            anchors.fill: parent
            radius: dragProxy.rowRadius
            visible: list.dragCurrent
            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.16)
        }
        CoverArt {
            id: proxyArt
            anchors.left: parent.left
            anchors.leftMargin: Theme.space.sm
            anchors.verticalCenter: parent.verticalCenter
            width: dragProxy.height - Theme.space.sm * 2
            height: width
            source: dragProxy.visible ? list.dragThumbnail : ""
        }
        Column {
            anchors.left: proxyArt.right
            anchors.leftMargin: Theme.space.md
            anchors.right: proxyGrip.left
            anchors.rightMargin: Theme.space.sm
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.space.xxs
            Text {
                width: parent.width
                text: list.dragPending ? qsTr("Loading…") : list.dragTitle
                font: list.dragCurrent ? Theme.font.bodyStrong : Theme.font.body
                color: list.dragCurrent ? Theme.colors.accent : Theme.colors.textPrimary
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
            Text {
                width: parent.width
                text: list.dragProtected ? qsTr("%1 · Protected").arg(list.dragSubtitle) : list.dragSubtitle
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
        }
        Icon {
            id: proxyGrip
            anchors.right: parent.right
            anchors.rightMargin: Theme.space.xs + Theme.space.controlHeightSmall + Theme.space.xxs
            anchors.verticalCenter: parent.verticalCenter
            name: "grip-vertical"
            size: Theme.space.iconSizeSmall
            color: Theme.targetColors.iconSecondary
        }
    }
}
