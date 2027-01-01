import QtQuick
import QtQuick.Window
import Noctara
import "../components"

// The tracks stored in full in the audio cache, newest first: they play without a connection. Tracks are stored
// as they play (Settings → Storage); the top panel summarizes cache usage, and the tabs switch between all
// downloaded tracks and those from the signed-in account's likes.
Item {
    id: root

    property string tab: "all"  // "all" | "likes" | "custom"
    readonly property CollectionModel activeSource: tab === "likes" ? Downloads.likedTracks
                                                  : tab === "custom" ? Downloads.customTracks
                                                  : Downloads.tracks
    readonly property int activeCount: activeSource ? activeSource.count : 0
    readonly property real activeDurationMs: tab === "likes" ? Downloads.likedDurationMs
                                           : tab === "custom" ? Downloads.customDurationMs
                                           : Downloads.totalDurationMs
    readonly property string playContext: tab === "likes" ? qsTr("Downloaded · Likes")
                                        : tab === "custom" ? qsTr("Downloaded · Custom")
                                        : qsTr("Downloaded")
    readonly property bool likesLoading: tab === "likes" && Account.signedIn
                                         && Catalog.likes.loading && Catalog.likes.count === 0
    readonly property bool presented: visible && (!Window.window || Window.window.windowPresented !== false)
    property bool _storageWatching: false

    function syncActive() {
        const active = root.presented
        Downloads.watching = active
        if (active && !_storageWatching) {
            _storageWatching = true
            if (typeof Storage.beginWatching === "function")
                Storage.beginWatching()
            else
                Storage.refresh()
        } else if (!active && _storageWatching) {
            _storageWatching = false
            if (typeof Storage.endWatching === "function")
                Storage.endWatching()
        }
        if (active) {
            if (Account.signedIn)
                Catalog.ensure("likes")
        }
    }

    Component.onCompleted: syncActive()
    onPresentedChanged: syncActive()
    Component.onDestruction: {
        Downloads.watching = false
        if (_storageWatching) {
            _storageWatching = false
            if (typeof Storage.endWatching === "function")
                Storage.endWatching()
        }
    }
    Connections {
        target: Account
        function onChanged() {
            if (root.presented && Account.signedIn)
                Catalog.ensure("likes")
        }
    }
    Connections {
        target: Storage
        function onClearingChanged() {
            if (!Storage.clearing && root.presented)
                Downloads.refresh()
        }
    }

    CollectionFilter {
        id: listFilter
        source: root.activeSource
    }

    PageHeader {
        id: header
        width: parent.width
        title: qsTr("Downloaded")
        subtitle: {
            if (root.tab === "likes") {
                if (!Account.signedIn && root.activeCount === 0)
                    return qsTr("Sign in to filter downloaded tracks by your likes")
                if (root.activeCount === 0)
                    return qsTr("Liked tracks stored for listening offline")
                return listFilter.active
                       ? qsTr("%1 · %n match(es)", "", (listFilter.model ? listFilter.model.count : 0))
                             .arg(qsTr("%n liked track(s)", "", root.activeCount))
                       : qsTr("%n liked track(s)", "", root.activeCount)
            }
            if (root.tab === "custom") {
                if (root.activeCount === 0)
                    return qsTr("Your YouTube and local audio tracks, plus preview replacements")
                return listFilter.active
                       ? qsTr("%1 · %n match(es)", "", (listFilter.model ? listFilter.model.count : 0))
                             .arg(qsTr("%n custom track(s)", "", root.activeCount))
                       : qsTr("%n custom track(s)", "", root.activeCount)
            }
            if (root.activeCount === 0)
                return qsTr("Played tracks stored for listening offline")
            return listFilter.active
                   ? qsTr("%1 · %n match(es)", "", (listFilter.model ? listFilter.model.count : 0))
                         .arg(qsTr("%n track(s)", "", root.activeCount))
                   : qsTr("%n track(s)", "", root.activeCount)
        }
        search: FilterField {
            anchors.centerIn: parent
            width: Math.min(implicitWidth, parent.width)
            visible: root.activeCount > 0 || listFilter.active
            filter: listFilter
            prompt: root.tab === "likes" ? qsTr("Search in downloaded likes")
                  : root.tab === "custom" ? qsTr("Search in custom tracks")
                  : qsTr("Search in downloads")
        }
        Button {
            anchors.verticalCenter: parent.verticalCenter
            visible: (listFilter.model ? listFilter.model.count : 0) > 0
            variant: "primary"
            iconName: "play"
            text: qsTr("Play")
            onClicked: Player.playCollection(listFilter.model, 0, root.playContext)
        }
        IconButton {
            anchors.verticalCenter: parent.verticalCenter
            visible: (listFilter.model ? listFilter.model.count : 0) > 0
            iconName: "shuffle"
            text: qsTr("Shuffle")
            onClicked: Player.shufflePlay(listFilter.model, root.playContext)
        }
    }

    CollectionView {
        id: collection
        anchors.top: header.bottom
        anchors.topMargin: Theme.space.lg
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        model: listFilter.model
        context: root.playContext
        emptyText: {
            if (!Downloads.loaded && root.tab !== "custom")
                return ""
            if (listFilter.active) {
                return root.tab === "likes"
                       ? qsTr("No downloaded liked tracks match “%1”.").arg(listFilter.text.trim())
                       : root.tab === "custom"
                       ? qsTr("No custom tracks match “%1”.").arg(listFilter.text.trim())
                       : qsTr("No downloaded tracks match “%1”.").arg(listFilter.text.trim())
            }
            if (root.tab === "likes") {
                if (!Account.signedIn)
                    return qsTr("Sign in to your SoundCloud account (Settings → Accounts) to see which downloaded tracks you liked.")
                if (root.likesLoading)
                    return qsTr("Loading your likes…")
                return qsTr("None of your liked tracks are downloaded yet. Play a liked track to keep it available offline.")
            }
            if (root.tab === "custom") {
                return qsTr("No custom tracks yet. Add a track from YouTube or your computer, or right-click a preview track to attach a full version.")
            }
            return qsTr("Nothing downloaded yet. Tracks you play are stored in full and show up here, ready to play offline.")
        }

        header: Item {
            id: listHeader
            width: parent ? parent.width : 0
            height: headerColumn.implicitHeight + Theme.space.md

            readonly property var audioSegments: [
                { id: "tracks", bytes: Storage.tracksBytes, shade: 0 },
                { id: "partial", bytes: Storage.partialBytes, shade: 0.35 },
                { id: "covers", bytes: Storage.coverBytes, shade: 0.6 }
            ]
            readonly property bool hasBudget: Storage.audioDiskEnabled && Storage.audioDiskBudget > 0
            readonly property real barScale: hasBudget
                ? Math.max(1, Storage.audioDiskBudget, Storage.audioDiskBytes)
                : Math.max(1, Storage.audioDiskBytes)
            readonly property int usagePercent: hasBudget
                ? Math.min(100, Math.round(Storage.audioDiskBytes * 100 / Storage.audioDiskBudget))
                : 0
            readonly property string warningMessage: Storage.problem.length > 0 ? Storage.problem
                : Storage.diskFull ? qsTr("The disk space for tracks is used up by tracks that are playing, so new data is kept in memory only.")
                : !Storage.audioDiskEnabled ? qsTr("Keeping played tracks on disk is turned off in Settings → Storage.")
                : ""

            function segmentShade(step) {
                return Qt.tint(Theme.colors.accent, Qt.rgba(1, 1, 1, step * (Theme.dark ? 1 : 0.85)))
            }
            function cumulativeAudio(index) {
                let sum = 0
                for (let i = 0; i <= index; ++i)
                    sum += audioSegments[i].bytes
                return sum
            }

            Column {
                id: headerColumn
                width: parent.width
                spacing: Theme.space.lg

                // --- Cache overview panel --------------------------------------------------------
                GlassPanel {
                    id: cacheCard
                    objectName: "downloadsCachePanel"
                    width: parent.width
                    height: cardContent.implicitHeight + padY * 2
                    level: 0
                    liquid: false
                    shadowed: false
                    radius: Theme.radius.lg

                    readonly property real padX: Math.max(Theme.space.lg, Math.ceil(cornerInset) + Theme.space.xs)
                    readonly property real padY: Math.max(Theme.space.md, Math.ceil(cornerInset))

                    // Delicate top accent wash that stays inside the panel's hairline border.
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: Theme.space.hairline
                        radius: Math.max(0, cacheCard.radius - Theme.space.hairline)
                        gradient: Gradient {
                            GradientStop {
                                position: 0.0
                                color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                               Theme.dark ? 0.11 : 0.07)
                            }
                            GradientStop { position: 0.55; color: "transparent" }
                        }
                    }

                    Column {
                        id: cardContent
                        x: cacheCard.padX
                        y: cacheCard.padY
                        width: cacheCard.width - cacheCard.padX * 2
                        spacing: Theme.space.md

                        // Top row: icon, title, usage summary, status badges and quick actions.
                        Item {
                            width: parent.width
                            height: Math.max(titleGroup.implicitHeight, cardActions.implicitHeight)

                            Row {
                                id: titleGroup
                                anchors.left: parent.left
                                anchors.right: cardActions.left
                                anchors.rightMargin: Theme.space.md
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: Theme.space.md

                                Rectangle {
                                    id: iconBadge
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: 34 * Theme.scale
                                    height: width
                                    radius: Math.min(Theme.radius.sm, height / 2)
                                    color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                                   Theme.dark ? 0.18 : 0.12)
                                    border.width: Theme.space.hairline
                                    border.color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                                          Theme.dark ? 0.34 : 0.24)
                                    Icon {
                                        anchors.centerIn: parent
                                        name: "hard-drive"
                                        size: Theme.space.iconSizeSmall
                                        color: Theme.targetColors.accent
                                    }
                                }

                                Column {
                                    width: Math.max(0, parent.width - iconBadge.width - parent.spacing)
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: Theme.space.xxs

                                    Flow {
                                        width: parent.width
                                        spacing: Theme.space.sm
                                        Text {
                                            text: qsTr("Audio cache")
                                            font: Theme.font.bodyStrong
                                            color: Theme.colors.textPrimary
                                        }
                                        Tag {
                                            visible: Storage.clearOnExit
                                            text: qsTr("Clears on exit")
                                            tooltip: qsTr("Cached tracks are removed when Noctara closes (Settings → Storage).")
                                        }
                                        Tag {
                                            visible: Storage.diskFull
                                            text: qsTr("Cache full")
                                        }
                                    }

                                    Text {
                                        width: parent.width
                                        text: Format.revision < 0 ? ""
                                            : !Storage.audioDiskEnabled ? qsTr("Memory only — tracks are not saved to disk")
                                            : listHeader.hasBudget
                                              //: %1 = audio cache size, %2 = disk limit, %3 = percent used
                                              ? qsTr("%1 of %2 used (%3%)").arg(Format.bytes(Storage.audioDiskBytes),
                                                                                Format.bytes(Storage.audioDiskBudget),
                                                                                String(listHeader.usagePercent))
                                            : Storage.audioDiskBytes > 0 ? Format.bytes(Storage.audioDiskBytes)
                                            : qsTr("Nothing cached yet")
                                        font: Theme.font.caption
                                        color: Theme.colors.textSecondary
                                        elide: Text.ElideRight
                                    }
                                }
                            }

                            Row {
                                id: cardActions
                                anchors.right: parent.right
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: Theme.space.xs

                                Button {
                                    small: true
                                    variant: "ghost"
                                    iconName: "settings"
                                    text: qsTr("Settings")
                                    onClicked: {
                                        if (Window.window && Window.window.settingsCategory !== undefined
                                            && Window.window.page !== undefined) {
                                            Window.window.settingsCategory = "storage"
                                            Window.window.page = "settings"
                                        }
                                    }
                                }
                                Button {
                                    small: true
                                    variant: "ghost"
                                    iconName: "rotate-ccw"
                                    text: qsTr("Clear")
                                    enabled: !Storage.clearing && (Storage.audioDiskBytes > 0 || Storage.cachedTracks > 0 || Storage.partialTracks > 0)
                                    onClicked: clearConfirm.open()
                                }
                            }
                        }

                        // Segmented usage bar (tracks, partial downloads, covers) against the audio disk limit.
                        Item {
                            width: parent.width
                            height: 8 * Theme.scale
                            Accessible.role: Accessible.ProgressBar
                            Accessible.name: Format.revision < 0 ? ""
                                : listHeader.hasBudget
                                  //: %1 = audio cache size, %2 = disk limit
                                  ? qsTr("Audio cache uses %1 of %2").arg(Format.bytes(Storage.audioDiskBytes),
                                                                          Format.bytes(Storage.audioDiskBudget))
                                  //: %1 = audio cache size
                                  : qsTr("Audio cache uses %1").arg(Format.bytes(Storage.audioDiskBytes))

                            Rectangle {
                                anchors.fill: parent
                                radius: height / 2
                                color: Theme.colors.skeletonBase
                            }
                            Item {
                                id: usageBar
                                anchors.fill: parent
                                Repeater {
                                    id: barSegments
                                    model: listHeader.audioSegments
                                    Rectangle {
                                        required property var modelData
                                        required property int index
                                        z: barSegments.count - index
                                        visible: modelData.bytes > 0
                                        property real share: Math.min(1, listHeader.cumulativeAudio(index) / listHeader.barScale)
                                        Behavior on share {
                                            NumberAnimation {
                                                duration: Theme.motion.normal
                                                easing.type: Theme.motion.easingStandard
                                            }
                                        }
                                        width: Math.max(height, usageBar.width * share)
                                        height: usageBar.height
                                        radius: height / 2
                                        color: listHeader.segmentShade(modelData.shade)
                                    }
                                }
                            }
                        }

                        // Responsive 4-column (2x2 when narrow) stat strip.
                        Grid {
                            id: statsGrid
                            width: parent.width
                            columns: width >= 580 * Theme.scale ? 4 : 2
                            columnSpacing: Theme.space.md
                            rowSpacing: Theme.space.sm
                            readonly property real cellWidth: (width - columnSpacing * (columns - 1)) / columns

                            // 1. Downloaded track count, liked subset and total playtime.
                            Column {
                                width: statsGrid.cellWidth
                                spacing: Theme.space.xxs
                                Text {
                                    width: parent.width
                                    text: qsTr("Downloaded")
                                    font: Theme.font.eyebrow
                                    color: Theme.colors.textTertiary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: Format.revision < 0 ? "" : qsTr("%n track(s)", "", Downloads.tracks.count)
                                    font: Theme.font.bodyStrong
                                    color: Theme.colors.textPrimary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: {
                                        if (Format.revision < 0)
                                            return ""
                                        const parts = []
                                        if (Account.signedIn && Downloads.likedTracks.count > 0)
                                            parts.push(qsTr("%1 liked").arg(Format.number(Downloads.likedTracks.count)))
                                        if (Downloads.totalDurationMs > 0)
                                            parts.push(Format.duration(Downloads.totalDurationMs))
                                        return parts.length > 0 ? parts.join(" · ") : qsTr("Available offline")
                                    }
                                    font: Theme.font.caption
                                    color: Theme.colors.textSecondary
                                    elide: Text.ElideRight
                                }
                            }

                            // 2. Audio cache size on disk and configured budget.
                            Column {
                                width: statsGrid.cellWidth
                                spacing: Theme.space.xxs
                                Text {
                                    width: parent.width
                                    text: qsTr("On disk")
                                    font: Theme.font.eyebrow
                                    color: Theme.colors.textTertiary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: Format.revision < 0 ? "" : Format.bytes(Storage.audioDiskBytes)
                                    font: Theme.font.bodyStrong
                                    color: Theme.colors.textPrimary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: Format.revision < 0 ? ""
                                        : listHeader.hasBudget
                                          //: %1 = configured disk budget for tracks
                                          ? qsTr("Limit %1").arg(Format.bytes(Storage.audioDiskBudget))
                                          : qsTr("Disk cache off")
                                    font: Theme.font.caption
                                    color: Theme.colors.textSecondary
                                    elide: Text.ElideRight
                                }
                            }

                            // 3. RAM cache tier usage and budget.
                            Column {
                                width: statsGrid.cellWidth
                                spacing: Theme.space.xxs
                                Text {
                                    width: parent.width
                                    text: qsTr("In memory")
                                    font: Theme.font.eyebrow
                                    color: Theme.colors.textTertiary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: Format.revision < 0 ? "" : Format.bytes(Storage.memoryBytes)
                                    font: Theme.font.bodyStrong
                                    color: Theme.colors.textPrimary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: Format.revision < 0 ? ""
                                        //: %1 = memory budget
                                        : qsTr("of %1 RAM").arg(Format.bytes(Storage.memoryBudget))
                                    font: Theme.font.caption
                                    color: Theme.colors.textSecondary
                                    elide: Text.ElideRight
                                }
                            }

                            // 4. Free disk space and total size across all caches (images + metadata).
                            Column {
                                width: statsGrid.cellWidth
                                spacing: Theme.space.xxs
                                Text {
                                    width: parent.width
                                    text: qsTr("Free space")
                                    font: Theme.font.eyebrow
                                    color: Theme.colors.textTertiary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: Format.revision < 0 ? ""
                                        : Storage.freeBytes >= 0 ? Format.bytes(Storage.freeBytes) : qsTr("Memory only")
                                    font: Theme.font.bodyStrong
                                    color: Theme.colors.textPrimary
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: Format.revision < 0 ? ""
                                        //: %1 = total disk space used by all caches (tracks, images, metadata)
                                        : qsTr("All caches: %1").arg(Format.bytes(Storage.totalBytes))
                                    font: Theme.font.caption
                                    color: Theme.colors.textSecondary
                                    elide: Text.ElideRight
                                }
                            }
                        }

                        // Compact legend & cache path when audio data or a disk location is present.
                        Flow {
                            width: parent.width
                            visible: Storage.audioDiskBytes > 0 || Storage.partialTracks > 0
                                     || Storage.location.length > 0 || Downloads.customCount > 0
                            spacing: Theme.space.md

                            Row {
                                id: customLegend
                                visible: Downloads.customCount > 0
                                spacing: Theme.space.xs
                                Icon {
                                    anchors.verticalCenter: parent.verticalCenter
                                    name: "hard-drive"
                                    size: 11 * Theme.scale
                                    color: Theme.targetColors.accent
                                }
                                Text {
                                    //: %1 = size of custom tracks, %n = count of custom tracks
                                    text: Format.revision < 0 ? ""
                                        : qsTr("Custom tracks · %1 (%n)", "", Downloads.customCount)
                                              .arg(Format.bytes(Downloads.customBytes))
                                    font: Theme.font.caption
                                    color: Theme.colors.accentText
                                }
                                HoverHandler { id: customLegendHover }
                                LazyTooltip {
                                    host: customLegend
                                    shown: customLegendHover.hovered
                                    text: qsTr("Stored permanently on this computer — clearing the audio cache does not remove them.")
                                }
                            }

                            Row {
                                visible: Storage.tracksBytes > 0
                                spacing: Theme.space.xs
                                Rectangle {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: 7 * Theme.scale
                                    height: width
                                    radius: width / 2
                                    color: listHeader.segmentShade(0)
                                }
                                Text {
                                    //: %1 = size of complete cached tracks
                                    text: Format.revision < 0 ? "" : qsTr("Tracks · %1").arg(Format.bytes(Storage.tracksBytes))
                                    font: Theme.font.caption
                                    color: Theme.colors.textSecondary
                                }
                            }
                            Row {
                                visible: Storage.partialBytes > 0 || Storage.partialTracks > 0
                                spacing: Theme.space.xs
                                Rectangle {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: 7 * Theme.scale
                                    height: width
                                    radius: width / 2
                                    color: listHeader.segmentShade(0.35)
                                }
                                Text {
                                    //: %1 = size of partly downloaded tracks, %n = count of partial entries
                                    text: Format.revision < 0 ? ""
                                        : qsTr("Partly downloaded · %1 (%n)", "", Storage.partialTracks)
                                              .arg(Format.bytes(Storage.partialBytes))
                                    font: Theme.font.caption
                                    color: Theme.colors.textSecondary
                                }
                            }
                            Row {
                                visible: Storage.coverBytes > 0
                                spacing: Theme.space.xs
                                Rectangle {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: 7 * Theme.scale
                                    height: width
                                    radius: width / 2
                                    color: listHeader.segmentShade(0.6)
                                }
                                Text {
                                    //: %1 = size of cached track covers
                                    text: Format.revision < 0 ? "" : qsTr("Covers · %1").arg(Format.bytes(Storage.coverBytes))
                                    font: Theme.font.caption
                                    color: Theme.colors.textSecondary
                                }
                            }
                            TextMetrics {
                                id: locationMetrics
                                font: Theme.font.monoSmall
                                text: Storage.location
                            }
                            Text {
                                id: locationText
                                visible: Storage.location.length > 0
                                width: Math.min(Math.ceil(locationMetrics.advanceWidth), parent.width)
                                text: Storage.location
                                font: Theme.font.monoSmall
                                color: Theme.colors.textTertiary
                                elide: Text.ElideMiddle
                                textFormat: Text.PlainText
                                HoverHandler { id: locationHover }
                                LazyTooltip {
                                    host: locationText
                                    shown: locationHover.hovered && locationText.truncated
                                    text: Storage.location
                                }
                            }
                        }

                        // Warning strip when the cache has a problem, is stalled, or disk caching is off.
                        Row {
                            width: parent.width
                            visible: listHeader.warningMessage.length > 0
                            spacing: Theme.space.xs
                            Icon {
                                anchors.verticalCenter: parent.verticalCenter
                                name: "triangle-alert"
                                size: Theme.space.iconSizeSmall
                                color: Theme.targetColors.warning
                            }
                            Text {
                                width: parent.width - Theme.space.iconSizeSmall - parent.spacing
                                text: listHeader.warningMessage
                                font: Theme.font.caption
                                color: Theme.colors.textSecondary
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }

                // --- Tabs ("All" / "Likes" / "Custom") + add custom track button -----------------
                Item {
                    width: parent.width
                    height: Math.max(tabSwitch.implicitHeight, tabRight.implicitHeight)

                    SegmentedControl {
                        id: tabSwitch
                        objectName: "downloadsTabSwitch"
                        anchors.left: parent.left
                        anchors.right: tabRight.left
                        anchors.rightMargin: Theme.space.md
                        anchors.verticalCenter: parent.verticalCenter
                        currentId: root.tab
                        model: [
                            { id: "all", label: qsTr("All") },
                            { id: "likes", label: qsTr("Likes") },
                            { id: "custom", label: qsTr("Custom") }
                        ]
                        onActivated: id => root.tab = id
                    }

                    Row {
                        id: tabRight
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.space.md

                        Text {
                            id: tabMeta
                            anchors.verticalCenter: parent.verticalCenter
                            visible: text.length > 0
                                     && parent.parent.width >= Math.max(660 * Theme.scale,
                                                                        tabSwitch.implicitWidth + addCustomBtn.implicitWidth
                                                                        + implicitWidth + Theme.space.md * 3)
                            text: {
                                if (Format.revision < 0 || root.activeCount === 0)
                                    return ""
                                const countText = qsTr("%n track(s)", "", root.activeCount)
                                return root.activeDurationMs > 0
                                       ? qsTr("%1 · %2").arg(countText, Format.duration(root.activeDurationMs))
                                       : countText
                            }
                            font: Theme.font.caption
                            color: Theme.colors.textTertiary
                        }

                        Button {
                            id: addCustomBtn
                            objectName: "downloadsAddCustomButton"
                            small: true
                            variant: root.tab === "custom" ? "primary" : "secondary"
                            iconName: "plus"
                            text: qsTr("Add track")
                            onClicked: {
                                if (Window.window && typeof Window.window.openAddLocalTrack === "function")
                                    Window.window.openAddLocalTrack()
                            }
                        }
                    }
                }
            }
        }
    }

    Dialog {
        id: clearConfirm
        destructive: true
        title: qsTr("Remove cached tracks?")
        message: qsTr("Tracks will be downloaded again the next time you play them. Tracks that are playing right now are removed when they stop.")
        confirmText: qsTr("Remove")
        onAccepted: Storage.clear("audio")
    }
}
