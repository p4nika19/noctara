import QtQuick
import QtQuick.Window
import Noctara
import "../components"

// Home: date and greeting, the now-playing card, then recently played and the feed (signed in) or the current
// charts (signed out), as rows of cards.
Item {
    id: root

    // Main.qml lets this page run on under the floating player bar; the last row can still scroll clear of it.
    readonly property real overhang: Window.window && Window.window.contentOverhang !== undefined
                                     ? Window.window.contentOverhang : 0
    // Horizontal bleed for the vertical clip so the hero panel shadow, cover accent glow and discovery card
    // shadows fade naturally past the page margins instead of slicing vertically at x = 0 or x = width.
    readonly property real sideBleed: 64 * Theme.scale
    property alias contentY: scroller.contentY
    property alias contentHeight: scroller.contentHeight

    // The page stays alive once visited: the date and greeting follow the clock while shown and catch up when the
    // page comes back, sleeping until the exact next greeting-slot boundary (<= 9 wakeups/day, 0 while hidden).
    property date now: new Date()
    readonly property bool presented: root.visible && (!Window.window || Window.window.windowPresented !== false)
    function msUntilNextGreetingBoundary(d) {
        const boundaries = [3, 5, 7, 10, 12, 15, 18, 21, 24]
        const h = d.getHours()
        let nextH = 24
        for (let i = 0; i < boundaries.length; ++i) {
            if (h < boundaries[i]) {
                nextH = boundaries[i]
                break
            }
        }
        const target = new Date(d.getFullYear(), d.getMonth(), d.getDate(), nextH, 0, 1, 0)
        return Math.max(1000, target.getTime() - d.getTime())
    }
    function syncClock() {
        if (!presented) {
            greetingTimer.stop()
            return
        }
        const current = new Date()
        now = current
        greetingTimer.interval = msUntilNextGreetingBoundary(current)
        greetingTimer.restart()
    }
    onPresentedChanged: syncClock()
    Timer {
        id: greetingTimer
        repeat: false
        onTriggered: root.syncClock()
    }

    function load() {
        if (Account.signedIn) {
            Catalog.ensure("history")
            Catalog.ensure("feed")
            Catalog.ensure("daily-drops")
            Catalog.ensure("weekly-wave")
        } else {
            Catalog.ensure("charts")
        }
    }
    Component.onCompleted: {
        syncClock()
        load()
    }
    Connections {
        target: Account
        function onChanged() { root.load() }
    }
    readonly property int hour: now.getHours()
    readonly property int greetingSlot: hour < 3 ? 0
        : hour < 5 ? 1
        : hour < 7 ? 2
        : hour < 10 ? 3
        : hour < 12 ? 4
        : hour < 15 ? 5
        : hour < 18 ? 6
        : hour < 21 ? 7 : 8
    // 18 independent random bits (2 per slot) chosen once per session: fresh variety across time-of-day
    // windows without jumping on the 60-second clock tick.
    property int greetingSeed: Math.floor(Math.random() * 0x40000000)

    Item {
        id: homeClip
        objectName: "homePageClip"
        anchors.fill: parent
        anchors.leftMargin: -root.sideBleed
        anchors.rightMargin: -root.sideBleed
        clip: true

        Flickable {
            id: scroller
            x: root.sideBleed
            width: root.width
            height: parent.height
            contentWidth: width
            contentHeight: column.implicitHeight + Theme.space.xxl
            bottomMargin: root.overhang
            clip: false
            boundsBehavior: Flickable.StopAtBounds
            flickableDirection: Flickable.VerticalFlick
            SmoothScroll.enabled: true
            SmoothScroll.scale: Theme.scale
            SmoothScroll.animated: Theme.motion.fast > 0
            ScrollBar.vertical: ScrollBar { endInset: root.overhang }

    Column {
        id: column
        width: scroller.width
        spacing: Theme.space.xl

        Column {
            width: column.width
            // Optical balance: display text has built-in top leading while GlassPanel starts flush at its border,
            // so Theme.space.lg below the greeting matches the visual gap between the date eyebrow and the greeting.
            spacing: Theme.space.lg

            Column {
                width: parent.width
                spacing: Theme.space.xs
                Text {
                    text: root.now.toLocaleDateString(Qt.locale(Language.localeName), "dddd, d MMMM")
                    font: Theme.font.eyebrow
                    color: Theme.colors.textTertiary
                }
                Text {
                    objectName: "homeGreeting"
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: {
                        void Language.localeName
                        const pick = (root.greetingSeed >> (root.greetingSlot * 2)) & 3
                        switch (root.greetingSlot) {
                        case 0:
                            return [qsTr("Midnight vibes"), qsTr("Up late?"),
                                    qsTr("Night owl hours"), qsTr("The night is still young")][pick]
                        case 1:
                            return [qsTr("Still awake?"), qsTr("Quiet hours"),
                                    qsTr("Almost dawn"), qsTr("Before the world wakes")][pick]
                        case 2:
                            return [qsTr("Early start"), qsTr("Rise and shine"),
                                    qsTr("Fresh morning"), qsTr("Up with the sun")][pick]
                        case 3:
                            return [qsTr("Good morning"), qsTr("Morning soundtrack"),
                                    qsTr("Ease into the day"), qsTr("Coffee and music")][pick]
                        case 4:
                            return [qsTr("Have a great morning"), qsTr("In the groove"),
                                    qsTr("Ready for the day"), qsTr("Morning momentum")][pick]
                        case 5:
                            return [qsTr("Good afternoon"), qsTr("Midday break"),
                                    qsTr("Halfway through the day"), qsTr("Keep the rhythm going")][pick]
                        case 6:
                            return [qsTr("Afternoon flow"), qsTr("Enjoy your afternoon"),
                                    qsTr("Coasting toward evening"), qsTr("Late afternoon vibes")][pick]
                        case 7:
                            return [qsTr("Good evening"), qsTr("Evening unwind"),
                                    qsTr("Golden hour"), qsTr("Time to slow down")][pick]
                        default:
                            return [qsTr("Good night"), qsTr("Late evening"),
                                    qsTr("After hours"), qsTr("Unwind for the night")][pick]
                        }
                    }
                    font: Theme.font.display
                    color: Theme.colors.textPrimary
                    Accessible.role: Accessible.Heading
                }
            }

            GlassPanel {
                id: hero
                objectName: "homeHeroPanel"
                width: column.width
                height: heroRow.implicitHeight + Theme.space.xl * 2
                radius: Theme.radius.lg

            Behavior on height {
                NumberAnimation {
                    duration: Theme.motion.slow
                    easing.type: Theme.motion.easingEmphasized
                }
            }

            Row {
                id: heroRow
                x: Theme.space.xl
                y: Theme.space.xl
                width: hero.width - Theme.space.xl * 2
                spacing: 0

                Item {
                    id: coverWrapper
                    width: Player.hasTrack ? 180 * Theme.scale + Theme.space.xl : 0
                    height: Player.hasTrack ? 180 * Theme.scale : textContent.implicitHeight
                    clip: false
                    Behavior on width {
                        NumberAnimation {
                            duration: Theme.motion.slow
                            easing.type: Theme.motion.easingEmphasized
                        }
                    }
                    Behavior on height {
                        NumberAnimation {
                            duration: Theme.motion.slow
                            easing.type: Theme.motion.easingEmphasized
                        }
                    }

                    Item {
                        id: coverContainer
                        width: 180 * Theme.scale
                        height: width
                        anchors.verticalCenter: parent.verticalCenter
                        opacity: Player.hasTrack ? 1 : 0
                        visible: opacity > 0
                        Behavior on opacity {
                            NumberAnimation {
                                duration: Theme.motion.normal
                                easing.type: Theme.motion.easingStandard
                            }
                        }

                        Shadow {
                            anchors.fill: parent
                            z: -1
                            radius: coverArt.cornerRadius
                            blur: 48 * Theme.scale
                            offsetY: 0
                            spread: -4 * Theme.scale
                            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                           Theme.glass.glowCover && !Theme.glass.flat ? Theme.glass.glow * 0.9 : 0)
                        }
                        CoverArt {
                            id: coverArt
                            anchors.fill: parent
                            radius: Theme.coverShape === "circle" ? width / 2 : (Theme.coverShape === "square" ? 0 : Theme.radius.lg)
                            source: Player.artworkUrl
                        }
                    }
                }
                Column {
                    id: textContent
                    width: heroRow.width - coverWrapper.width
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.space.md
                    Text {
                        text: qsTr("Now playing")
                        font: Theme.font.eyebrow
                        color: Theme.colors.textTertiary
                    }
                    Text {
                        width: parent.width
                        text: Player.hasTrack ? Player.title : qsTr("Nothing is playing yet")
                        font: Theme.font.headline
                        color: Theme.colors.textPrimary
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                    Text {
                        width: parent.width
                        text: Player.hasTrack
                              ? (Player.context.length > 0 ? qsTr("%1 · from %2").arg(Player.artist, Player.context)
                                                           : Player.artist)
                              : (Account.signedIn ? qsTr("Find something in Search and it starts here.")
                                                  : qsTr("Connect your SoundCloud account to see your feed, likes and playlists."))
                        font: Theme.font.body
                        color: Theme.colors.textSecondary
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                    }
                }
            }
            }
        }

        Loader {
            id: discoveryLoader
            active: Account.signedIn
            visible: active
            width: column.width
            height: active ? implicitHeight : 0
            sourceComponent: Row {
                id: discoveryRow
                width: discoveryLoader.width
                spacing: Theme.space.lg

                property real waveProgress: 0
                readonly property bool visualizerMode: Theme.glass.discoveryWaveMode === "visualizer"
                    && Theme.glass.discoveryAnimated
                readonly property bool homeShown: root.visible
                    && (!Window.window || Window.window.page === undefined
                        || (Window.window.page === "home" && Window.window.detail === null))
                readonly property bool inViewport: scroller.height <= 0 || discoveryLoader.height <= 0
                    || (scroller.contentY < discoveryLoader.y + discoveryLoader.height
                        && scroller.contentY + scroller.height > discoveryLoader.y)
                readonly property bool animating: Theme.glass.discoveryAnimated
                    && Window.window && Window.window.visible && Window.window.active
                    && Window.window.visibility !== Window.Minimized
                    && !Window.window.fullPlayer
                readonly property bool visualizerRunning: visualizerMode && homeShown && inViewport && animating
                readonly property bool ambientRunning: !visualizerMode && homeShown && inViewport && animating

                function syncVisualizer() {
                    if (Player.visualizerActive !== undefined)
                        Player.visualizerActive = visualizerRunning
                }
                function syncBackdropCoalesce() {
                    if (Window.window && Window.window.discoveryWaveTicking !== undefined)
                        Window.window.discoveryWaveTicking = ambientRunning
                }
                onVisualizerRunningChanged: syncVisualizer()
                onAmbientRunningChanged: syncBackdropCoalesce()
                Component.onCompleted: {
                    syncVisualizer()
                    syncBackdropCoalesce()
                }
                Component.onDestruction: {
                    if (Player.visualizerActive !== undefined)
                        Player.visualizerActive = false
                    if (Window.window && Window.window.discoveryWaveTicking !== undefined)
                        Window.window.discoveryWaveTicking = false
                }

                // Drive the slow 36 s decorative drift at ~30 FPS instead of display-rate NumberAnimation (up to
                // 180 Hz): ~1 px/frame looks identical while keeping the GPU in its lowest power state.
                Timer {
                    id: waveTimer
                    interval: 33
                    repeat: true
                    property double lastTickMs: 0
                    property int backdropDivider: 0
                    running: discoveryRow.ambientRunning
                    onRunningChanged: {
                        if (running) {
                            lastTickMs = Date.now()
                            backdropDivider = 0
                        }
                    }
                    onTriggered: {
                        const now = Date.now()
                        const dt = lastTickMs > 0 ? Math.min(Math.max(now - lastTickMs, 1), 100) : interval
                        lastTickMs = now
                        discoveryRow.waveProgress = (discoveryRow.waveProgress + dt / 36000.0) % 1.0
                        if (++backdropDivider >= 3) {
                            backdropDivider = 0
                            if (root.Window.window && root.Window.window.discoveryWaveClockMs !== undefined)
                                root.Window.window.discoveryWaveClockMs += 99
                        }
                    }
                }

                DiscoveryCard {
                    cardIndex: 0
                    totalRowWidth: discoveryRow.width
                    rowSpacing: discoveryRow.spacing
                    waveProgress: discoveryRow.waveProgress
                    visualizerMode: discoveryRow.visualizerMode
                    width: (discoveryRow.width - Theme.space.lg) / 2
                    model: Catalog.dailyDrops
                    title: qsTr("Daily Drops")
                    description: qsTr("New releases based on your taste. Updated every day")
                    context: qsTr("Daily Drops")
                    kind: "daily-drops"
                }
                DiscoveryCard {
                    cardIndex: 1
                    totalRowWidth: discoveryRow.width
                    rowSpacing: discoveryRow.spacing
                    waveProgress: discoveryRow.waveProgress
                    visualizerMode: discoveryRow.visualizerMode
                    width: (discoveryRow.width - Theme.space.lg) / 2
                    model: Catalog.weeklyWave
                    title: qsTr("Weekly Wave")
                    description: qsTr("The best of SoundCloud just for you. Updated every Monday")
                    context: qsTr("Weekly Wave")
                    kind: "weekly-wave"
                }
            }
        }

        CardRow {
            visible: Account.signedIn
            title: qsTr("Recently played")
            model: Catalog.history
            context: qsTr("History")
            emptyText: qsTr("Nothing played yet.")
        }
        CardRow {
            visible: Account.signedIn
            title: qsTr("From your feed")
            model: Catalog.feed
            context: qsTr("Feed")
            emptyText: qsTr("Follow people on SoundCloud and their new tracks and reposts appear here.")
        }
        CardRow {
            visible: !Account.signedIn
            title: qsTr("Top tracks right now")
            model: Catalog.charts
            context: qsTr("Charts")
            emptyText: ""
        }
    }
        }
    }

    // A large discovery panel: artwork collage, title, description and play actions. Two of these sit side by side
    // on Home, with equal width and the same height.
    component DiscoveryCard: GlassPanel {
        id: card
        objectName: "discoveryCard_" + kind
        property CollectionModel model
        property string title
        property string description
        property string context
        property string kind
        property int cardIndex: 0
        property real totalRowWidth: 0
        property real rowSpacing: Theme.space.lg
        property real waveProgress: 0
        property bool visualizerMode: false

        readonly property bool isDaily: kind === "daily-drops"

        // Translucent dark-mode and light-mode palette
        readonly property color tintStart: Theme.dark
            ? (isDaily ? Qt.rgba(0.04, 0.12, 0.26, 0.30) : Qt.rgba(0.20, 0.08, 0.03, 0.30))
            : (isDaily ? Qt.rgba(0.10, 0.38, 0.82, 0.08) : Qt.rgba(0.85, 0.35, 0.05, 0.08))
        readonly property color tintEnd: Theme.dark
            ? (isDaily ? Qt.rgba(0.07, 0.18, 0.38, 0.40) : Qt.rgba(0.28, 0.11, 0.04, 0.40))
            : (isDaily ? Qt.rgba(0.15, 0.48, 0.92, 0.12) : Qt.rgba(0.92, 0.42, 0.08, 0.12))

        readonly property color glowColor: Theme.dark
            ? (isDaily ? Qt.rgba(0.12, 0.32, 0.70, 0.15) : Qt.rgba(0.65, 0.22, 0.05, 0.15))
            : (isDaily ? Qt.rgba(0.10, 0.38, 0.82, 0.06) : Qt.rgba(0.85, 0.35, 0.05, 0.06))

        readonly property color waveColor1: Theme.dark
            ? (isDaily ? Qt.rgba(0.22, 0.55, 0.90, 0.18) : Qt.rgba(0.85, 0.38, 0.12, 0.18))
            : (isDaily ? Qt.rgba(0.10, 0.38, 0.82, 0.14) : Qt.rgba(0.85, 0.35, 0.05, 0.14))

        readonly property color waveColor2: Theme.dark
            ? (isDaily ? Qt.rgba(0.08, 0.30, 0.68, 0.12) : Qt.rgba(0.55, 0.18, 0.04, 0.12))
            : (isDaily ? Qt.rgba(0.15, 0.48, 0.92, 0.09) : Qt.rgba(0.92, 0.42, 0.08, 0.09))

        readonly property color borderAccent: Theme.dark
            ? (isDaily ? Qt.rgba(0.25, 0.58, 0.95, 0.14) : Qt.rgba(0.88, 0.42, 0.14, 0.14))
            : (isDaily ? Qt.rgba(0.10, 0.38, 0.82, 0.16) : Qt.rgba(0.85, 0.35, 0.05, 0.16))

        readonly property color tagBg: Theme.dark
            ? (isDaily ? Qt.rgba(0.10, 0.30, 0.65, 0.35) : Qt.rgba(0.50, 0.18, 0.04, 0.35))
            : (isDaily ? Qt.rgba(0.10, 0.38, 0.82, 0.14) : Qt.rgba(0.85, 0.35, 0.05, 0.14))

        readonly property color tagBorder: Theme.dark
            ? (isDaily ? Qt.rgba(0.25, 0.58, 0.95, 0.25) : Qt.rgba(0.88, 0.42, 0.14, 0.25))
            : (isDaily ? Qt.rgba(0.10, 0.38, 0.82, 0.25) : Qt.rgba(0.85, 0.35, 0.05, 0.25))

        readonly property color tagText: Theme.dark
            ? (isDaily ? "#93c5fd" : "#fdba74")
            : (isDaily ? "#1d4ed8" : "#c2410c")

        readonly property color tagLabel: Theme.dark
            ? (isDaily ? "#bfdbfe" : "#fed7aa")
            : (isDaily ? "#2563eb" : "#ea580c")

        radius: Theme.radius.lg
        height: 164 * Theme.scale

        readonly property int trackCount: card.model ? card.model.count : 0
        // Collage tiles are 57-114 px: sized artwork avoids downloading and decoding multi-megabyte originals.
        property var coverSources: [
            card.model && card.model.count > 0 ? card.model.artworkAt(0) : "",
            card.model && card.model.count > 1 ? card.model.artworkAt(1) : "",
            card.model && card.model.count > 2 ? card.model.artworkAt(2) : "",
            card.model && card.model.count > 3 ? card.model.artworkAt(3) : ""
        ]

        function refreshCovers() {
            if (!card.model) return
            var srcs = []
            for (var i = 0; i < 4; ++i) {
                srcs.push(i < card.model.count ? card.model.artworkAt(i) : "")
            }
            card.coverSources = srcs
        }

        Connections {
            target: card.model
            function onDataChanged(topLeft) { if (topLeft.row <= 3) card.refreshCovers() }
            function onCountChanged() { card.refreshCovers() }
            function onRowsInserted(parent, first) { if (first <= 3) card.refreshCovers() }
            function onModelReset() { card.refreshCovers() }
        }

        // 1. Static background patterns (tint gradient, ambient glow, subtle diagonal hatch)
        // Painted strictly once into a cached image texture: never repainted during animation!
        Canvas {
            id: bgCanvas
            anchors.fill: parent
            renderTarget: Canvas.Image

            function drawRoundedRect(ctx, x, y, w, h, r) {
                var radius = Math.max(0, Math.min(r, w / 2, h / 2))
                ctx.beginPath()
                ctx.moveTo(x + radius, y)
                ctx.arcTo(x + w, y, x + w, y + h, radius)
                ctx.arcTo(x + w, y + h, x, y + h, radius)
                ctx.arcTo(x, y + h, x, y, radius)
                ctx.arcTo(x, y, x + w, y, radius)
                ctx.closePath()
            }

            onPaint: {
                if (width <= 0 || height <= 0)
                    return
                var ctx = getContext("2d")
                if (!ctx)
                    return
                ctx.clearRect(0, 0, width, height)
                ctx.save()

                // Clip strictly to the rounded card bounds (prevents corner bleeding)
                drawRoundedRect(ctx, 0, 0, width, height, card.radius)
                ctx.clip()

                // Base subtle dark tint gradient
                var grad = ctx.createLinearGradient(0, 0, width, 0)
                grad.addColorStop(0.0, card.tintStart)
                grad.addColorStop(1.0, card.tintEnd)
                ctx.fillStyle = grad
                ctx.fillRect(0, 0, width, height)

                // Ambient radial glow
                var radial = ctx.createRadialGradient(width * 0.25, height * 0.5, 0,
                                                      width * 0.25, height * 0.5, width * 0.65)
                radial.addColorStop(0.0, card.glowColor)
                radial.addColorStop(1.0, "transparent")
                ctx.fillStyle = radial
                ctx.fillRect(0, 0, width, height)

                // Subtle diagonal micro-texture hatch (batched in 1 draw call)
                ctx.strokeStyle = Theme.dark ? "rgba(255, 255, 255, 0.035)" : "rgba(0, 0, 0, 0.025)"
                ctx.lineWidth = 1
                var hatchStep = 6 * Theme.scale
                ctx.beginPath()
                for (var hx = -height; hx < width; hx += hatchStep) {
                    ctx.moveTo(hx, 0)
                    ctx.lineTo(hx + height, height)
                }
                ctx.stroke()

                ctx.restore()
            }

            onWidthChanged: requestPaint()
            onHeightChanged: requestPaint()
            property bool darkTheme: Theme.dark
            onDarkThemeChanged: requestPaint()
            property real cardRadius: card.radius
            onCardRadiusChanged: requestPaint()
            property real uiScale: Theme.scale
            onUiScaleChanged: requestPaint()
            Component.onCompleted: requestPaint()
        }

        // 2. Unified twin wave ribbons (ambient flowing wave or live audio visualizer), rendered via GPU
        // vertex geometry with rounded-corner masking and zero offscreen Canvas texture memory.
        DiscoveryWaveItem {
            id: waveVisualizer
            objectName: "discoveryWaveVisualizer"
            anchors.fill: parent
            visualizerMode: card.visualizerMode
            levels: card.visualizerMode && Player.visualizerLevels !== undefined ? Player.visualizerLevels : []
            phase: card.visualizerMode
                   ? (Player.visualizerPhase !== undefined ? Player.visualizerPhase : 0)
                   : card.waveProgress
            primaryColor: card.waveColor1
            secondaryColor: card.waveColor2
            cardIndex: card.cardIndex
            totalRowWidth: card.totalRowWidth
            rowSpacing: card.rowSpacing
            cornerRadius: card.radius
            uiScale: Theme.scale
        }

        // Subtle tinted card border
        Rectangle {
            anchors.fill: parent
            radius: card.radius
            color: "transparent"
            border.width: Theme.space.hairline
            border.color: card.borderAccent
        }

        // Left collage of first 4 tracks
        Item {
            id: collageContainer
            width: 120 * Theme.scale
            height: 120 * Theme.scale
            anchors.left: parent.left
            anchors.leftMargin: Math.max(Theme.space.lg, card.cornerInset)
            anchors.verticalCenter: parent.verticalCenter

            readonly property real collageInset: 3 * Theme.scale
            readonly property real tileCorner: Theme.coverShape === "square" ? 0
                                             : Theme.coverShape === "circle" ? grid4.cell / 2
                                             : Math.min(Theme.radius.xs, grid4.cell / 2)
            readonly property real singleCoverCorner: Theme.coverShape === "square" ? 0
                                                    : Theme.coverShape === "circle" ? (width - collageInset * 2) / 2
                                                    : Math.min(Math.max(0, Theme.radius.md - collageInset),
                                                               (width - collageInset * 2) / 2)
            // Always concentric with the cover corners inside so tiles never protrude past the plate border.
            readonly property real plateRadius: card.trackCount >= 4 ? tileCorner + collageInset
                                              : (card.trackCount > 0 ? singleCoverCorner + collageInset
                                                                     : Math.min(Theme.radius.md, width / 2))

            // Collage background plate
            Rectangle {
                anchors.fill: parent
                radius: collageContainer.plateRadius
                color: Theme.colors.surfaceRaised
                border.width: Theme.space.hairline
                border.color: card.borderAccent
            }

            // 4-track 2x2 grid collage
            Grid {
                id: grid4
                visible: card.trackCount >= 4
                anchors.fill: parent
                anchors.margins: collageContainer.collageInset
                columns: 2
                rows: 2
                spacing: 2 * Theme.scale

                readonly property real cell: (width - spacing) / 2

                Repeater {
                    model: 4
                    CoverArt {
                        required property int index
                        width: grid4.cell
                        height: grid4.cell
                        radius: collageContainer.tileCorner
                        fillMode: Image.PreserveAspectCrop
                        source: grid4.visible ? (card.coverSources[index] || "") : ""
                    }
                }
            }

            // 1-track full cover
            CoverArt {
                visible: card.trackCount > 0 && card.trackCount < 4
                anchors.fill: parent
                anchors.margins: collageContainer.collageInset
                radius: collageContainer.singleCoverCorner
                fillMode: Image.PreserveAspectCrop
                source: visible ? (card.coverSources[0] || "") : ""
            }

            // Empty state placeholder
            Item {
                visible: card.trackCount === 0
                anchors.fill: parent
                Icon {
                    anchors.centerIn: parent
                    name: "list-music"
                    size: 32 * Theme.scale
                    color: card.tagText
                }
            }
        }

        // Right side content
        Column {
            id: cardContent
            anchors.left: collageContainer.right
            anchors.leftMargin: Theme.space.lg
            anchors.right: parent.right
            anchors.rightMargin: Math.max(Theme.space.lg, card.cornerInset)
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4 * Theme.scale

            Row {
                spacing: Theme.space.xs
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    height: 18 * Theme.scale
                    radius: Theme.radius.xs
                    color: card.tagBg
                    border.width: Theme.space.hairline
                    border.color: card.tagBorder
                    width: tagText.implicitWidth + 8 * Theme.scale
                    Text {
                        id: tagText
                        anchors.centerIn: parent
                        text: card.isDaily ? "DAILY" : "WEEKLY"
                        font: Theme.font.eyebrow
                        color: card.tagText
                    }
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: card.isDaily ? "DROPS" : "WAVE"
                    font: Theme.font.eyebrow
                    color: card.tagLabel
                    opacity: 0.9
                }
            }

            Text {
                width: parent.width
                text: card.title
                font: Theme.font.headline
                color: Theme.colors.textPrimary
                elide: Text.ElideRight
                Accessible.role: Accessible.Heading
            }

            Text {
                width: parent.width
                text: card.model && card.model.errorCode >= 0 ? Format.error(card.model.errorCode) : card.description
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                wrapMode: Text.Wrap
                maximumLineCount: 2
                elide: Text.ElideRight
            }

            Item {
                width: 1
                height: 4 * Theme.scale
            }

            Row {
                id: buttonRow
                spacing: Theme.space.sm
                Button {
                    objectName: "discoveryPlayButton"
                    variant: "primary"
                    iconName: "play"
                    text: qsTr("Play")
                    enabled: card.model && card.model.count > 0
                    onClicked: Player.playCollection(card.model, 0, card.context)
                }
                IconButton {
                    objectName: "discoveryShuffleButton"
                    iconName: "shuffle"
                    text: qsTr("Shuffle")
                    enabled: card.model && card.model.count > 0
                    onClicked: Player.shufflePlay(card.model, card.context)
                }
            }
        }

        // The card itself opens the full track list; its Play and Shuffle buttons do their own actions instead.
        // Right-click opens the discovery context menu.
        MouseArea {
            id: cardTap
            z: -1
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onClicked: (mouse) => {
                if (mouse.button === Qt.RightButton) {
                    Window.window.showDiscoveryMenu(card.kind, card.model, card.context, cardTap, Qt.point(mouse.x, mouse.y))
                } else {
                    Window.window.openDiscovery(card.kind)
                }
            }
        }
    }

    // A titled, horizontally scrolling row of cards over the first page of a list.
    component CardRow: Column {
        id: cardRow
        property string title
        property CollectionModel model
        property string context
        property string emptyText
        readonly property real cardWidth: (Layout.cardSize === "small" ? 140 : Layout.cardSize === "large" ? 220 : 172)
                                          * Theme.scale
        width: column.width
        spacing: Theme.space.md
        Text {
            text: cardRow.title
            font: Theme.font.title
            color: Theme.colors.textPrimary
            Accessible.role: Accessible.Heading
        }
        Item {
            width: parent.width
            height: cardRow.cardWidth + Theme.font.bodyStrong.pixelSize * 1.4 + Theme.font.caption.pixelSize * 1.4
                    + Theme.space.lg
            visible: cardRow.model.count > 0

            // Extra padding around the horizontal ListView clip keeps hovered card scale (1.02) and card
            // action-button halos from being shaved off at the top, bottom or first-card left edge.
            Item {
                id: cardsClip
                objectName: "homeCardRowClip"
                readonly property real padY: 12 * Theme.scale
                readonly property real padX: 8 * Theme.scale
                anchors.fill: parent
                anchors.topMargin: -padY
                anchors.bottomMargin: -padY
                anchors.leftMargin: -padX
                anchors.rightMargin: -padX
                clip: true

                ListView {
                    id: cards
                    anchors.fill: parent
                    anchors.topMargin: cardsClip.padY
                    anchors.bottomMargin: cardsClip.padY
                    anchors.leftMargin: cardsClip.padX
                    anchors.rightMargin: cardsClip.padX
                    orientation: ListView.Horizontal
                    spacing: Theme.space.lg
                    clip: false
                    reuseItems: true
                    boundsBehavior: Flickable.StopAtBounds
                    SmoothScroll.enabled: true
                    SmoothScroll.orientation: Qt.Horizontal
                    SmoothScroll.scale: Theme.scale
                    SmoothScroll.animated: Theme.motion.fast > 0
                    model: cardRow.model
                    delegate: Card {
                        width: cardRow.cardWidth
                        canLike: kind === "track" && (localOnly || (Account.signedIn && itemId > 0))
                        liked: canLike && Catalog.likedRevision >= 0 && Catalog.isLiked(itemId)
                        onActivated: {
                            if (kind === "track")
                                Player.playCollection(cardRow.model, index, cardRow.context)
                            else if (kind === "playlist")
                                Window.window.openPlaylist(itemId)
                            else
                                Window.window.openUser(itemId)
                        }
                        onPlayRequested: Player.playCollection(cardRow.model, index, cardRow.context)
                        onLikeRequested: Catalog.toggleLike(itemId)
                        onMenuRequested: point => Window.window.showCollectionMenu(cardRow.model, index, cardRow.context, this, point)
                    }
                }
            }
        }
        Row {
            visible: cardRow.model.count === 0 && cardRow.model.loading
            spacing: Theme.space.lg
            Repeater {
                model: 5
                delegate: Column {
                    spacing: Theme.space.sm
                    Skeleton { width: cardRow.cardWidth; height: width; radius: Theme.radius.md; loading: true }
                    Skeleton { width: cardRow.cardWidth * 0.75; height: 12 * Theme.scale; radius: height / 2; loading: true }
                }
            }
        }
        Text {
            width: parent.width
            visible: cardRow.model.count === 0 && !cardRow.model.loading && text.length > 0
            text: cardRow.model.errorCode >= 0 ? Format.error(cardRow.model.errorCode) : cardRow.emptyText
            font: Theme.font.body
            color: Theme.colors.textSecondary
            wrapMode: Text.Wrap
        }
    }
}
