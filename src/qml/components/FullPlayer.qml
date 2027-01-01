import QtQuick
import QtQuick.Dialogs
import QtQuick.Window
import Noctara

// The full-screen player: the current track large over its own artwork backdrop, with transport, the waveform,
// volume and (when the window is wide enough) the queue beside it. Opening flies the cover from the player bar
// into place (shared element); F11 or the corner button also puts the window itself into full screen.
// Escape, the close button or the shortcut leave it.
FocusScope {
    id: root

    property bool open: false
    // Where the player bar shows the cover, in window coordinates (the flight starts and ends there).
    property rect sourceRect: Qt.rect(0, 0, 0, 0)
    signal closeRequested()

    function downloadArtwork() {
        artworkDialog.artworkUrl = Player.artworkUrl
        artworkDialog.open()
    }

    FileDialog {
        id: artworkDialog
        property string artworkUrl
        title: qsTr("Save artwork")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "jpg"
        nameFilters: [qsTr("Images (*.png *.jpg *.jpeg)")]
        onAccepted: App.saveArtwork(artworkUrl, selectedFile)
    }

    readonly property bool wide: width > 1100 * Theme.scale
    readonly property bool showQueue: Layout.fullPlayerQueue && wide
    readonly property real artSide: {
        const room = Math.min(height - Theme.space.xxxl * 2 - 300 * Theme.scale,
                              (showQueue ? width * 0.42 : width * 0.5))
        return Math.max(160 * Theme.scale, room * (Layout.fullPlayerArt === "large" ? 1 : 0.75))
    }
    readonly property bool presented: root.visible && (!root.Window.window || root.Window.window.windowPresented !== false)
    readonly property real progress: root.presented && Player.duration > 0 ? Math.min(1, Player.position / Player.duration) : 0
    readonly property real currentTrackId: Player.hasTrack ? Number(Player.trackId) : 0
    readonly property bool canLike: Player.hasTrack && (currentTrackId < 0 || (Account.signedIn && currentTrackId > 0))
    readonly property bool liked: canLike && Catalog.likedRevision >= 0 && Catalog.isLiked(currentTrackId)
    // 0 closed … 1 open; drives the scrim, the content fade and the cover flight.
    property real shown: open ? 1 : 0
    Behavior on shown { NumberAnimation { duration: Theme.motion.slow; easing.type: Theme.motion.easingEmphasized } }

    visible: shown > 0
    focus: open
    Keys.onEscapePressed: root.closeRequested()
    Accessible.role: Accessible.Dialog
    Accessible.name: qsTr("Now playing")

    // The cover art, heavily blurred, over the window's backdrop (pre-blurred on the CPU, so it works without a
    // GPU too) and a scrim that keeps the text readable.
    Rectangle {
        anchors.fill: parent
        color: Theme.colors.backdrop
        opacity: root.shown
    }
    Image {
        anchors.fill: parent
        source: root.visible && Artwork.hasArtwork ? "image://artwork/" + (Theme.dark ? "dark" : "light") + "/" + Artwork.revision : ""
        fillMode: Image.PreserveAspectCrop
        asynchronous: true
        cache: false
        opacity: root.shown
    }
    Rectangle {
        anchors.fill: parent
        opacity: root.shown
        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.rgba(Theme.colors.scrim.r, Theme.colors.scrim.g, Theme.colors.scrim.b, 0.05) }
            GradientStop { position: 0.6; color: Qt.rgba(Theme.colors.scrim.r, Theme.colors.scrim.g, Theme.colors.scrim.b, 0.3) }
            GradientStop { position: 1.0; color: Qt.rgba(Theme.colors.scrim.r, Theme.colors.scrim.g, Theme.colors.scrim.b, 0.65) }
        }
    }
    MouseArea {  // swallow clicks so nothing underneath reacts; right-click opens the player menu
        id: backdropArea
        objectName: "fullPlayerBackdropArea"
        anchors.fill: parent
        enabled: root.open
        acceptedButtons: Qt.AllButtons
        onClicked: mouse => {
            if (mouse.button === Qt.RightButton)
                Window.window.showPlayerMenu(backdropArea, Qt.point(mouse.x, mouse.y))
        }
        onWheel: wheel => Player.volume = Math.max(0, Math.min(1, Player.volume + wheel.angleDelta.y / 1200))
    }

    // Top bar.
    Row {
        id: topBar
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Theme.space.xl
        spacing: Theme.space.sm
        opacity: root.shown
        IconButton {
            id: fullCastButton
            visible: Cast.enabled
            iconName: "cast"
            checked: Cast.connected || fullCastPopup.visible
            text: Cast.connected ? qsTr("Casting to %1").arg(Cast.deviceName) : qsTr("Cast to device")
            onClicked: {
                if (fullCastPopup.visible) {
                    fullCastPopup.close()
                } else {
                    fullCastPopup.openNear(fullCastButton, true)
                }
            }
        }
        IconButton {
            visible: !root.wide || !Layout.fullPlayerQueue
            iconName: "list-music"
            checked: Window.window && Window.window.queuePanel
            text: qsTr("Queue")
            onClicked: Window.window.queuePanel = !Window.window.queuePanel
        }
        IconButton {
            iconName: Window.window && Window.window.visibility === Window.FullScreen ? "minimize-2" : "maximize-2"
            text: Window.window && Window.window.visibility === Window.FullScreen ? qsTr("Leave full screen")
                                                                                   : qsTr("Full screen")
            onClicked: Window.window.toggleFullScreen()
        }
        IconButton {
            iconName: "chevron-down"
            text: qsTr("Close the player")
            onClicked: root.closeRequested()
        }
    }
    CastPopup {
        id: fullCastPopup
    }
    Text {
        anchors.left: parent.left
        anchors.verticalCenter: topBar.verticalCenter
        anchors.leftMargin: Theme.space.xl
        opacity: root.shown
        text: Player.context.length > 0 ? qsTr("Playing from %1").arg(Player.context) : qsTr("Now playing")
        font: Theme.font.eyebrow
        color: Theme.colors.textTertiary
        textFormat: Text.PlainText
        elide: Text.ElideRight
        width: Math.max(0, parent.width - topBar.width - Theme.space.xl * 3)
    }

    Item {
        id: stage
        anchors.top: topBar.bottom
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: queuePanel.visible ? queuePanel.left : parent.right
        anchors.margins: Theme.space.xl

        Column {
            id: main
            anchors.centerIn: parent
            width: Math.min(parent.width, Math.max(root.artSide, 520 * Theme.scale))
            spacing: Theme.space.lg

            // Placeholder where the cover lands; the flying cover is drawn above everything.
            Item {
                id: artSlot
                anchors.horizontalCenter: parent.horizontalCenter
                width: root.artSide
                height: width
                Shadow {
                    anchors.fill: parent
                    z: -1
                    radius: flyer.cornerRadius
                    blur: 120 * Theme.scale
                    offsetY: 30 * Theme.scale
                    spread: -10 * Theme.scale
                    opacity: root.shown
                    color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                   Theme.glass.glowCover && !Theme.glass.flat ? Theme.glass.glow * 1.2 : 0.15)
                }
            }

            Column {
                width: parent.width
                spacing: Theme.space.xs
                opacity: root.shown
                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: Player.title
                    font: Theme.font.headline
                    color: titleArea.clickable && titleArea.containsMouse ? Theme.colors.accent : Theme.colors.textPrimary
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    MouseArea {
                        id: titleArea
                        objectName: "fullPlayerTitleArea"
                        readonly property bool clickable: Player.hasTrack && Number(Player.trackId) > 0
                        anchors.centerIn: parent
                        width: Math.min(parent.width, parent.contentWidth)
                        height: parent.height
                        enabled: Player.hasTrack
                        hoverEnabled: true
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        cursorShape: clickable ? Qt.PointingHandCursor : Qt.ArrowCursor
                        onClicked: mouse => {
                            if (mouse.button === Qt.RightButton) {
                                Window.window.showPlayerMenu(titleArea, Qt.point(mouse.x, mouse.y))
                            } else if (clickable) {
                                root.closeRequested()
                                Window.window.openTrack(Number(Player.trackId))
                            }
                        }
                    }
                }
                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: Player.errorCode >= 0 ? Format.error(Player.errorCode) : Player.artist
                    font: Theme.font.subtitle
                    color: Player.errorCode >= 0 ? Theme.colors.warning
                                                 : (artistArea.clickable && artistArea.containsMouse ? Theme.colors.accent : Theme.colors.textSecondary)
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    MouseArea {
                        id: artistArea
                        objectName: "fullPlayerArtistArea"
                        readonly property bool clickable: Player.hasTrack && Player.errorCode < 0 && Player.artistId > 0
                        anchors.centerIn: parent
                        width: Math.min(parent.width, parent.contentWidth)
                        height: parent.height
                        enabled: Player.hasTrack
                        hoverEnabled: true
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        cursorShape: clickable ? Qt.PointingHandCursor : Qt.ArrowCursor
                        onClicked: mouse => {
                            if (mouse.button === Qt.RightButton) {
                                Window.window.showPlayerMenu(artistArea, Qt.point(mouse.x, mouse.y))
                            } else if (clickable) {
                                root.closeRequested()
                                Window.window.openUser(Player.artistId)
                            }
                        }
                    }
                }
            }

            Item {
                width: parent.width
                height: Math.max(waveform.implicitHeight, Theme.font.numeric.pixelSize * 1.6)
                opacity: root.shown
                // Both times reserve the same width, so the scrubber stays centred under the controls (and does not
                // shift when the elapsed time gains a digit).
                readonly property real timeWidth: Math.max(elapsed.implicitWidth, total.implicitWidth)
                Text {
                    id: elapsed
                    width: parent.timeWidth
                    horizontalAlignment: Text.AlignRight
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    text: root.presented && Format.revision >= 0
                          ? Format.duration(waveform.dragging
                                            ? waveform.shownProgress * Player.duration
                                            : (Player.positionSeconds !== undefined ? Player.positionSeconds * 1000 : Player.position))
                          : ""
                    font: Theme.font.numeric
                    color: Theme.colors.textSecondary
                }
                WaveformView {
                    id: waveform
                    objectName: "scrubber"
                    anchors.left: elapsed.right
                    anchors.right: total.left
                    anchors.margins: Theme.space.md
                    anchors.verticalCenter: parent.verticalCenter
                    implicitHeight: (Layout.fullPlayerWaveform ? 56 : 18) * Theme.scale
                    samples: root.presented && Layout.fullPlayerWaveform ? Player.waveform : []
                    progress: root.progress
                    storedRanges: root.presented ? Player.cachedRanges : []
                    duration: Player.duration
                    barWidth: (Layout.fullPlayerWaveform ? 3 : 1) * Theme.scale
                    onSeekRequested: fraction => Player.seek(fraction * Player.duration)
                    onMenuRequested: (fraction, point) => Window.window.showWaveformMenu(fraction, waveform, point)
                }
                Text {
                    id: total
                    width: parent.timeWidth
                    horizontalAlignment: Text.AlignLeft
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    text: Format.revision >= 0 ? Format.duration(Player.duration) : ""
                    font: Theme.font.numeric
                    color: Theme.colors.textTertiary
                }
            }

            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: Theme.space.md
                opacity: root.shown
                IconButton {
                    anchors.verticalCenter: parent.verticalCenter
                    iconName: "shuffle"
                    checked: Player.shuffle
                    text: Player.shuffle ? qsTr("Shuffle: on") : qsTr("Shuffle: off")
                    onClicked: Player.toggleShuffle()
                }
                IconButton {
                    anchors.verticalCenter: parent.verticalCenter
                    iconName: "skip-back"
                    iconSize: Theme.space.iconSizeLarge
                    implicitWidth: Theme.space.controlHeight * 1.3
                    implicitHeight: implicitWidth
                    text: qsTr("Previous")
                    onClicked: Player.previous()
                }
                IconButton {
                    objectName: "playButton"
                    anchors.verticalCenter: parent.verticalCenter
                    material: "primary"
                    iconName: Player.playing ? "pause" : "play"
                    iconSize: Theme.space.iconSizeLarge
                    implicitWidth: Theme.space.controlHeight * 1.8
                    implicitHeight: implicitWidth
                    text: Player.playing ? qsTr("Pause") : qsTr("Play")
                    onClicked: Player.playPause()
                }
                IconButton {
                    anchors.verticalCenter: parent.verticalCenter
                    iconName: "skip-forward"
                    iconSize: Theme.space.iconSizeLarge
                    implicitWidth: Theme.space.controlHeight * 1.3
                    implicitHeight: implicitWidth
                    enabled: Player.canGoNext
                    text: qsTr("Next")
                    onClicked: Player.next()
                }
                IconButton {
                    anchors.verticalCenter: parent.verticalCenter
                    iconName: Player.repeat === "one" ? "repeat-1" : "repeat"
                    checked: Player.repeat !== "off"
                    text: Player.repeat === "one" ? qsTr("Repeat: this track")
                          : (Player.repeat === "all" ? qsTr("Repeat: all") : qsTr("Repeat: off"))
                    onClicked: Player.cycleRepeat()
                }
            }
            // The volume track sits on the play button's axis; the mute button hangs to its left (centring the two
            // as one group put the track half a button off-centre).
            Item {
                width: parent.width
                height: Math.max(muteButton.height, volumeSlider.height)
                opacity: root.shown
                IconButton {  // declared first: Tab goes mute → slider
                    id: muteButton
                    anchors.right: volumeSlider.left
                    anchors.rightMargin: Theme.space.sm
                    anchors.verticalCenter: parent.verticalCenter
                    material: "flat"
                    iconSize: Theme.space.iconSizeSmall
                    iconName: Player.muted || Player.volume === 0 ? "volume-x" : (Player.volume < 0.5 ? "volume-1" : "volume-2")
                    text: Player.muted ? qsTr("Unmute") : qsTr("Mute")
                    onClicked: Player.toggleMute()
                }
                Slider {
                    id: volumeSlider
                    objectName: "volumeSlider"
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.verticalCenter: parent.verticalCenter
                    // Narrower in a very narrow player, so the mute button stays inside the column.
                    width: Math.min(180 * Theme.scale, parent.width - 2 * (muteButton.width + Theme.space.sm))
                    from: 0
                    to: 1
                    value: Player.muted ? 0 : Player.volume
                    Accessible.name: qsTr("Volume")
                    onMoved: Player.volume = value
                }
                IconButton {
                    id: fullLikeButton
                    objectName: "fullPlayerLikeButton"
                    anchors.left: volumeSlider.right
                    anchors.leftMargin: Theme.space.sm
                    anchors.verticalCenter: parent.verticalCenter
                    visible: root.canLike
                    material: "flat"
                    iconSize: Theme.space.iconSizeSmall
                    iconName: root.liked ? "heart-filled" : "heart"
                    checked: root.liked
                    glowScale: 0.75
                    text: root.liked ? qsTr("Remove from likes") : qsTr("Like")
                    onClicked: Catalog.toggleLike(root.currentTrackId)
                }
            }
        }
    }

    GlassPanel {
        id: queuePanel
        objectName: "fullPlayerQueue"
        visible: root.showQueue
        anchors.right: parent.right
        anchors.top: topBar.bottom
        anchors.bottom: parent.bottom
        anchors.margins: Theme.space.xl
        width: Math.min(380 * Theme.scale, parent.width * 0.3)
        level: 1
        radius: Theme.radius.lg
        opacity: root.shown
        MouseArea {  // swallow clicks and wheel inside the queue panel so they never reach the full-player backdrop
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onWheel: wheel => wheel.accepted = true
        }
        Text {
            id: queueTitle
            x: Math.max(Theme.space.lg, queuePanel.cornerInset)
            y: Math.max(Theme.space.lg, queuePanel.cornerInset)
            text: qsTr("Up next")
            font: Theme.font.title
            color: Theme.colors.textPrimary
        }
        QueueList {
            anchors.top: queueTitle.bottom
            anchors.topMargin: Theme.space.md
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: Math.max(Theme.space.sm, queuePanel.cornerInset)
            active: root.open && root.showQueue
            onActiveChanged: if (active) scheduleCenterOnCurrent()
            Component.onCompleted: if (active) scheduleCenterOnCurrent()
        }
    }

    // The flying cover: from the player bar into its slot while opening, and back while closing. It keeps the
    // slot's size and radius and is scaled instead: a size or radius that changed every frame would ask the image
    // provider for a new decode each time and show the skeleton for the whole flight.
    CoverArt {
        id: flyer
        objectName: "flyingCover"
        // Re-evaluated whenever anything that moves the slot changes (mapToItem alone does not track that).
        readonly property point slot: {
            void (artSlot.width + main.x + main.y + main.height + stage.x + stage.y + stage.width + stage.height)
            return artSlot.mapToItem(root, 0, 0)
        }
        // sourceRect in this item's coordinates: the player sits below the custom title bar, if there is one.
        readonly property point start: {
            void (root.x + root.y)
            return root.mapFromItem(null, root.sourceRect.x, root.sourceRect.y)
        }
        x: start.x + (slot.x - start.x) * root.shown
        y: start.y + (slot.y - start.y) * root.shown
        width: artSlot.width
        height: width
        transformOrigin: Item.TopLeft
        scale: (root.sourceRect.width + (artSlot.width - root.sourceRect.width) * root.shown) / Math.max(1, artSlot.width)
        radius: Theme.radius.lg
        source: Player.artworkUrl
        Accessible.ignored: true
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.RightButton
            onClicked: mouse => Window.window.showPlayerMenu(flyer, Qt.point(mouse.x, mouse.y), true)
        }
    }
}
