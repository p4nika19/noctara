import QtQuick
import QtQuick.Window
import Noctara
import "components"
import "pages"
import "settings"

Window {
    id: window

    property string page: "home"
    property string settingsCategory: "general"
    property bool appearancePanel: false
    property bool queuePanel: false
    property bool fullPlayer: false
    property bool cheatSheet: false
    // Shows the player bar without a track (smoke tests and screenshots).
    property bool playerPreview: false
    readonly property bool playerShown: Player.hasTrack || playerPreview
    // False while minimized or hidden in the tray: pauses invisible timers, shimmers and palette crossfades.
    readonly property bool windowPresented: visible && visibility !== Window.Minimized
    // True once the opaque full-screen player completely covers the main scene underneath.
    readonly property bool fullPlayerCovered: fullPlayerView.shown >= 1
    readonly property bool fullPlayerNeedsGlass: window.queuePanel || window.appearancePanel
                                                 || fullPlayerView.showQueue || window.cheatSheet
    // Coalesces Backdrop's 12 Hz drift with HomePage's active 30 Hz wave timer so both share one redraw cadence.
    property bool discoveryWaveTicking: false
    property int discoveryWaveClockMs: 0
    // Playlist and user pages opened on top of the current page: [{kind, id}]. Back returns through them.
    property var details: []
    readonly property var detail: details.length > 0 ? details[details.length - 1] : null
    // The shared blurred backdrop sampled by every GlassPanel (null when no blur style is in use).
    readonly property Item backdropTexture: blur.item ? blur.item.output : null

    readonly property var pageInfo: ({
        home: { id: "home", icon: "house", label: qsTr("Home") },
        search: { id: "search", icon: "search", label: qsTr("Search") },
        library: { id: "library", icon: "library", label: qsTr("Library") },
        likes: { id: "likes", icon: "heart", label: qsTr("Likes") },
        history: { id: "history", icon: "clock", label: qsTr("History") },
        charts: { id: "charts", icon: "trending-up", label: qsTr("Charts") },
        profile: { id: "profile", icon: "user", label: qsTr("Profile") },
        downloads: { id: "downloads", icon: "download", label: qsTr("Downloaded") }
    })
    readonly property var destinations: Layout.navItems.map(id => pageInfo[id]).filter(p => p !== undefined)
    // A locked keyring that the user refused to unlock at startup: the accent badge on the Settings entry points
    // there (Accounts and Network explain and offer the unlock).
    readonly property var footer: [{
        id: "settings",
        icon: "settings",
        label: qsTr("Settings"),
        badge: Account.keyringLocked
    }]

    // Where the navigation sits and whether it takes room (auto-hide floats over the content).
    readonly property string railSide: Layout.navPosition
    readonly property bool railAutoHide: Layout.navMode === "auto_hide"
    readonly property bool railRevealed: !railAutoHide || railHover.hovered || edgeHover.hovered
    readonly property bool playerOnTop: Layout.playerPosition === "top"
    readonly property real gap: Theme.space.lg
    // Content edges after the navigation (when it takes room).
    readonly property real leftInset: railSide === "left" && !railAutoHide ? rail.width + gap * 2 : gap
    readonly property real rightInset: railSide === "right" && !railAutoHide ? rail.width + gap * 2 : gap
    readonly property real bottomInset: railSide === "bottom" && !railAutoHide ? rail.height + gap * 2 : gap
    readonly property real topInset: (titleBar.visible ? titleBar.height : 0) + gap
    // How far page lists run on below the pages, under the floating player bar at the bottom: down to the window's
    // edge (or the navigation there), so rows scroll away behind the bar's own shape rather than being cut off
    // above it. The bar is opaque glass and drawn above them.
    readonly property real contentOverhang: playerShown && !playerOnTop ? player.height + gap * 2 : 0
    // How far a floating-Back detail page runs upward past `pages.y` to the top edge (or under the top player bar),
    // so scrolled content and cover glows are never clipped mid-air beneath the Back button.
    readonly property real detailTopOverhang: playerShown && playerOnTop ? player.height + gap * 2 : gap

    width: 1280
    height: 820
    minimumWidth: 880
    minimumHeight: 600
    visible: false  // shown from C++ once the graphics configuration (GPU timestamps) is set
    color: Theme.colors.backdrop
    title: qsTr("Noctara")
    flags: Layout.customDecorations ? (Qt.Window | Qt.FramelessWindowHint) : Qt.Window

    function syncPresentation() {
        if (Player.uiVisible !== undefined)
            Player.uiVisible = windowPresented
        if (Theme.animationsPaused !== undefined)
            Theme.animationsPaused = !windowPresented
        if (Artwork.uiVisible !== undefined)
            Artwork.uiVisible = windowPresented
    }

    onWindowPresentedChanged: syncPresentation()
    onPageChanged: details = []
    Component.onCompleted: {
        syncPresentation()
        if (Account.signedIn)
            Catalog.ensure("likes")
    }
    Connections {
        target: Account
        function onChanged() { if (Account.signedIn) Catalog.ensure("likes") }
    }

    // --- Navigation ------------------------------------------------------------------------------

    // Opening the detail already on top only closes the full player: a duplicate entry would make Back look dead.
    function openDetail(kind, id) {
        if (!detail || detail.kind !== kind || detail.id !== id)
            details = details.concat([{ kind: kind, id: id }])
        fullPlayer = false
    }
    function openPlaylist(id) { openDetail("playlist", id) }
    function openUser(id) { openDetail("user", id) }
    function openTrack(id) { if (id > 0) openDetail("track", id) }
    // A discovery card on Home opens its full list in the same Back stack as playlist and track pages.
    function openDiscovery(kind) { openDetail("discovery", kind) }
    function openDiscoveryPlaylist(kind, model) { discoveryPlaylistDialog.openFor(kind, model) }
    function openAddLocalTrack() { localTrackDialog.openAdd() }
    function openAttachLocalSource(trackId, title, artist, artwork) {
        localTrackDialog.openAttach(trackId, title, artist, artwork)
    }
    function openVisualizerPermissionDialog() { visualizerPermissionDialog.open() }
    function openEditLocalTrack(trackId) { localTrackDialog.openEdit(trackId) }
    function openReplaceLocalAudio(trackId) { localTrackDialog.openReplace(trackId) }
    function showDiscoveryMenu(kind, model, context, item, point) {
        const separator = { separator: true }
        const hasTracks = model && model.count > 0
        const actions = [
            { text: qsTr("Play"), icon: "play", enabled: hasTracks, run: () => Player.playCollection(model, 0, context) },
            { text: qsTr("Shuffle"), icon: "shuffle", enabled: hasTracks, run: () => Player.shufflePlay(model, context) },
            { text: qsTr("Add to queue"), icon: "list-plus", enabled: hasTracks, run: () => Player.enqueueEntireCollection(model, false, false, context) },
            { text: qsTr("Play next"), icon: "list-start", enabled: hasTracks, run: () => Player.enqueueEntireCollection(model, true, false, context) },
            { text: qsTr("Shuffle and play next"), icon: "shuffle", enabled: hasTracks, run: () => Player.enqueueEntireCollection(model, true, true, context) },
            separator,
            { text: qsTr("Add to playlist"), icon: "plus", enabled: hasTracks && Account.signedIn, run: () => openDiscoveryPlaylist(kind, model) }
        ]
        contextMenu.show(actions, item, point)
    }
    // Leaves the innermost overlay: the full player, a panel, then the detail pages.
    function goBack() {
        if (cheatSheet)
            cheatSheet = false
        else if (fullPlayer)
            closeFullPlayer()
        else if (appearancePanel)
            appearancePanel = false
        else if (queuePanel)
            queuePanel = false
        else if (details.length > 0)
            details = details.slice(0, -1)
    }
    // The queue drawer; the full player shows its own queue when it is wide enough, and the drawer stays shut then.
    function toggleQueue() {
        if (fullPlayer && fullPlayerView.showQueue)
            queuePanel = false
        else
            queuePanel = !queuePanel
    }
    onFullPlayerChanged: {
        if (fullPlayer) {
            if (fullPlayerView.showQueue)
                queuePanel = false
        } else {
            const cover = player.coverItem.mapToItem(null, 0, 0)
            fullPlayerView.sourceRect = Qt.rect(cover.x, cover.y, player.coverItem.width, player.coverItem.height)
            if (window.visibility === Window.FullScreen)
                window.visibility = Window.Windowed
        }
    }
    function toggleFullScreen() {
        window.visibility = window.visibility === Window.FullScreen ? Window.Windowed : Window.FullScreen
    }
    function openFullPlayer() {
        if (!Player.hasTrack)
            return
        const cover = player.coverItem.mapToItem(null, 0, 0)
        fullPlayerView.sourceRect = Qt.rect(cover.x, cover.y, player.coverItem.width, player.coverItem.height)
        fullPlayer = true
    }
    function closeFullPlayer() { fullPlayer = false }

    // --- Context menus ---------------------------------------------------------------------------

    function copyLink(url) {
        App.copyText(url)
        App.showToast("info", qsTr("Link copied."), "", "")
    }
    // SoundCloud links start at a time with "#t=m:ss".
    function linkAt(url, ms) {
        const seconds = Math.floor(ms / 1000)
        return url + "#t=" + Math.floor(seconds / 60) + ":" + String(seconds % 60).padStart(2, "0")
    }
    function linkActions(permalink) {
        return [
            { text: qsTr("Open on SoundCloud"), icon: "external-link", enabled: permalink.length > 0,
              run: () => App.openLink(permalink) },
            { text: qsTr("Copy link"), icon: "copy", enabled: permalink.length > 0, run: () => copyLink(permalink) }
        ]
    }
    // Like / remove from likes, open the track's page and add it to a playlist: shared by the track menus.
    function isCurrentPlaylistOwn() {
        if (!detail || detail.kind !== "playlist") return false
        const pl = Catalog.playlist(detail.id)
        return pl && pl.ownerId === Account.userId
    }
    function trackActions(trackId) {
        if (Account.signedIn)
            Catalog.ensure("likes")
        const isLocal = trackId < 0
        const liked = Catalog.likedRevision >= 0 && Catalog.isLiked(trackId)
        let acts = []
        if (!isLocal) {
            acts.push({ text: qsTr("Open track page"), icon: "info", enabled: trackId > 0, run: () => openTrack(trackId) })
        }
        acts.push({
            text: liked ? qsTr("Remove from likes") : qsTr("Like"),
            icon: "heart",
            checked: liked,
            enabled: isLocal || (Account.signedIn && trackId > 0),
            run: () => Catalog.toggleLike(trackId)
        })
        acts.push({
            text: qsTr("Add to playlist…"),
            icon: "plus",
            enabled: Account.signedIn && trackId !== 0,
            run: () => showPlaylistMenu(trackId, contextMenu.origin)
        })
        if (isCurrentPlaylistOwn()) {
            const playlistId = detail.id
            acts.push({
                text: qsTr("Remove from playlist"),
                icon: "x",
                danger: true,
                enabled: Account.signedIn && trackId !== 0,
                run: () => Catalog.removeFromPlaylist(playlistId, trackId)
            })
        }
        return acts
    }
    property real currentPlaylistMenuTrackId: 0
    Connections {
        target: Catalog
        function onTrackPlaylistsChanged(trackId) {
            if (playlistMenu.opened && window.currentPlaylistMenuTrackId === trackId) {
                showPlaylistMenu(trackId, playlistMenu.origin)
            }
        }
    }
    // The account's playlists for a track, as a menu at `where` (window coordinates; a long list scrolls).
    function showPlaylistMenu(trackId, where) {
        currentPlaylistMenuTrackId = trackId
        Catalog.loadTrackPlaylists(trackId)
        const own = Catalog.ownPlaylists(trackId)
        let actions = own.map(p => {
            const already = p.alreadyIn === true
            return {
                text: p.title,
                icon: "list-music",
                badge: already ? qsTr("Added") : "",
                dimmed: already,
                enabled: !already,
                run: () => Catalog.addToPlaylist(p.id, trackId)
            }
        })
        if (actions.length === 0)
            actions = [{ text: Catalog.library.loading ? qsTr("Loading your playlists…") : qsTr("No playlists yet"),
                         enabled: false }]
        actions.push({ separator: true })
        actions.push({ text: qsTr("New playlist…"), icon: "plus", run: () => newPlaylist.ask(trackId) })
        playlistMenu.showAt(actions, where)
    }
    // A row or card of a list; `item` carries the row's data (kind, itemId, ownerId, permalink…). The data is read
    // now: the menu does not block the list, so the delegate can be reused for another row before an entry is picked.
    function showCollectionMenu(model, index, context, item, point) {
        const separator = { separator: true }
        const itemId = item.itemId, ownerId = item.ownerId, permalink = item.permalink
        let actions = []
        if (item.kind === "track") {
            const localOnly = item.localOnly === true || itemId < 0
            const hasLocal = item.hasLocalSource === true
            const canAttach = item.canAttachSource === true
            const rowTitle = item.title || ""
            const rowArtist = item.subtitle || ""
            const rowArt = item.thumbnail || item.artwork || ""

            actions = [
                { text: qsTr("Play"), icon: "play", run: () => Player.playCollection(model, index, context) },
                { text: qsTr("Play next"), icon: "list-start", run: () => Player.enqueueCollection(model, index, true) },
                { text: qsTr("Add to queue"), icon: "list-plus", run: () => Player.enqueueCollection(model, index, false) },
                separator
            ].concat(trackActions(itemId))

            if (localOnly) {
                actions = actions.concat([
                    separator,
                    { text: qsTr("Edit track details…"), icon: "sliders-horizontal", run: () => openEditLocalTrack(itemId) },
                    { text: qsTr("Replace audio…"), icon: "download", run: () => openReplaceLocalAudio(itemId) },
                    { text: qsTr("Delete custom track"), icon: "x", danger: true, run: () => LocalTracks.remove(itemId) }
                ])
            } else {
                if (hasLocal) {
                    actions = actions.concat([
                        separator,
                        { text: qsTr("Replace alternative source…"), icon: "download",
                          run: () => openAttachLocalSource(itemId, rowTitle, rowArtist, rowArt) },
                        { text: qsTr("Remove alternative source"), icon: "x", danger: true,
                          run: () => LocalTracks.remove(itemId) }
                    ])
                } else if (canAttach) {
                    actions = actions.concat([
                        separator,
                        { text: qsTr("Add alternative source…"), icon: "download",
                          run: () => openAttachLocalSource(itemId, rowTitle, rowArtist, rowArt) }
                    ])
                }
                actions = actions.concat([
                    separator,
                    { text: qsTr("Go to artist"), icon: "user", enabled: ownerId > 0, run: () => openUser(ownerId) },
                    separator
                ]).concat(linkActions(permalink))
                // The Downloaded page (or a search in it) lists stored cache copies, which can go.
                if (page === "downloads" && detail === null && !hasLocal)
                    actions = actions.concat([separator, { text: qsTr("Remove the download"), icon: "x", danger: true,
                                                           run: () => Downloads.remove(itemId) }])
            }
        } else if (item.kind === "playlist") {
            actions = [
                { text: qsTr("Open"), icon: "list-music", run: () => openPlaylist(itemId) },
                { text: qsTr("Play"), icon: "play", run: () => Player.playCollection(model, index, "") },
                { text: qsTr("Play next"), icon: "list-start", run: () => Player.enqueueCollection(model, index, true) },
                { text: qsTr("Add to queue"), icon: "list-plus", run: () => Player.enqueueCollection(model, index, false) },
                separator,
                { text: qsTr("Go to owner"), icon: "user", enabled: ownerId > 0, run: () => openUser(ownerId) },
                separator
            ].concat(linkActions(permalink))
        } else {
            actions = [
                { text: qsTr("Open profile"), icon: "user", run: () => openUser(itemId) },
                separator
            ].concat(linkActions(permalink))
        }
        contextMenu.show(actions, item, point)
    }
    function showQueueMenu(index, permalink, artistId, trackId, item, point) {
        const current = Player.queue.currentIndex
        const separator = { separator: true }
        const queueActions = [
            { text: qsTr("Play"), icon: "play", run: () => Player.playQueueItem(index) },
            { text: qsTr("Play next"), icon: "list-start", enabled: index !== current && index !== current + 1,
              run: () => Player.moveQueueItem(index, index > current ? current + 1 : current) },
            { text: qsTr("Remove from queue"), icon: "x", danger: true, run: () => Player.removeQueueItem(index) },
            separator
        ]
        const artistActions = [
            separator,
            { text: qsTr("Go to artist"), icon: "user", enabled: artistId > 0, run: () => openUser(artistId) },
            separator
        ]
        const clearActions = [
            separator,
            { text: qsTr("Clear upcoming tracks"), icon: "list-x", enabled: Player.queue.count > current + 1,
              run: () => Player.clearUpcoming() }
        ]
        contextMenu.show(queueActions.concat(trackActions(trackId), artistActions, linkActions(permalink), clearActions),
                         item, point)
    }
    function showPlayerMenu(item, point, artwork = false) {
        const has = Player.hasTrack
        const trackId = has ? Number(Player.trackId) : 0
        const localOnly = has && trackId < 0
        const hasLocal = has && !localOnly && Player.hasLocalSource === true
        const canAttach = has && !localOnly && Player.canAttachSource === true
        const separator = { separator: true }
        const artworkActions = artwork ? [
            { text: qsTr("Download artwork…"), icon: "download", enabled: Player.artworkUrl.length > 0,
              run: () => fullPlayerView.downloadArtwork() },
            { text: qsTr("Copy artwork"), icon: "copy", enabled: Player.artworkUrl.length > 0,
              run: () => App.copyArtwork(Player.artworkUrl) },
            separator
        ] : []
        let sourceActions = []
        if (localOnly) {
            sourceActions = [
                separator,
                { text: qsTr("Edit track details…"), icon: "sliders-horizontal",
                  run: () => openEditLocalTrack(trackId) },
                { text: qsTr("Replace audio…"), icon: "download",
                  run: () => openReplaceLocalAudio(trackId) },
                { text: qsTr("Delete custom track"), icon: "x", danger: true,
                  run: () => LocalTracks.remove(trackId) }
            ]
        } else if (hasLocal) {
            sourceActions = [
                separator,
                { text: qsTr("Replace alternative source…"), icon: "download",
                  run: () => openAttachLocalSource(trackId, Player.title, Player.artist, Player.coverUrl) },
                { text: qsTr("Remove alternative source"), icon: "x", danger: true,
                  run: () => LocalTracks.remove(trackId) }
            ]
        } else if (canAttach) {
            sourceActions = [
                separator,
                { text: qsTr("Add alternative source…"), icon: "download",
                  run: () => openAttachLocalSource(trackId, Player.title, Player.artist, Player.coverUrl) }
            ]
        }
        const remoteTail = localOnly ? [] : [
            separator,
            { text: qsTr("Go to artist"), icon: "user", enabled: Player.artistId > 0,
              run: () => openUser(Player.artistId) }
        ].concat(linkActions(Player.permalink)).concat([
            { text: qsTr("Copy link at the current time"), icon: "clock", enabled: Player.permalink.length > 0,
              run: () => copyLink(linkAt(Player.permalink, Player.position)) }
        ])
        contextMenu.show([
            { text: Player.playing ? qsTr("Pause") : qsTr("Play"), icon: Player.playing ? "pause" : "play",
              enabled: has, run: () => Player.playPause() },
            { text: qsTr("Next track"), icon: "skip-forward", enabled: Player.canGoNext, run: () => Player.next() },
            { text: qsTr("Previous track"), icon: "skip-back", enabled: has, run: () => Player.previous() },
            separator,
            { text: qsTr("Shuffle"), icon: "shuffle", checked: Player.shuffle, run: () => Player.toggleShuffle() },
            { text: Player.repeat === "one" ? qsTr("Repeat: this track")
                    : (Player.repeat === "all" ? qsTr("Repeat: all") : qsTr("Repeat: off")),
              icon: Player.repeat === "one" ? "repeat-1" : "repeat", checked: Player.repeat !== "off",
              run: () => Player.cycleRepeat() },
            separator,
            fullPlayer ? { text: qsTr("Close the full-screen player"), icon: "minimize-2", run: () => closeFullPlayer() }
                       : { text: qsTr("Full-screen player"), icon: "maximize-2", enabled: has, run: () => openFullPlayer() },
            { text: queuePanel ? qsTr("Hide the queue") : qsTr("Show the queue"), icon: "list-music",
              enabled: !(fullPlayer && fullPlayerView.showQueue), run: () => toggleQueue() },
            separator
        ].concat(artworkActions, trackActions(trackId), sourceActions, remoteTail), item, point)
    }
    function showWaveformMenu(fraction, item, point) {
        const at = fraction * Player.duration
        contextMenu.show([
            { text: qsTr("Play from %1").arg(Format.duration(at)), icon: "play", enabled: Player.hasTrack,
              run: () => { Player.seek(at); if (!Player.playing) Player.play() } },
            { text: qsTr("Copy link at %1").arg(Format.duration(at)), icon: "clock",
              enabled: Player.permalink.length > 0, run: () => copyLink(linkAt(Player.permalink, at)) }
        ], item, point)
    }
    property var textMenuClosedCallback: null
    function showTextMenu(selectedText, item, point, extraActions, onClosed) {
        if (!selectedText || selectedText.length === 0)
            return
        if (textMenuClosedCallback) {
            const prev = textMenuClosedCallback
            textMenuClosedCallback = null
            prev()
        }
        let actions = [
            { text: qsTr("Copy"), icon: "copy", run: () => App.copyText(selectedText) }
        ]
        if (extraActions && extraActions.length > 0)
            actions = actions.concat([{ separator: true }], extraActions)
        textMenuClosedCallback = onClosed || null
        contextMenu.show(actions, item, point)
    }

    // --- Keyboard --------------------------------------------------------------------------------

    // Remappable (Settings → Keyboard). Text fields keep Space for typing (they accept it before shortcuts see it).
    component ActionShortcut: Shortcut {
        property string action
        readonly property string keys: Shortcuts.sequences[action] || ""
        sequence: keys
        enabled: keys.length > 0
    }
    ActionShortcut { action: "play_pause"; onActivated: Player.playPause() }
    ActionShortcut { action: "next"; onActivated: Player.next() }
    ActionShortcut { action: "previous"; onActivated: Player.previous() }
    ActionShortcut { action: "seek_forward"; onActivated: Player.seekBy(5000) }
    ActionShortcut { action: "seek_backward"; onActivated: Player.seekBy(-5000) }
    ActionShortcut { action: "volume_up"; onActivated: Player.volume = Math.min(1, Player.volume + 0.05) }
    ActionShortcut { action: "volume_down"; onActivated: Player.volume = Math.max(0, Player.volume - 0.05) }
    ActionShortcut { action: "mute"; onActivated: Player.toggleMute() }
    ActionShortcut { action: "shuffle"; onActivated: Player.toggleShuffle() }
    ActionShortcut { action: "repeat"; onActivated: Player.cycleRepeat() }
    ActionShortcut { action: "queue"; onActivated: window.toggleQueue() }
    ActionShortcut {
        action: "full_player"
        onActivated: window.fullPlayer ? window.closeFullPlayer() : window.openFullPlayer()
    }
    ActionShortcut {
        action: "search"
        onActivated: {
            window.fullPlayer = false
            window.details = []  // also when the page already is "search" (no pageChanged then)
            window.page = "search"
            Qt.callLater(() => { if (searchPage.item) searchPage.item.focusField() })
        }
    }
    ActionShortcut { action: "back"; onActivated: window.goBack() }
    ActionShortcut { action: "settings"; onActivated: { window.fullPlayer = false; window.page = "settings" } }
    ActionShortcut { action: "appearance"; onActivated: window.appearancePanel = !window.appearancePanel }
    ActionShortcut { action: "cheat_sheet"; onActivated: window.cheatSheet = !window.cheatSheet }
    // Fixed: hardware media keys (while the window has focus; MPRIS covers the rest) and full screen.
    Shortcut {
        sequences: ["Media Play", "Toggle Media Play/Pause"]
        onActivated: Player.playPause()
    }
    Shortcut { sequence: "Media Pause"; onActivated: Player.pause() }
    Shortcut { sequence: "Media Next"; onActivated: Player.next() }
    Shortcut { sequence: "Media Previous"; onActivated: Player.previous() }
    Shortcut { sequences: ["Volume Up"]; onActivated: Player.volume = Math.min(1, Player.volume + 0.05) }
    Shortcut { sequences: ["Volume Down"]; onActivated: Player.volume = Math.max(0, Player.volume - 0.05) }
    Shortcut { sequences: ["Volume Mute"]; onActivated: Player.toggleMute() }
    Shortcut { sequence: "F11"; onActivated: window.toggleFullScreen() }
    Shortcut {
        sequence: "Escape"
        enabled: window.cheatSheet || window.fullPlayer || window.appearancePanel || window.queuePanel
                 || window.details.length > 0
        onActivated: window.goBack()
    }

    // Closing hides the window in the tray when that is wanted (playback goes on); Quit in the tray ends it.
    onClosing: close => {
        if (Layout.closeToTray && Tray.active) {
            close.accepted = false
            window.hide()
        }
    }

    // --- Scene -----------------------------------------------------------------------------------

    Backdrop {
        id: backdrop
        anchors.fill: parent
        visible: !window.fullPlayerCovered || window.fullPlayerNeedsGlass
    }
    Loader {
        id: blur
        anchors.fill: parent
        active: Theme.glass.blurred && Graphics.hardware && window.windowPresented
        sourceComponent: BackdropBlur {
            source: backdrop
            liveCapture: !window.fullPlayerCovered || window.fullPlayerNeedsGlass
        }
    }

    TitleBar {
        id: titleBar
        visible: Layout.customDecorations && window.visibility !== Window.FullScreen
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: visible ? implicitHeight : 0
        z: 2
    }

    // Auto-hide: the navigation slides in when the pointer reaches its edge.
    Item {
        id: edge
        visible: window.railAutoHide
        x: window.railSide === "right" ? parent.width - width : 0
        y: window.railSide === "bottom" ? parent.height - height : window.topInset
        width: window.railSide === "bottom" ? parent.width : 8
        height: window.railSide === "bottom" ? 8 : parent.height - window.topInset
        HoverHandler { id: edgeHover }
    }

    NavRail {
        id: rail
        visible: !window.fullPlayerCovered
        readonly property real hiddenShift: window.railRevealed ? 0 : (horizontal ? height : width) + window.gap * 2
        horizontal: window.railSide === "bottom"
        expanded: Layout.navMode === "expanded"
        x: window.railSide === "left" ? window.gap - hiddenShift
           : window.railSide === "right" ? parent.width - width - window.gap + hiddenShift : window.gap
        y: horizontal ? parent.height - height - window.gap + hiddenShift : window.topInset
        width: horizontal ? parent.width - window.gap * 2 : implicitWidth
        height: horizontal ? implicitHeight : parent.height - window.topInset - window.gap
        z: window.railAutoHide ? 3 : 1
        Behavior on x { enabled: window.railAutoHide; NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard } }
        Behavior on y { enabled: window.railAutoHide; NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard } }
        destinations: window.destinations
        footer: window.footer
        current: window.page
        onNavigate: id => {
            window.fullPlayer = false
            if (id === window.page)
                window.details = []
            window.page = id
        }
        onSecondaryActivated: id => {
            if (id === "settings")
                window.appearancePanel = true
        }
        HoverHandler { id: railHover }
    }

    GlassPanel {
        id: notice
        visible: !window.fullPlayerCovered && App.graphicsNotice.length > 0
        level: 2
        liquid: true
        radius: Theme.radius.md
        x: window.leftInset
        y: window.topInset
        width: parent.width - window.leftInset - window.rightInset
        height: visible ? Math.max(noticeText.implicitHeight, dismiss.implicitHeight) + Theme.space.md * 2 : 0
        z: 1
        Accessible.role: Accessible.AlertMessage
        Accessible.name: App.graphicsNotice

        Icon {
            id: noticeIcon
            anchors.left: parent.left
            anchors.leftMargin: Theme.space.lg
            anchors.verticalCenter: parent.verticalCenter
            name: "triangle-alert"
            color: Theme.targetColors.warning
        }
        Text {
            id: noticeText
            anchors.left: noticeIcon.right
            anchors.leftMargin: Theme.space.md
            anchors.right: dismiss.left
            anchors.rightMargin: Theme.space.md
            anchors.verticalCenter: parent.verticalCenter
            text: App.graphicsNotice
            font: Theme.font.body
            color: Theme.colors.textPrimary
            wrapMode: Text.Wrap
        }
        Button {
            id: dismiss
            anchors.right: parent.right
            anchors.rightMargin: Theme.space.md
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("Got it")
            onClicked: App.dismissGraphicsNotice()
        }
    }

    NowPlayingBar {
        id: player
        readonly property real restY: window.playerOnTop ? (notice.visible ? notice.y + notice.height + window.gap : window.topInset)
                                                         : parent.height - height - window.bottomInset
        readonly property real hiddenY: window.playerOnTop ? -height - window.gap : parent.height + window.gap
        property real slideProgress: window.playerShown ? 1 : 0
        Behavior on slideProgress {
            enabled: window.windowPresented && !window.fullPlayerCovered
            NumberAnimation { duration: Theme.motion.slow; easing.type: Theme.motion.easingEmphasized }
        }
        x: window.leftInset
        width: parent.width - window.leftInset - window.rightInset
        y: hiddenY + (restY - hiddenY) * slideProgress
        height: implicitHeight
        visible: !window.fullPlayerCovered && (window.playerShown || slideProgress > 0)
        z: 1  // over the page lists that run on beneath it
        queueOpen: window.queuePanel
        onQueueRequested: window.toggleQueue()
        onFullPlayerRequested: window.openFullPlayer()
    }

    Item {
        id: pages
        visible: !window.fullPlayerCovered
        x: window.leftInset
        width: parent.width - window.leftInset - window.rightInset
        y: window.playerShown && window.playerOnTop ? player.restY + player.height + window.gap
           : (notice.visible ? notice.y + notice.height + window.gap : window.topInset)
        height: (window.playerShown && !window.playerOnTop ? player.restY - window.gap : parent.height - window.bottomInset) - y

        // Pages are created on first visit and kept alive afterwards.
        component Page: Loader {
            required property string pageId
            // The page runs on under the player bar by itself (a Flickable as the page's root).
            property bool overhang: false
            // Decoupled from `visible` so hiding `pages` under FullPlayer never triggers opacity fades or lazy loads.
            readonly property bool selected: window.page === pageId && window.detail === null
            anchors.fill: parent
            anchors.bottomMargin: overhang ? -window.contentOverhang : 0
            active: false
            visible: selected
            opacity: selected ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: Theme.motion.normal } }
            onSelectedChanged: if (selected) active = true
            Component.onCompleted: active = selected
        }

        Page { pageId: "home"; overhang: true; sourceComponent: HomePage {} }
        Page { id: searchPage; pageId: "search"; sourceComponent: SearchPage {} }
        Page { pageId: "library"; sourceComponent: LibraryPage {} }
        Page { pageId: "likes"; sourceComponent: LikesPage {} }
        Page { pageId: "history"; sourceComponent: HistoryPage {} }
        Page { pageId: "charts"; sourceComponent: ChartsPage {} }
        Page { pageId: "profile"; sourceComponent: ProfilePage {} }
        Page { pageId: "downloads"; sourceComponent: DownloadsPage {} }
        Page {
            pageId: "settings"
            sourceComponent: SettingsView {
                category: window.settingsCategory
                onCategoryRequested: id => window.settingsCategory = id
            }
        }

        // The playlist, track, discovery list or person opened from the current page, with a way back.
        // Pages without a fixed PageHeader (track, playlist, user) float the Back button over the scrolling
        // content so the cover glow and scrolled rows reach the top edge instead of clipping under an empty bar.
        Item {
            id: detailLayer
            anchors.fill: parent
            visible: window.detail !== null
            readonly property bool floatingBack: window.detail !== null && window.detail.kind !== "discovery"
            readonly property real detailTopInset: back.height + Theme.space.md

            GlassPanel {
                visible: detailLayer.floatingBack
                anchors.fill: back
                z: 1
                scale: back.scale
                radius: Math.min(Theme.radius.button, back.height / 2)
                level: 1
                liquid: true
            }
            IconButton {
                id: back
                objectName: "detailBackButton"
                z: 2
                material: detailLayer.floatingBack ? "flat" : Theme.glass.buttons
                iconName: "chevron-left"
                text: qsTr("Back")
                onClicked: window.goBack()
            }
            Loader {
                id: detailLoader
                anchors.top: detailLayer.floatingBack ? parent.top : back.bottom
                anchors.topMargin: detailLayer.floatingBack ? 0 : Theme.space.md
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                active: window.detail !== null
                // No page without a detail: `active` may be updated after this, and a user page made for a moment
                // when a playlist opens would look up a user with the playlist's id.
                sourceComponent: !window.detail ? null
                                 : window.detail.kind === "playlist" ? playlistPage
                                 : window.detail.kind === "discovery" ? discoveryPage
                                 : window.detail.kind === "track" ? trackPage : userPage
            }
            Component {
                id: playlistPage
                PlaylistPage {
                    detail: window.detail && window.detail.kind === "playlist" ? Catalog.playlist(window.detail.id) : null
                    topInset: detailLayer.detailTopInset
                    topOverhang: window.detailTopOverhang
                }
            }
            Component {
                id: userPage
                UserPage {
                    detail: window.detail && window.detail.kind === "user" ? Catalog.user(window.detail.id) : null
                    topInset: detailLayer.detailTopInset
                    topOverhang: window.detailTopOverhang
                }
            }
            Component {
                id: trackPage
                TrackPage {
                    detail: window.detail && window.detail.kind === "track" ? Catalog.track(window.detail.id) : null
                    topInset: detailLayer.detailTopInset
                    topOverhang: window.detailTopOverhang
                }
            }
            Component {
                id: discoveryPage
                DiscoveryDetailPage { kind: window.detail && window.detail.kind === "discovery" ? window.detail.id : "" }
            }
        }
    }

    QueueDrawer {
        anchors.right: parent.right
        anchors.rightMargin: window.rightInset
        y: window.playerShown && window.playerOnTop ? player.restY + player.height + window.gap : window.topInset
        height: (window.playerShown && !window.playerOnTop && !window.fullPlayer ? player.restY - window.gap
                                                                                 : parent.height - window.bottomInset) - y
        width: Math.min(parent.width - window.leftInset - window.rightInset, 420 * Theme.scale)
        z: 4
        open: window.queuePanel
        onCloseRequested: window.queuePanel = false
    }

    AppearanceDrawer {
        anchors.right: parent.right
        anchors.rightMargin: window.rightInset
        y: window.topInset
        height: parent.height - window.topInset - window.gap
        width: parent.width - window.leftInset - window.rightInset
        z: 4
        open: window.appearancePanel
        onCloseRequested: window.appearancePanel = false
        onAllSettingsRequested: {
            window.appearancePanel = false
            window.settingsCategory = "appearance"
            window.page = "settings"
        }
    }

    FullPlayer {
        id: fullPlayerView
        anchors.fill: parent
        anchors.topMargin: titleBar.height
        z: 3
        open: window.fullPlayer
        onCloseRequested: window.closeFullPlayer()
        // Widened while open: its own queue appears, the drawer goes.
        onShowQueueChanged: if (window.fullPlayer && showQueue) window.queuePanel = false
    }

    CheatSheet {
        anchors.fill: parent
        z: 5
        open: window.cheatSheet
        onCloseRequested: window.cheatSheet = false
    }

    // Toast actions such as "Sign in" open a page.
    Connections {
        target: App
        function onPageRequested(page, category) {
            if (category.length > 0)
                window.settingsCategory = category
            window.appearancePanel = false
            window.fullPlayer = false
            window.page = page
        }
    }

    ContextMenu {
        id: contextMenu
        onClosed: {
            if (window.textMenuClosedCallback) {
                const cb = window.textMenuClosedCallback
                window.textMenuClosedCallback = null
                cb()
            }
        }
    }
    ContextMenu { id: playlistMenu }
    Dialog {
        id: newPlaylist
        property real trackId: 0
        function ask(id) {
            trackId = id
            playlistName.text = ""
            privatePlaylist.checked = false
            open()
        }
        title: qsTr("New playlist")
        confirmText: qsTr("Create")
        confirmEnabled: playlistName.text.trim().length > 0
        initialFocus: playlistName
        onAccepted: Catalog.createPlaylist(playlistName.text, privatePlaylist.checked, trackId)
        TextField {
            id: playlistName
            width: parent.width
            placeholderText: qsTr("Playlist name")
            onAccepted: if (newPlaylist.confirmEnabled) newPlaylist.accept()
        }
        Row {
            spacing: Theme.space.md
            Switch {
                id: privatePlaylist
                anchors.verticalCenter: parent.verticalCenter
                Accessible.name: privateLabel.text
            }
            Text {
                id: privateLabel
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Private: only you can see it")
                font: Theme.font.body
                color: Theme.colors.textPrimary
                MouseArea {
                    anchors.fill: parent
                    onClicked: privatePlaylist.toggle()
                }
            }
        }
    }
    DiscoveryPlaylistDialog { id: discoveryPlaylistDialog }
    LocalTrackDialog { id: localTrackDialog }
    Connections {
        target: Drm
        function onDirectDownloadPromptRequested() {
            directDownloadDialog.open()
        }
    }
    Dialog {
        id: directDownloadDialog
        title: qsTr("Download protected player directly?")
        message: qsTr("Could not connect to the server through the proxy. Would you like to download the protected player directly (without proxy)?")
        confirmText: qsTr("Download directly")
        onAccepted: Drm.install(true, true)
    }
    Connections {
        target: Player
        ignoreUnknownSignals: true
        function onVisualizerPermissionReverted() {
            App.showToast("warning",
                          qsTr("Audio visualizer switched back to the ambient wave because system audio capture permission was denied."),
                          "", "")
        }
    }
    Dialog {
        id: visualizerPermissionDialog
        objectName: "visualizerPermissionDialog"
        title: qsTr("Audio capture permission required")
        message: qsTr("To animate the visualizer during protected SoundCloud tracks, Noctara reads live audio levels from its own background playback process in memory — nothing is ever recorded or saved. Access was denied by your system, so the ambient wave was restored.")
        confirmText: qsTr("Try again")
        onAccepted: Player.retryVisualizerPermission()

        Text {
            width: parent.width
            text: qsTr("How to enable it:\n1. Open System Settings → Privacy & Security → Screen & System Audio Recording.\n2. Allow Noctara under System Audio Recording Only (or Screen & System Audio Recording).\n3. Click \"Try again\" below (restart Noctara if prompted). Note: macOS may ask to re-confirm this permission periodically or after updates.")
            font: Theme.font.body
            color: Theme.colors.textPrimary
            wrapMode: Text.Wrap
        }
        Button {
            visible: Player.canOpenVisualizerPermissionSettings === true
            iconName: "external-link"
            text: qsTr("Open System Settings")
            onClicked: Player.openVisualizerPermissionSettings()
        }
    }
    Connections {
        target: Account
        ignoreUnknownSignals: true
        function onBrowserDataBlocked() {
            browserDataBlockedDialog.open()
        }
    }
    Dialog {
        id: browserDataBlockedDialog
        objectName: "browserDataBlockedDialog"
        title: qsTr("Browser access blocked by macOS")
        message: qsTr("macOS did not allow Noctara to read this browser's cookie database. Noctara only reads the SoundCloud oauth_token cookie from a temporary copy and never stores other cookies.")
        confirmText: qsTr("Open Privacy Settings")
        onAccepted: App.triggerAction("open-full-disk-access")

        Text {
            width: parent.width
            text: qsTr("How to allow browser sign-in:\n1. Open System Settings → Privacy & Security → Full Disk Access.\n2. Add and turn on Noctara (after updating Noctara, toggle it off and back on).\n3. Quit Noctara completely (⌘Q), reopen it, and click \"Import session…\" again.\n\nAlternatively, you can paste your OAuth token manually without granting Full Disk Access.")
            font: Theme.font.body
            color: Theme.colors.textPrimary
            wrapMode: Text.Wrap
        }
    }

    ToastHost { anchors.fill: parent; z: 6 }
    ResizeEdges {
        anchors.fill: parent
        z: 7
        visible: Layout.customDecorations && window.visibility === Window.Windowed
    }
}
