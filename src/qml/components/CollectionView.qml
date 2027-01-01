import QtQuick
import QtQuick.Window
import Noctara

// A CollectionModel as a list of rows or a grid of cards, with its states: first page loading (skeletons),
// nothing there, failed (with a retry) and offline (saved results). Activating a track plays it with the list's
// other tracks as the queue; playlists and people open their pages; right-click opens the context menu. `header`
// scrolls with the content (detail pages put their header there).
Item {
    id: root

    property CollectionModel model
    property string mode: "list"  // "list" | "grid"
    property string context       // what the tracks play from (queue, MPRIS)
    property string emptyText
    property Component header: null
    // The list runs on under the floating player bar down to the window's edge, so rows scroll away behind the bar's
    // own rounded shape instead of being cut off above it; the last rows can still scroll clear of it. Off for a list
    // inside a panel (search results).
    property bool underPlayer: true
    // Extra space at the top of the scrolling content (e.g. to clear a floating Back button at rest) and how far
    // the viewport extends upward past this item's top edge so scrolled content and cover glows reach the top edge.
    property real topInset: 0
    property real topOverhang: 0
    readonly property real overhang: underPlayer && Window.window && Window.window.contentOverhang !== undefined
                                     ? Window.window.contentOverhang : 0
    // Full-page lists leave Theme.space.lg below PageHeader; bleeding upward by Theme.space.md when there is no
    // detail topOverhang keeps the top row's hovered card scale and like-button glow from clipping at y = 0.
    readonly property real effectiveTopOverhang: topOverhang > 0 ? topOverhang : (underPlayer ? Theme.space.md : 0)
    // Horizontal bleed for list/grid clips (like-button halos, hovered cards) and header clips (cover/panel glows)
    // so soft effects fade naturally instead of slicing vertically at the content edges. Off inside panels.
    readonly property real sideBleed: underPlayer ? 48 * Theme.scale : 0
    readonly property real headerSideBleed: underPlayer ? 140 * Theme.scale : 0
    readonly property bool firstLoad: model !== null && model.loading && model.count === 0
    readonly property bool failed: model !== null && !model.loading && model.count === 0 && model.errorCode >= 0
    readonly property Item view: mode === "grid" ? grid : list
    // Card width for the "card size" setting; the grid fits as many per row as the width allows.
    readonly property real cardWidth: (Layout.cardSize === "small" ? 140 : Layout.cardSize === "large" ? 220 : 176)
                                      * Theme.scale
    readonly property int columns: Math.max(1, Math.floor((width + Theme.space.lg) / (cardWidth + Theme.space.lg)))

    function scrollToStart() {
        view.scrollToStart()
    }
    function activate(index, kind, itemId) {
        if (kind === "track")
            Player.playCollection(root.model, index, root.context)
        else if (kind === "playlist")
            Window.window.openPlaylist(itemId)
        else if (kind === "user")
            Window.window.openUser(itemId)
    }
    function menu(index, item, point) {
        Window.window.showCollectionMenu(root.model, index, root.context, item, point)
    }

    Component {
        id: headerSpacer
        Item {
            width: ListView.view ? ListView.view.width : (GridView.view ? GridView.view.width : 0)
            height: headerLoader.height
        }
    }

    Item {
        id: listClip
        objectName: "collectionListClip"
        anchors.fill: parent
        anchors.topMargin: -root.effectiveTopOverhang
        anchors.bottomMargin: -root.overhang
        anchors.leftMargin: -root.sideBleed
        anchors.rightMargin: -root.sideBleed
        clip: true
        visible: root.mode === "list"

        ListView {
            id: list
            x: root.sideBleed
            width: root.width
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            topMargin: root.effectiveTopOverhang + root.topInset
            bottomMargin: root.overhang
            clip: false
            reuseItems: true
            cacheBuffer: Theme.space.rowHeight * 10
            boundsBehavior: Flickable.StopAtBounds
            SmoothScroll.enabled: true
            SmoothScroll.scale: Theme.scale
            SmoothScroll.animated: Theme.motion.fast > 0
            // Bound by mode, not by visibility: dropping the model of a hidden page cancels delegates mid-creation.
            model: root.mode === "list" ? root.model : null
            header: root.mode === "list" && root.header !== null ? headerSpacer : null
            // A header that grows once its data arrives (or items arriving on first load) must not push a view
            // that sits at its start down, nor ignore topMargin (positionViewAtBeginning() alone lands at
            // originY rather than originY - topMargin when a headerItem is present).
            property bool atStart: true
            property bool repositioning: false
            property real lastHeaderExtent: 0
            property real lastOriginY: 0
            property real lastTopMargin: 0
            property int lastCount: 0
            readonly property real headerExtent: headerItem ? headerItem.height : 0
            function scrollToStart() {
                atStart = true
                keepAtStart()
            }
            function keepAtStart() {
                lastHeaderExtent = headerExtent
                lastOriginY = originY
                lastTopMargin = topMargin
                lastCount = count
                if (!atStart || repositioning)
                    return
                repositioning = true
                positionViewAtBeginning()
                const startY = originY - topMargin
                if (Math.abs(contentY - startY) > 0.5)
                    contentY = startY
                lastOriginY = originY
                repositioning = false
            }
            onContentYChanged: {
                if (!repositioning && headerExtent === lastHeaderExtent && originY === lastOriginY
                    && topMargin === lastTopMargin && count === lastCount)
                    atStart = atYBeginning
            }
            onHeaderExtentChanged: keepAtStart()
            onOriginYChanged: keepAtStart()
            onTopMarginChanged: keepAtStart()
            onCountChanged: keepAtStart()
            onModelChanged: keepAtStart()
            Component.onCompleted: keepAtStart()
            ScrollBar.vertical: ScrollBar { startInset: root.effectiveTopOverhang; endInset: root.overhang }
            delegate: Item {
                id: rowWrap
                required property int index
                required property string kind
                required property var itemId
                required property var ownerId
                required property string permalink
                required property var likes
                required property var reposts
                required property string title
                required property string subtitle
                required property string thumbnail
                required property var duration
                required property var plays
                required property var followers
                required property var trackCount
                required property string repostedBy
                required property bool protectedMedia
                required property bool preview
                required property bool verified
                required property bool album
                required property bool pending
                required property bool localOnly
                required property bool hasLocalSource
                required property bool canAttachSource
                width: ListView.view ? ListView.view.width : 0
                height: rowItem.implicitHeight
                CatalogRow {
                    id: rowItem
                    width: parent.width
                    index: rowWrap.index
                    kind: rowWrap.kind
                    itemId: rowWrap.itemId
                    ownerId: rowWrap.ownerId
                    permalink: rowWrap.permalink
                    likes: rowWrap.likes
                    reposts: rowWrap.reposts
                    title: rowWrap.title
                    subtitle: rowWrap.subtitle
                    thumbnail: rowWrap.thumbnail
                    duration: rowWrap.duration
                    plays: rowWrap.plays
                    followers: rowWrap.followers
                    trackCount: rowWrap.trackCount
                    repostedBy: rowWrap.repostedBy
                    protectedMedia: rowWrap.protectedMedia
                    preview: rowWrap.preview
                    verified: rowWrap.verified
                    album: rowWrap.album
                    pending: rowWrap.pending
                    localOnly: rowWrap.localOnly
                    hasLocalSource: rowWrap.hasLocalSource
                    canAttachSource: rowWrap.canAttachSource
                    canLike: rowWrap.kind === "track" && (rowWrap.localOnly || (Account.signedIn && rowWrap.itemId > 0))
                    liked: canLike && Catalog.likedRevision >= 0 && Catalog.isLiked(rowWrap.itemId)
                    onActivated: root.activate(rowWrap.index, rowWrap.kind, rowWrap.itemId)
                    onPlayNextRequested: Player.enqueueCollection(root.model, rowWrap.index, true)
                    onLikeRequested: Catalog.toggleLike(rowWrap.itemId)
                    onMenuRequested: point => root.menu(rowWrap.index, rowItem, point)
                }
            }
            footer: Column {
                width: list.width
                visible: root.model !== null && root.model.loading
                height: visible ? implicitHeight : 0
                Repeater {
                    model: root.firstLoad ? 8 : 2
                    delegate: SkeletonRow { width: list.width }
                }
            }
        }
    }

    Item {
        id: gridClip
        objectName: "collectionGridClip"
        anchors.fill: parent
        anchors.topMargin: -root.effectiveTopOverhang
        anchors.bottomMargin: -root.overhang
        anchors.leftMargin: -root.sideBleed
        anchors.rightMargin: -root.sideBleed
        clip: true
        visible: root.mode === "grid"

        GridView {
            id: grid
            x: root.sideBleed
            width: root.width
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            topMargin: root.effectiveTopOverhang + root.topInset
            bottomMargin: root.overhang
            clip: false
            reuseItems: true
            boundsBehavior: Flickable.StopAtBounds
            SmoothScroll.enabled: true
            SmoothScroll.scale: Theme.scale
            SmoothScroll.animated: Theme.motion.fast > 0
            model: root.mode === "grid" ? root.model : null
            header: root.mode === "grid" && root.header !== null ? headerSpacer : null
            property bool atStart: true
            property bool repositioning: false
            property real lastHeaderExtent: 0
            property real lastOriginY: 0
            property real lastTopMargin: 0
            property int lastCount: 0
            readonly property real headerExtent: headerItem ? headerItem.height : 0
            function scrollToStart() {
                atStart = true
                keepAtStart()
            }
            function keepAtStart() {
                lastHeaderExtent = headerExtent
                lastOriginY = originY
                lastTopMargin = topMargin
                lastCount = count
                if (!atStart || repositioning)
                    return
                repositioning = true
                positionViewAtBeginning()
                const startY = originY - topMargin
                if (Math.abs(contentY - startY) > 0.5)
                    contentY = startY
                lastOriginY = originY
                repositioning = false
            }
            onContentYChanged: {
                if (!repositioning && headerExtent === lastHeaderExtent && originY === lastOriginY
                    && topMargin === lastTopMargin && count === lastCount)
                    atStart = atYBeginning
            }
            onHeaderExtentChanged: keepAtStart()
            onOriginYChanged: keepAtStart()
            onTopMarginChanged: keepAtStart()
            onCountChanged: keepAtStart()
            onModelChanged: keepAtStart()
            Component.onCompleted: keepAtStart()
            cellWidth: Math.floor(width / root.columns)
            cellHeight: cellWidth - Theme.space.lg + Theme.font.bodyStrong.pixelSize * 1.4
                        + Theme.font.caption.pixelSize * 1.4 + Theme.space.xl
            cacheBuffer: cellHeight * 2
            ScrollBar.vertical: ScrollBar { startInset: root.effectiveTopOverhang; endInset: root.overhang }
            delegate: Item {
                id: cell
                required property int index
                required property string kind
                required property var itemId
                required property var ownerId
                required property string permalink
                required property string title
                required property string subtitle
                required property string artwork
                required property bool protectedMedia
                required property bool album
                required property bool pending
                required property bool localOnly
                required property bool hasLocalSource
                required property bool canAttachSource
                width: GridView.view ? GridView.view.cellWidth : 0
                height: GridView.view ? GridView.view.cellHeight : 0
                Card {
                    x: 0
                    width: cell.width - Theme.space.lg
                    index: cell.index
                    kind: cell.kind
                    itemId: cell.itemId
                    ownerId: cell.ownerId
                    permalink: cell.permalink
                    title: cell.title
                    subtitle: cell.subtitle
                    artwork: cell.artwork
                    protectedMedia: cell.protectedMedia
                    album: cell.album
                    pending: cell.pending
                    localOnly: cell.localOnly
                    hasLocalSource: cell.hasLocalSource
                    canAttachSource: cell.canAttachSource
                    canLike: cell.kind === "track" && (cell.localOnly || (Account.signedIn && cell.itemId > 0))
                    liked: canLike && Catalog.likedRevision >= 0 && Catalog.isLiked(cell.itemId)
                    onActivated: root.activate(cell.index, cell.kind, cell.itemId)
                    onPlayRequested: {
                        if (cell.kind === "playlist")
                            Player.playCollection(root.model, cell.index, "")
                        else
                            root.activate(cell.index, cell.kind, cell.itemId)
                    }
                    onLikeRequested: Catalog.toggleLike(cell.itemId)
                    onMenuRequested: point => root.menu(cell.index, this, point)
                }
            }
            footer: Item {
                width: grid.width
                height: root.model !== null && root.model.loading && !root.firstLoad ? Theme.space.xxl : 0
            }
        }
    }

    // Rendered outside ListView/GridView's FocusScope so model switches and row removals during in-list
    // filtering cannot steal activeFocus from controls in the header (such as FilterField). Extended
    // horizontally by `headerSideBleed` so cover/panel glows never clip against the list's left/right edges.
    Item {
        id: headerClip
        objectName: "collectionHeaderClip"
        anchors.fill: parent
        anchors.topMargin: -root.effectiveTopOverhang
        anchors.bottomMargin: -root.overhang
        anchors.leftMargin: -root.headerSideBleed
        anchors.rightMargin: -root.headerSideBleed
        clip: true
        visible: root.header !== null

        Loader {
            id: headerLoader
            x: root.headerSideBleed
            width: root.width
            y: root.view.headerItem ? root.view.headerItem.y - root.view.contentY
                                    : -(root.view.contentY - root.view.originY)
            sourceComponent: root.header
        }
    }

    // First page on its way in grid mode (the list shows skeleton rows in its footer).
    Flow {
        anchors.fill: parent
        anchors.topMargin: root.topInset + (root.header ? (root.view.headerItem ? root.view.headerItem.height : Theme.space.xxxl * 3) : 0)
        visible: root.mode === "grid" && root.firstLoad
        spacing: Theme.space.lg
        Repeater {
            model: 8
            delegate: Column {
                spacing: Theme.space.sm
                Skeleton {
                    width: root.cardWidth
                    height: width
                    radius: Theme.coverShape === "circle" ? width / 2 : (Theme.coverShape === "square" ? 0 : Theme.radius.md)
                    loading: true
                }
                Skeleton { width: root.cardWidth * 0.75; height: 12 * Theme.scale; radius: height / 2; loading: true }
            }
        }
    }

    // Nothing there, or the first page failed.
    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        y: root.header
           ? root.topInset + (root.view.headerItem ? root.view.headerItem.height + Theme.space.xl : Theme.space.xl)
           : parent.height / 2 - height / 2
        width: Math.min(parent.width - Theme.space.xl * 2, 420 * Theme.scale)
        spacing: Theme.space.md
        visible: root.model !== null && !root.model.loading && root.model.count === 0
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: root.failed ? Format.error(root.model.errorCode) : root.emptyText
            font: Theme.font.body
            color: Theme.colors.textSecondary
            wrapMode: Text.Wrap
        }
        Button {
            anchors.horizontalCenter: parent.horizontalCenter
            visible: root.failed
            iconName: "refresh-cw"
            text: qsTr("Try again")
            onClicked: root.model.reload()
        }
    }

    Text {
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        anchors.margins: Theme.space.sm
        visible: root.model !== null && root.model.stale
        text: qsTr("Offline: showing saved results")
        font: Theme.font.caption
        color: Theme.colors.textTertiary
    }

    component SkeletonRow: Item {
        height: Theme.space.rowHeight
        Skeleton {
            id: art
            x: Theme.space.sm
            anchors.verticalCenter: parent.verticalCenter
            width: parent.height - Theme.space.sm * 2
            height: width
            radius: Theme.coverShape === "circle" ? width / 2 : (Theme.coverShape === "square" ? 0 : Theme.radius.sm)
            loading: true
        }
        Column {
            anchors.left: art.right
            anchors.leftMargin: Theme.space.md
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.space.sm
            Skeleton { width: 200 * Theme.scale; height: 11 * Theme.scale; radius: height / 2; loading: true }
            Skeleton { width: 120 * Theme.scale; height: 9 * Theme.scale; radius: height / 2; loading: true }
        }
    }
}
