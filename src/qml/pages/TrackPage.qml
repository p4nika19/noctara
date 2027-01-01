import QtQuick
import QtQuick.Window
import Noctara
import "../components"

// A track: artwork, title and artist, counts, tags and description, its waveform, then related tracks, the
// playlists it is in and its comments.
Item {
    id: root

    required property TrackDetail detail
    property string tab: "related"
    property real topInset: 0
    property real topOverhang: 0
    readonly property real headerSideBleed: 140 * Theme.scale
    readonly property bool current: detail !== null && Player.hasTrack && Player.trackId === String(detail.trackId)
    readonly property bool liked: detail !== null && Catalog.likedRevision >= 0 && Catalog.isLiked(detail.trackId)

    function loadTab() {
        if (!detail)
            return
        if (tab === "playlists")
            detail.loadPlaylists()
        else if (tab === "comments")
            detail.loadComments()
    }
    onTabChanged: loadTab()
    // The page is kept when one track replaces another (Main.qml's detail Loader); the tab stays.
    onDetailChanged: loadTab()
    Component.onCompleted: {
        Catalog.ensure("likes")
        loadTab()
    }

    function play() {
        if (!root.detail)
            return
        if (root.current)
            Player.playPause()
        else
            Player.playCollection(root.detail.self, 0, root.detail.title)
    }

    Component {
        id: header
        Item {
            width: ListView.view ? ListView.view.width
                   : (GridView.view ? GridView.view.width : (parent ? parent.width : 0))
            height: column.height + Theme.space.xl
            Column {
                id: column
                width: parent.width
                spacing: Theme.space.lg

                Row {
                    width: parent.width
                    spacing: Theme.space.xl
                    Item {
                        id: coverBox
                        objectName: "trackCoverBox"
                        width: Math.min(220 * Theme.scale, parent.width * 0.3)
                        height: width
                        Shadow {
                            anchors.fill: parent
                            z: -1
                            radius: cover.cornerRadius
                            blur: 60 * Theme.scale
                            offsetY: 20 * Theme.scale
                            spread: -8 * Theme.scale
                            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                           Theme.glass.glowCover && !Theme.glass.flat ? Theme.glass.glow * 0.9 : 0)
                        }
                        CoverArt {
                            id: cover
                            anchors.fill: parent
                            radius: Theme.radius.lg
                            source: root.detail ? root.detail.artwork : ""
                        }
                    }
                    Column {
                        width: parent.width - coverBox.width - parent.spacing
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.space.sm
                        Row {
                            spacing: Theme.space.sm
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("Track")
                                font: Theme.font.eyebrow
                                color: Theme.colors.textTertiary
                            }
                            Tag {
                                anchors.verticalCenter: parent.verticalCenter
                                visible: root.detail !== null && root.detail.isPrivate
                                text: qsTr("Private")
                            }
                            Tag {
                                anchors.verticalCenter: parent.verticalCenter
                                visible: root.detail !== null && root.detail.preview && !root.detail.protectedMedia
                                text: qsTr("Preview")
                                tooltip: qsTr("Only a 30-second preview is available to your account.")
                            }
                        }
                        SelectableText {
                            objectName: "trackTitleText"
                            width: parent.width
                            text: root.detail ? root.detail.title : ""
                            font: Theme.font.headline
                            color: Theme.colors.textPrimary
                            maxLines: 3
                            accessibleRole: Accessible.Heading
                        }
                        SelectableText {
                            objectName: "trackArtistText"
                            width: parent.width
                            text: root.detail ? root.detail.artist : ""
                            font: Theme.font.bodyStrong
                            color: Theme.colors.textSecondary
                            clickable: root.detail !== null && root.detail.artistId > 0
                            maxLines: 1
                            extraContextActions: root.detail && root.detail.artistId > 0
                                ? [{ text: qsTr("Go to artist"), icon: "user",
                                     run: () => Window.window.openUser(root.detail.artistId) }]
                                : []
                            onActivated: if (root.detail && root.detail.artistId > 0) Window.window.openUser(root.detail.artistId)
                        }
                        Text {
                            width: parent.width
                            text: Format.revision < 0 || !root.detail ? "" : [
                                root.detail.genre,
                                root.detail.album.length > 0 ? qsTr("from %1").arg(root.detail.album) : "",
                                root.detail.released && !isNaN(root.detail.released) ? Format.date(root.detail.released) : "",
                                root.detail.duration > 0 ? Format.duration(root.detail.duration) : ""
                            ].filter(s => s.length > 0).join(" · ")
                            font: Theme.font.caption
                            color: Theme.colors.textTertiary
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                        }
                        Text {
                            width: parent.width
                            visible: text.length > 0
                            // Small counts with their plural forms, large ones compact ("26.5K plays").
                            text: Format.revision < 0 || !root.detail ? "" : [
                                root.detail.plays === undefined ? ""
                                : root.detail.plays < 1000 ? qsTr("%n play(s)", "", root.detail.plays)
                                : qsTr("%1 plays").arg(Format.count(root.detail.plays)),
                                root.detail.likes === undefined ? ""
                                : root.detail.likes < 1000 ? qsTr("%n like(s)", "", root.detail.likes)
                                : qsTr("%1 likes").arg(Format.count(root.detail.likes)),
                                root.detail.reposts === undefined ? ""
                                : root.detail.reposts < 1000 ? qsTr("%n repost(s)", "", root.detail.reposts)
                                : qsTr("%1 reposts").arg(Format.count(root.detail.reposts)),
                                root.detail.comments === undefined ? ""
                                : root.detail.comments < 1000 ? qsTr("%n comment(s)", "", root.detail.comments)
                                : qsTr("%1 comments").arg(Format.count(root.detail.comments))
                            ].filter(s => s.length > 0).join(" · ")
                            font: Theme.font.caption
                            color: Theme.colors.textTertiary
                            elide: Text.ElideRight
                        }
                        Row {
                            spacing: Theme.space.sm
                            topPadding: Theme.space.sm
                            Button {
                                variant: "primary"
                                iconName: root.current && Player.playing ? "pause" : "play"
                                text: root.current && Player.playing ? qsTr("Pause") : qsTr("Play")
                                enabled: root.detail !== null && root.detail.self.count > 0
                                onClicked: root.play()
                            }
                            IconButton {
                                iconName: root.liked ? "heart-filled" : "heart"
                                checked: root.liked
                                glowScale: 0.75
                                text: root.liked ? qsTr("Remove from likes") : qsTr("Like")
                                enabled: Account.signedIn && root.detail !== null && root.detail.self.count > 0
                                onClicked: if (root.detail) Catalog.toggleLike(root.detail.trackId)
                            }
                            IconButton {
                                id: addButton
                                iconName: "plus"
                                text: qsTr("Add to playlist…")
                                enabled: Account.signedIn && root.detail !== null && root.detail.self.count > 0
                                onClicked: if (root.detail) Window.window.showPlaylistMenu(root.detail.trackId,
                                                                                          addButton.mapToItem(null, 0, addButton.height))
                            }
                            IconButton {
                                iconName: "list-start"
                                text: qsTr("Play next")
                                enabled: root.detail !== null && root.detail.self.count > 0
                                onClicked: if (root.detail) Player.enqueueCollection(root.detail.self, 0, true)
                            }
                            IconButton {
                                iconName: "list-plus"
                                text: qsTr("Add to queue")
                                enabled: root.detail !== null && root.detail.self.count > 0
                                onClicked: if (root.detail) Player.enqueueCollection(root.detail.self, 0, false)
                            }
                            IconButton {
                                iconName: "external-link"
                                text: qsTr("Open on SoundCloud")
                                enabled: root.detail !== null && root.detail.permalink.length > 0
                                onClicked: if (root.detail) App.openLink(root.detail.permalink)
                            }
                            IconButton {
                                iconName: "copy"
                                text: qsTr("Copy link")
                                enabled: root.detail !== null && root.detail.permalink.length > 0
                                onClicked: if (root.detail) Window.window.copyLink(root.detail.permalink)
                            }
                        }
                    }
                }

                // The track could not be loaded (offline, removed, private).
                Row {
                    visible: root.detail !== null && root.detail.errorCode >= 0 && root.detail.title.length === 0
                    spacing: Theme.space.md
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: Format.revision < 0 || !root.detail ? "" : Format.error(root.detail.errorCode)
                        font: Theme.font.body
                        color: Theme.colors.textSecondary
                    }
                    Button {
                        text: qsTr("Try again")
                        onClicked: if (root.detail) root.detail.reload()
                    }
                }

                WaveformView {
                    readonly property bool liveTrack: root.current && root.visible
                        && (!root.Window.window || root.Window.window.windowPresented !== false)
                    width: parent.width
                    visible: root.detail !== null && root.detail.waveform.length > 0
                    implicitHeight: 56 * Theme.scale
                    samples: root.detail ? root.detail.waveform : []
                    progress: liveTrack && Player.duration > 0 ? Math.min(1, Player.position / Player.duration) : 0
                    storedRanges: liveTrack ? Player.cachedRanges : []
                    duration: root.detail ? root.detail.duration : 0
                    barWidth: 3 * Theme.scale
                    // Seeks in the playing track; another track starts from the beginning.
                    onSeekRequested: fraction => {
                        if (root.current)
                            Player.seek(fraction * Player.duration)
                        else
                            root.play()
                    }
                }

                Flow {
                    width: parent.width
                    visible: root.detail !== null && root.detail.tags.length > 0
                    spacing: Theme.space.sm
                    Repeater {
                        model: root.detail ? root.detail.tags : []
                        delegate: Tag {
                            required property string modelData
                            text: "#" + modelData
                        }
                    }
                }

                SelectableText {
                    id: description
                    objectName: "trackDescriptionText"
                    property bool expanded: false
                    width: parent.width
                    visible: root.detail !== null && root.detail.description.length > 0
                    text: root.detail ? root.detail.description : ""
                    font: Theme.font.body
                    color: Theme.colors.textSecondary
                    maxLines: expanded ? 0 : 4
                }
                Text {
                    visible: description.visible && (description.truncated || description.expanded)
                    text: description.expanded ? qsTr("Show less") : qsTr("Show more")
                    font: Theme.font.label
                    color: moreArea.containsMouse ? Theme.colors.accent : Theme.colors.textTertiary
                    MouseArea {
                        id: moreArea
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: description.expanded = !description.expanded
                    }
                }

                SegmentedControl {
                    currentId: root.tab
                    model: [{ id: "related", label: qsTr("Related tracks") },
                            { id: "playlists", label: qsTr("In playlists") },
                            { id: "comments", label: qsTr("Comments") }]
                    onActivated: id => root.tab = id
                }
            }
        }
    }

    CollectionView {
        id: collectionView
        anchors.fill: parent
        visible: root.tab !== "comments"
        topInset: root.topInset
        topOverhang: root.topOverhang
        model: root.detail ? (root.tab === "playlists" ? root.detail.playlists : root.detail.related) : null
        mode: root.tab === "playlists" ? "grid" : "list"
        context: root.detail ? root.detail.title : ""
        emptyText: root.tab === "playlists" ? qsTr("Not in any public playlist.") : qsTr("No related tracks.")
        header: root.tab !== "comments" ? header : null
    }

    Component {
        id: commentsHeaderSpacer
        Item {
            width: ListView.view ? ListView.view.width : 0
            height: commentsHeaderLoader.height
        }
    }

    ListView {
        id: comments
        // Runs on under the player bar and up to the top edge, like the CollectionView beside it.
        readonly property real overhang: Window.window && Window.window.contentOverhang !== undefined
                                         ? Window.window.contentOverhang : 0
        anchors.fill: parent
        anchors.topMargin: -root.topOverhang
        anchors.bottomMargin: -overhang
        topMargin: root.topOverhang + root.topInset
        bottomMargin: overhang
        visible: root.tab === "comments"
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        SmoothScroll.enabled: true
        SmoothScroll.scale: Theme.scale
        SmoothScroll.animated: Theme.motion.fast > 0
        // Bound by tab, not by visibility, like CollectionView.
        model: root.tab === "comments" && root.detail ? root.detail.commentList : null
        header: root.tab === "comments" ? commentsHeaderSpacer : null
        spacing: Theme.space.md
        property bool atStart: true
        property bool repositioning: false
        property real lastHeaderExtent: 0
        property real lastOriginY: 0
        property real lastTopMargin: 0
        property int lastCount: 0
        readonly property real headerExtent: headerItem ? headerItem.height : 0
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
        ScrollBar.vertical: ScrollBar { startInset: root.topOverhang; endInset: comments.overhang }
        delegate: Item {
            id: comment
            required property string body
            required property string user
            required property var userId
            required property string avatar
            required property var at
            required property var position
            width: ListView.view ? ListView.view.width : 0
            height: Math.max(avatarArt.height, text.implicitHeight)
            Accessible.role: Accessible.ListItem
            Accessible.name: user + ": " + body
            CoverArt {
                id: avatarArt
                width: 36 * Theme.scale
                height: width
                shape: "circle"
                source: comment.avatar
            }
            Column {
                id: text
                anchors.left: avatarArt.right
                anchors.leftMargin: Theme.space.md
                anchors.right: parent.right
                spacing: Theme.space.xxs
                Row {
                    spacing: Theme.space.sm
                    Text {
                        text: comment.user
                        font: Theme.font.bodyStrong
                        color: userArea.containsMouse ? Theme.colors.accent : Theme.colors.textPrimary
                        textFormat: Text.PlainText
                        MouseArea {
                            id: userArea
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: if (comment.userId > 0) Window.window.openUser(comment.userId)
                        }
                    }
                    Text {
                        // At a moment of the track: a click goes there in the playing track.
                        visible: comment.position >= 0
                        text: Format.revision < 0 ? "" : qsTr("at %1").arg(Format.duration(comment.position))
                        font: Theme.font.caption
                        color: atArea.containsMouse && root.current ? Theme.colors.accent : Theme.colors.textTertiary
                        MouseArea {
                            id: atArea
                            anchors.fill: parent
                            hoverEnabled: true
                            enabled: root.current
                            cursorShape: Qt.PointingHandCursor
                            onClicked: Player.seek(comment.position)
                        }
                    }
                    Text {
                        visible: comment.at && !isNaN(comment.at)
                        text: Format.revision < 0 || !visible ? "" : Format.relativeTime(comment.at)
                        font: Theme.font.caption
                        color: Theme.colors.textTertiary
                    }
                }
                Text {
                    width: parent.width
                    text: comment.body
                    font: Theme.font.body
                    color: Theme.colors.textSecondary
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                }
            }
        }
        footer: Item {
            width: comments.width
            height: Theme.space.xxl * 2
            Text {
                anchors.centerIn: parent
                text: !root.detail ? "" : root.detail.commentList.loading ? qsTr("Loading comments…")
                      : root.detail.commentList.errorCode >= 0
                        ? (Format.revision < 0 ? "" : Format.error(root.detail.commentList.errorCode))
                      : root.detail.commentList.count === 0 ? qsTr("No comments yet.") : ""
                font: Theme.font.body
                color: Theme.colors.textTertiary
            }
        }
    }

    Item {
        id: commentsHeaderClip
        objectName: "commentsHeaderClip"
        anchors.fill: parent
        anchors.topMargin: -root.topOverhang
        anchors.bottomMargin: -comments.overhang
        anchors.leftMargin: -root.headerSideBleed
        anchors.rightMargin: -root.headerSideBleed
        clip: true
        visible: root.tab === "comments"

        Loader {
            id: commentsHeaderLoader
            x: root.headerSideBleed
            width: root.width
            y: comments.headerItem ? comments.headerItem.y - comments.contentY
                                   : -(comments.contentY - comments.originY)
            sourceComponent: root.tab === "comments" ? header : null
        }
    }
}
