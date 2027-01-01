import QtQuick
import QtQuick.Window
import Noctara
import "../components"

// An artist / user profile: wide banner hero with avatar, verified/pro badges, full location, actions,
// interactive profile stats, expandable bio and external links, pinned Spotlight releases, and tabbed
// SoundCloud collections (All, Popular, Tracks, Albums, Playlists, Reposts, Likes, Following, Followers).
Item {
    id: root

    required property UserDetail detail
    property bool isSelf: false
    property real topInset: 0
    property real topOverhang: 0
    property string subscriptionLabel: ""
    property string subscriptionTier: ""
    property string tab: "all"
    property bool bioExpanded: false

    readonly property CollectionModel activeSource: {
        if (!detail)
            return null
        switch (tab) {
        case "all": return detail.all
        case "popular": return detail.topTracks
        case "tracks": return detail.tracks
        case "albums": return detail.albums
        case "playlists": return detail.playlists
        case "reposts": return detail.reposts
        case "likes": return detail.likes
        case "following": return detail.following
        case "followers": return detail.followersList
        default: return detail.tracks
        }
    }
    readonly property bool gridTab: tab === "albums" || tab === "playlists"
    readonly property bool peopleTab: tab === "following" || tab === "followers"
    readonly property CollectionModel playModel: {
        if (!gridTab && !peopleTab && listFilter.model && listFilter.model.count > 0)
            return listFilter.model
        if (detail && detail.topTracks && detail.topTracks.count > 0)
            return detail.topTracks
        return detail ? detail.tracks : null
    }
    readonly property string filterPrompt: {
        if (tab === "albums")
            return qsTr("Search albums")
        if (tab === "playlists")
            return qsTr("Search playlists")
        if (tab === "following")
            return qsTr("Search following")
        if (tab === "followers")
            return qsTr("Search followers")
        return qsTr("Search tracks")
    }
    readonly property string emptyLabel: {
        if (listFilter.active)
            return qsTr("Nothing here matches “%1”.").arg(listFilter.text.trim())
        switch (tab) {
        case "all": return qsTr("No recent activity.")
        case "popular": return qsTr("No popular tracks.")
        case "tracks": return qsTr("No tracks.")
        case "albums": return qsTr("No albums.")
        case "playlists": return qsTr("No playlists.")
        case "reposts": return qsTr("No reposts.")
        case "likes": return qsTr("No liked tracks.")
        case "following": return qsTr("Not following anyone yet.")
        case "followers": return qsTr("No followers yet.")
        default: return qsTr("Nothing here.")
        }
    }

    function syncTab() {
        if (detail)
            detail.loadTab(tab)
    }

    onTabChanged: {
        listFilter.text = ""
        syncTab()
    }
    // The page is kept when one user replaces another (Main.qml's detail Loader); the tab stays.
    onDetailChanged: {
        listFilter.text = ""
        bioExpanded = false
        syncTab()
    }
    Component.onCompleted: syncTab()

    CollectionFilter {
        id: listFilter
        source: root.activeSource
    }

    CollectionView {
        id: collection
        anchors.fill: parent
        topInset: root.topInset
        topOverhang: root.topOverhang
        model: listFilter.model
        mode: root.gridTab ? "grid" : "list"
        context: root.detail ? root.detail.username : ""
        emptyText: root.emptyLabel
        header: Item {
            width: parent ? parent.width : 0
            height: column.height + Theme.space.lg

            Column {
                id: column
                width: parent.width
                spacing: Theme.space.md

                // --- Hero banner ("шапка профиля") ------------------------------------------------
                Item {
                    id: hero
                    objectName: "userHeroBanner"
                    width: parent.width
                    readonly property bool hasBanner: root.detail !== null && root.detail.banner.length > 0
                    // Matches SoundCloud's ~1240×260 (0.21) banner aspect ratio cleanly.
                    readonly property real bannerHeight: Math.round(Math.max(176, Math.min(220, width * 0.20)) * Theme.scale)
                    readonly property real avatarSize: Math.round(Math.min(132 * Theme.scale, Math.max(88 * Theme.scale, width * 0.14)))
                    readonly property real innerPad: Math.max(Theme.space.lg, Theme.radius.lg * (1 - Math.SQRT1_2))
                    readonly property color onHeroPrimary: hasBanner ? "#ffffff" : Theme.colors.textPrimary
                    readonly property color onHeroSecondary: hasBanner ? Qt.rgba(1, 1, 1, 0.84) : Theme.colors.textSecondary
                    readonly property color onHeroTertiary: hasBanner ? Qt.rgba(1, 1, 1, 0.66) : Theme.colors.textTertiary
                    height: hasBanner ? Math.max(bannerHeight, heroRow.implicitHeight + innerPad * 2)
                                      : heroRow.implicitHeight + innerPad * 2

                    // Fallback glass surface when the artist has no custom banner image.
                    GlassPanel {
                        anchors.fill: parent
                        visible: !hero.hasBanner
                        level: 1
                        radius: Theme.radius.lg
                        liquid: false

                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: Theme.space.hairline
                            radius: Math.max(0, Theme.radius.lg - Theme.space.hairline)
                            gradient: Gradient {
                                orientation: Gradient.Horizontal
                                GradientStop {
                                    position: 0.0
                                    color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                                   Theme.dark ? 0.22 : 0.12)
                                }
                                GradientStop {
                                    position: 0.55
                                    color: Qt.rgba(Theme.colors.accentLight.r, Theme.colors.accentLight.g,
                                                   Theme.colors.accentLight.b, Theme.dark ? 0.10 : 0.05)
                                }
                                GradientStop { position: 1.0; color: "transparent" }
                            }
                        }
                    }

                    // Wide SoundCloud header image: exact SDF rounding on the GPU (no corner mismatch on resize
                    // or wide monitors), and CPU-masked rounded fallback under the software renderer.
                    Skeleton {
                        anchors.fill: parent
                        radius: Theme.radius.lg
                        visible: hero.hasBanner && Graphics.hardware
                                 && (bannerGpu.status !== Image.Ready || bannerGpu.opacity < 1)
                    }
                    Image {
                        id: bannerGpu
                        anchors.fill: parent
                        visible: hero.hasBanner && Graphics.hardware
                        asynchronous: true
                        fillMode: Image.PreserveAspectCrop
                        clip: true
                        // Decode at full horizontal resolution (ImageCache uses KeepAspectRatio on sourceSize),
                        // quantized upward in 128 px steps to avoid re-decoding on every pixel of window resize.
                        sourceSize: Qt.size(Math.ceil(Math.max(1, Math.max(width, height) * Screen.devicePixelRatio) / 128) * 128,
                                            Math.ceil(Math.max(1, Math.max(width, height) * Screen.devicePixelRatio) / 128) * 128)
                        source: visible && width > 0
                                ? "image://cover/" + encodeURIComponent(root.detail.banner)
                                : ""
                        opacity: status === Image.Ready ? 1 : 0
                        Behavior on opacity {
                            NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard }
                        }
                        layer.enabled: Graphics.hardware && visible && status === Image.Ready
                        layer.smooth: true
                        layer.effect: ShaderEffect {
                            property vector2d itemSize: Qt.vector2d(bannerGpu.width, bannerGpu.height)
                            property real radius: Theme.radius.lg
                            fragmentShader: "qrc:/shaders/rounded_image.frag.qsb"
                        }
                    }
                    CoverArt {
                        anchors.fill: parent
                        visible: hero.hasBanner && !Graphics.hardware
                        shape: "rounded"
                        radius: Theme.radius.lg
                        fillMode: Image.Stretch
                        source: visible ? root.detail.banner : ""
                    }

                    // Soft dark gradient scrim over the banner so text & badges always exceed WCAG AA.
                    Rectangle {
                        anchors.fill: parent
                        visible: hero.hasBanner
                        radius: Theme.radius.lg
                        border.width: Theme.space.hairline
                        border.color: Theme.glass.flat ? Theme.colors.divider : Theme.colors.edge
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: Qt.rgba(0.04, 0.05, 0.09, 0.14) }
                            GradientStop { position: 0.45; color: Qt.rgba(0.04, 0.05, 0.09, 0.46) }
                            GradientStop { position: 1.0; color: Qt.rgba(0.04, 0.05, 0.09, 0.84) }
                        }
                    }

                    RimLight {
                        anchors.fill: parent
                        radius: Theme.radius.lg
                        visible: hero.hasBanner && Theme.glass.translucent && !Theme.glass.flat
                    }

                    Row {
                        id: heroRow
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        anchors.margins: hero.innerPad
                        spacing: Theme.space.xl

                        Item {
                            id: avatarBox
                            width: hero.avatarSize
                            height: width
                            anchors.verticalCenter: parent.verticalCenter

                            Shadow {
                                anchors.fill: parent
                                z: -1
                                radius: width / 2
                                blur: 48 * Theme.scale
                                offsetY: 14 * Theme.scale
                                spread: -8 * Theme.scale
                                color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                               Theme.glass.glowCover && !Theme.glass.flat ? Theme.glass.glow * 0.85 : 0)
                            }
                            CoverArt {
                                anchors.fill: parent
                                shape: "circle"
                                source: root.detail ? root.detail.avatar : ""
                            }
                            Rectangle {
                                anchors.fill: parent
                                radius: width / 2
                                color: "transparent"
                                border.width: 2 * Theme.scale
                                border.color: hero.hasBanner ? Qt.rgba(1, 1, 1, 0.30) : Theme.colors.edge
                            }
                        }

                        Column {
                            width: Math.max(0, heroRow.width - avatarBox.width - heroRow.spacing)
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Theme.space.xs

                            Flow {
                                width: parent.width
                                visible: root.detail !== null && (root.detail.verified || root.detail.pro
                                         || (root.isSelf && root.subscriptionLabel.length > 0))
                                spacing: Theme.space.xs

                                Rectangle {
                                    visible: root.detail !== null && root.detail.verified
                                    width: verifiedRow.implicitWidth + Theme.space.sm * 2
                                    height: verifiedRow.implicitHeight + Theme.space.xxs * 2
                                    radius: height / 2
                                    color: hero.hasBanner
                                           ? Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.34)
                                           : Theme.colors.accentContainer
                                    border.width: Theme.space.hairline
                                    border.color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.65)
                                    Row {
                                        id: verifiedRow
                                        anchors.centerIn: parent
                                        spacing: Theme.space.xxs
                                        Icon {
                                            anchors.verticalCenter: parent.verticalCenter
                                            name: "check"
                                            size: 12 * Theme.scale
                                            color: hero.hasBanner ? "#ffffff" : Theme.targetColors.onAccentContainer
                                        }
                                        Text {
                                            anchors.verticalCenter: parent.verticalCenter
                                            text: qsTr("Verified")
                                            font: Theme.font.caption
                                            color: hero.hasBanner ? "#ffffff" : Theme.colors.onAccentContainer
                                        }
                                    }
                                }

                                Rectangle {
                                    visible: root.detail !== null && root.detail.pro
                                    width: proLabel.implicitWidth + Theme.space.sm * 2
                                    height: proLabel.implicitHeight + Theme.space.xxs * 2
                                    radius: height / 2
                                    color: hero.hasBanner ? Qt.rgba(1, 1, 1, 0.16) : "transparent"
                                    border.width: Theme.space.hairline
                                    border.color: hero.hasBanner ? Qt.rgba(1, 1, 1, 0.32) : Theme.colors.outline
                                    Text {
                                        id: proLabel
                                        anchors.centerIn: parent
                                        text: qsTr("Artist Pro")
                                        font: Theme.font.caption
                                        color: hero.onHeroSecondary
                                    }
                                }

                                Rectangle {
                                    id: planPill
                                    readonly property bool paidTier: root.subscriptionTier === "go_plus"
                                                                     || root.subscriptionTier === "go"
                                    visible: root.isSelf && root.subscriptionLabel.length > 0
                                    width: planLabel.implicitWidth + Theme.space.sm * 2
                                    height: planLabel.implicitHeight + Theme.space.xxs * 2
                                    radius: height / 2
                                    color: paidTier
                                           ? (hero.hasBanner
                                              ? Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.34)
                                              : Theme.colors.accentContainer)
                                           : (hero.hasBanner ? Qt.rgba(1, 1, 1, 0.14) : "transparent")
                                    border.width: Theme.space.hairline
                                    border.color: paidTier
                                                  ? Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.65)
                                                  : (hero.hasBanner ? Qt.rgba(1, 1, 1, 0.28) : Theme.colors.outline)
                                    Text {
                                        id: planLabel
                                        anchors.centerIn: parent
                                        text: root.subscriptionLabel
                                        font: Theme.font.caption
                                        color: planPill.paidTier
                                               ? (hero.hasBanner ? "#ffffff" : Theme.colors.onAccentContainer)
                                               : hero.onHeroSecondary
                                        textFormat: Text.PlainText
                                    }
                                }
                            }

                            SelectableText {
                                objectName: "userNameText"
                                width: parent.width
                                text: root.detail ? root.detail.username : ""
                                font: hero.width < 720 * Theme.scale ? Theme.font.headline : Theme.font.display
                                color: hero.onHeroPrimary
                                maxLines: 2
                                accessibleRole: Accessible.Heading
                            }

                            SelectableText {
                                objectName: "userHandleText"
                                width: parent.width
                                visible: text.length > 0
                                text: !root.detail ? "" : [
                                    root.detail.handle.length > 0 ? ("@" + root.detail.handle) : "",
                                    root.detail.fullName,
                                    root.detail.location
                                ].filter(s => s.length > 0).join(" · ")
                                font: Theme.font.body
                                color: hero.onHeroSecondary
                                maxLines: 1
                            }

                            Text {
                                width: parent.width
                                visible: text.length > 0
                                text: {
                                    void Language.localeName
                                    if (!root.detail)
                                        return ""
                                    const parts = []
                                    if (root.detail.joined && !isNaN(root.detail.joined)) {
                                        const joinedDate = root.detail.joined.toLocaleDateString(
                                            Qt.locale(Language.localeName), "MMMM yyyy")
                                        parts.push(qsTr("Joined %1").arg(joinedDate))
                                    }
                                    if (root.detail.handle.length > 0)
                                        parts.push("soundcloud.com/" + root.detail.handle)
                                    return parts.join(" · ")
                                }
                                font: Theme.font.caption
                                color: hero.onHeroTertiary
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                            }
                        }
                    }
                }

                // --- Load error state -------------------------------------------------------------
                Row {
                    visible: root.detail !== null && root.detail.errorCode >= 0 && root.detail.username.length === 0
                    spacing: Theme.space.md
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: Format.revision < 0 || !root.detail ? "" : Format.error(root.detail.errorCode)
                        font: Theme.font.body
                        color: Theme.colors.textSecondary
                    }
                    Button {
                        text: qsTr("Try again")
                        onClicked: root.detail.reload()
                    }
                }

                // --- Actions & interactive profile metrics on one responsive bar ------------------
                Item {
                    id: actionStatsBar
                    width: parent.width
                    readonly property bool hasStats: root.detail !== null && (
                        root.detail.followers !== undefined || root.detail.followings !== undefined
                        || root.detail.trackCount !== undefined || root.detail.playlistCount !== undefined
                        || root.detail.likesCount !== undefined || root.detail.repostsCount !== undefined)
                    readonly property bool inlineStats: hasStats
                        && (actionButtons.implicitWidth + statsPanel.implicitWidth + Theme.space.lg <= width)
                    height: inlineStats
                            ? Math.max(actionButtons.implicitHeight, statsPanel.height)
                            : actionButtons.implicitHeight + (hasStats ? Theme.space.sm + statsPanel.height : 0)

                    Row {
                        id: actionButtons
                        anchors.left: parent.left
                        y: actionStatsBar.inlineStats ? Math.round((actionStatsBar.height - height) / 2) : 0
                        spacing: Theme.space.sm

                        Button {
                            variant: "primary"
                            iconName: "play"
                            text: qsTr("Play")
                            enabled: root.playModel !== null && root.playModel.count > 0
                            onClicked: Player.playCollection(root.playModel, 0, root.detail.username)
                        }
                        IconButton {
                            iconName: "shuffle"
                            text: qsTr("Shuffle")
                            enabled: root.playModel !== null && root.playModel.count > 0
                            onClicked: Player.shufflePlay(root.playModel, root.detail.username)
                        }
                        IconButton {
                            iconName: "external-link"
                            text: qsTr("Open on SoundCloud")
                            enabled: root.detail !== null && root.detail.permalink.length > 0
                            onClicked: App.openLink(root.detail.permalink)
                        }
                        IconButton {
                            iconName: "copy"
                            text: qsTr("Copy link")
                            enabled: root.detail !== null && root.detail.permalink.length > 0
                            onClicked: {
                                App.copyText(root.detail.permalink)
                                App.showToast("info", qsTr("Link copied."), "", "")
                            }
                        }
                        IconButton {
                            iconName: "refresh-cw"
                            text: qsTr("Refresh")
                            enabled: root.detail !== null && !root.detail.loading
                            onClicked: if (root.detail) root.detail.reload()
                        }
                        IconButton {
                            visible: root.isSelf
                            iconName: "settings"
                            text: qsTr("Account settings")
                            onClicked: {
                                if (Window.window && Window.window.settingsCategory !== undefined
                                    && Window.window.page !== undefined) {
                                    Window.window.settingsCategory = "accounts"
                                    Window.window.page = "settings"
                                }
                            }
                        }
                    }

                    GlassPanel {
                        id: statsPanel
                        visible: actionStatsBar.hasStats
                        readonly property real pad: Math.max(Theme.space.xs, Theme.radius.md * (1 - Math.SQRT1_2))
                        readonly property real naturalRowWidth: {
                            const chips = [followersChip, followingChip, tracksChip, playlistsChip, likesChip, repostsChip]
                            let total = 0
                            let shown = 0
                            for (let i = 0; i < chips.length; ++i) {
                                if (chips[i].visible) {
                                    total += chips[i].width
                                    ++shown
                                }
                            }
                            return total + Math.max(0, shown - 1) * statsRow.spacing
                        }
                        implicitWidth: naturalRowWidth + pad * 2
                        width: actionStatsBar.inlineStats ? implicitWidth : parent.width
                        x: actionStatsBar.inlineStats ? parent.width - width : 0
                        y: actionStatsBar.inlineStats ? Math.round((actionStatsBar.height - height) / 2)
                                                      : actionButtons.implicitHeight + Theme.space.sm
                        height: visible ? statsRow.implicitHeight + pad * 2 : 0
                        level: 0
                        radius: Theme.radius.md
                        liquid: false
                        shadowed: false

                        Flow {
                            id: statsRow
                            anchors.verticalCenter: parent.verticalCenter
                            x: statsPanel.pad
                            width: actionStatsBar.inlineStats ? statsPanel.naturalRowWidth
                                                              : Math.max(0, statsPanel.width - statsPanel.pad * 2)
                            spacing: Theme.space.xs

                            StatChip {
                                id: followersChip
                                label: qsTr("Followers")
                                value: root.detail ? root.detail.followers : undefined
                                targetTab: "followers"
                                chipRadius: Math.max(0, Theme.radius.md - statsPanel.pad)
                            }
                            StatChip {
                                id: followingChip
                                label: qsTr("Following")
                                value: root.detail ? root.detail.followings : undefined
                                targetTab: "following"
                                chipRadius: Math.max(0, Theme.radius.md - statsPanel.pad)
                            }
                            StatChip {
                                id: tracksChip
                                label: qsTr("Tracks")
                                value: root.detail ? root.detail.trackCount : undefined
                                targetTab: "tracks"
                                chipRadius: Math.max(0, Theme.radius.md - statsPanel.pad)
                            }
                            StatChip {
                                id: playlistsChip
                                label: qsTr("Playlists")
                                value: root.detail ? root.detail.playlistCount : undefined
                                targetTab: "playlists"
                                chipRadius: Math.max(0, Theme.radius.md - statsPanel.pad)
                            }
                            StatChip {
                                id: likesChip
                                label: qsTr("Likes")
                                value: root.detail ? root.detail.likesCount : undefined
                                targetTab: "likes"
                                chipRadius: Math.max(0, Theme.radius.md - statsPanel.pad)
                            }
                            StatChip {
                                id: repostsChip
                                label: qsTr("Reposts")
                                value: root.detail ? root.detail.repostsCount : undefined
                                targetTab: "reposts"
                                chipRadius: Math.max(0, Theme.radius.md - statsPanel.pad)
                            }
                        }
                    }
                }

                // --- Bio & external social / website links ----------------------------------------
                GlassPanel {
                    id: aboutPanel
                    width: parent.width
                    readonly property bool hasBio: root.detail !== null && root.detail.description.trim().length > 0
                    readonly property bool hasLinks: root.detail !== null && root.detail.webProfiles.length > 0
                    visible: hasBio || hasLinks
                    level: 0
                    radius: Theme.radius.md
                    liquid: false
                    shadowed: false
                    readonly property real pad: Math.max(Theme.space.md, Theme.radius.md * (1 - Math.SQRT1_2))
                    height: visible ? aboutCol.implicitHeight + pad * 2 : 0

                    Column {
                        id: aboutCol
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: aboutPanel.pad
                        anchors.rightMargin: aboutPanel.pad
                        spacing: Theme.space.xs

                        Text {
                            text: qsTr("About")
                            font: Theme.font.groupTitle
                            color: Theme.colors.textTertiary
                        }

                        SelectableText {
                            id: bioText
                            objectName: "userBioText"
                            width: parent.width
                            visible: aboutPanel.hasBio
                            text: root.detail ? root.detail.description.trim() : ""
                            font: Theme.font.body
                            color: Theme.colors.textSecondary
                            maxLines: root.bioExpanded ? 0 : 2
                        }

                        Text {
                            visible: bioText.visible && (bioText.truncated || root.bioExpanded)
                            text: root.bioExpanded ? qsTr("Show less") : qsTr("Show more")
                            font: Theme.font.label
                            color: bioMoreArea.containsMouse ? Theme.colors.accent : Theme.colors.textTertiary
                            MouseArea {
                                id: bioMoreArea
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: root.bioExpanded = !root.bioExpanded
                            }
                        }

                        Flow {
                            width: parent.width
                            visible: aboutPanel.hasLinks
                            spacing: Theme.space.sm
                            topPadding: aboutPanel.hasBio ? Theme.space.xs : 0

                            Repeater {
                                model: root.detail ? root.detail.webProfiles : []
                                delegate: Item {
                                    id: linkChip
                                    required property var modelData
                                    readonly property real chipRadius: Math.min(Theme.radius.button, height / 2)
                                    width: linkRow.implicitWidth + Theme.space.md * 2
                                    height: Math.max(28 * Theme.scale, linkRow.implicitHeight + Theme.space.xs * 2)
                                    Accessible.role: Accessible.Link
                                    Accessible.name: modelData.label

                                    ButtonSurface {
                                        anchors.fill: parent
                                        radius: linkChip.chipRadius
                                        hovered: linkArea.containsMouse
                                        pressed: linkArea.pressed
                                    }
                                    Row {
                                        id: linkRow
                                        anchors.centerIn: parent
                                        spacing: Theme.space.xs
                                        Icon {
                                            anchors.verticalCenter: parent.verticalCenter
                                            name: linkChip.modelData.network === "personal" ? "globe" : "external-link"
                                            size: Theme.space.iconSizeSmall
                                            color: linkArea.containsMouse ? Theme.targetColors.accent
                                                                          : Theme.targetColors.iconSecondary
                                        }
                                        Text {
                                            anchors.verticalCenter: parent.verticalCenter
                                            text: linkChip.modelData.label
                                            font: Theme.font.caption
                                            color: linkArea.containsMouse ? Theme.colors.textPrimary
                                                                          : Theme.colors.textSecondary
                                            textFormat: Text.PlainText
                                        }
                                    }
                                    MouseArea {
                                        id: linkArea
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: App.openLink(linkChip.modelData.url)
                                    }
                                    LazyTooltip {
                                        host: linkChip
                                        shown: linkArea.containsMouse
                                        text: linkChip.modelData.url
                                    }
                                }
                            }
                        }
                    }
                }

                // --- Pinned Spotlight releases (shown on the All tab, like soundcloud.com) --------
                Column {
                    width: parent.width
                    visible: root.tab === "all" && root.detail !== null && root.detail.spotlight.count > 0
                    spacing: Theme.space.xs

                    Text {
                        text: qsTr("Spotlight")
                        font: Theme.font.groupTitle
                        color: Theme.colors.textTertiary
                    }

                    Item {
                        width: parent.width
                        readonly property real cardSize: 120 * Theme.scale
                        height: cardSize + Theme.space.sm + Theme.font.bodyStrong.pixelSize * 1.4
                                + Theme.font.caption.pixelSize * 1.4 + Theme.space.sm

                        Item {
                            id: spotlightClip
                            readonly property real padY: 10 * Theme.scale
                            readonly property real padX: 8 * Theme.scale
                            anchors.fill: parent
                            anchors.topMargin: -padY
                            anchors.bottomMargin: -padY
                            anchors.leftMargin: -padX
                            anchors.rightMargin: -padX
                            clip: true

                            ListView {
                                id: spotlightList
                                readonly property real cardSize: parent.parent.cardSize
                                anchors.fill: parent
                                anchors.topMargin: spotlightClip.padY
                                anchors.bottomMargin: spotlightClip.padY
                                anchors.leftMargin: spotlightClip.padX
                                anchors.rightMargin: spotlightClip.padX
                                orientation: ListView.Horizontal
                                spacing: Theme.space.md
                                clip: false
                                boundsBehavior: Flickable.StopAtBounds
                                SmoothScroll.enabled: true
                                SmoothScroll.orientation: Qt.Horizontal
                                SmoothScroll.scale: Theme.scale
                                SmoothScroll.animated: Theme.motion.fast > 0
                                model: root.detail ? root.detail.spotlight : null
                                delegate: Card {
                                    id: spotCard
                                    width: spotlightList.cardSize
                                    coverSize: spotlightList.cardSize
                                    canLike: kind === "track" && (localOnly || (Account.signedIn && itemId > 0))
                                    liked: canLike && Catalog.likedRevision >= 0 && Catalog.isLiked(itemId)
                                    onActivated: {
                                        if (kind === "track")
                                            Player.playCollection(root.detail.spotlight, index, root.detail.username)
                                        else if (kind === "playlist")
                                            Window.window.openPlaylist(itemId)
                                        else if (kind === "user")
                                            Window.window.openUser(itemId)
                                    }
                                    onPlayRequested: {
                                        if (kind === "track" || kind === "playlist")
                                            Player.playCollection(root.detail.spotlight, index, root.detail.username)
                                        else if (kind === "user")
                                            Window.window.openUser(itemId)
                                    }
                                    onLikeRequested: Catalog.toggleLike(itemId)
                                    onMenuRequested: point => Window.window.showCollectionMenu(
                                                         root.detail.spotlight, index, root.detail.username, spotCard, point)
                                }
                            }
                        }
                    }
                }

                // --- Profile tabs & in-list search ------------------------------------------------
                Flow {
                    width: parent.width
                    spacing: Theme.space.md

                    ProfileTabBar {
                        id: tabBar
                        width: Math.min(totalTabsWidth, parent.width)
                        currentId: root.tab
                        tabs: [
                            { id: "all", label: qsTr("All") },
                            { id: "popular", label: qsTr("Popular") },
                            { id: "tracks", label: qsTr("Tracks") },
                            { id: "albums", label: qsTr("Albums") },
                            { id: "playlists", label: qsTr("Playlists") },
                            { id: "reposts", label: qsTr("Reposts") },
                            { id: "likes", label: qsTr("Likes") },
                            { id: "following", label: qsTr("Following") },
                            { id: "followers", label: qsTr("Followers") }
                        ]
                        onActivated: id => root.tab = id
                    }

                    FilterField {
                        width: Math.min(implicitWidth, parent.width)
                        visible: (root.activeSource !== null && root.activeSource.count > 1) || listFilter.active
                        filter: listFilter
                        prompt: root.filterPrompt
                        onSummoned: collection.scrollToStart()
                    }
                }
            }
        }
    }

    component StatChip: Item {
        id: chip
        property string label
        property var value
        property string targetTab
        property real chipRadius: Theme.radius.sm
        readonly property bool active: root.tab === targetTab
        readonly property real corner: Math.min(height / 2, chipRadius)
        visible: value !== undefined
        width: visible ? Math.max(76 * Theme.scale, chipCol.implicitWidth + Theme.space.md * 2) : 0
        height: visible ? chipCol.implicitHeight + Theme.space.xs * 2 : 0
        Accessible.role: Accessible.Button
        Accessible.name: Format.revision >= 0 && value !== undefined
                         ? qsTr("%1: %2").arg(label, Format.count(value)) : label

        Rectangle {
            anchors.fill: parent
            radius: chip.corner
            visible: chip.active
            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                           Theme.dark ? 0.22 : 0.14)
            border.width: Theme.space.hairline
            border.color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.5)
        }
        StateLayer {
            radius: chip.corner
            hovered: chipArea.containsMouse
            pressed: chipArea.pressed
        }
        Column {
            id: chipCol
            anchors.centerIn: parent
            spacing: 2 * Theme.scale
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: Format.revision >= 0 && chip.value !== undefined ? Format.count(chip.value) : ""
                font: Theme.font.subtitle
                color: chip.active ? Theme.colors.accentText : Theme.colors.textPrimary
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: chip.label
                font: Theme.font.caption
                color: chip.active ? Theme.colors.textPrimary : Theme.colors.textTertiary
            }
        }
        MouseArea {
            id: chipArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.tab = chip.targetTab
        }
    }

    component ProfileTabBar: FocusScope {
        id: bar
        property var tabs: []
        property string currentId
        signal activated(string id)

        readonly property int currentIndex: {
            for (let i = 0; i < tabs.length; ++i)
                if (tabs[i].id === currentId) return i
            return -1
        }
        readonly property real inset: 3 * Theme.scale
        readonly property var tabWidths: tabs.map(t => Math.ceil(tabMetrics.advanceWidth(t.label)) + Theme.space.md * 2)
        readonly property real totalTabsWidth: tabWidths.reduce((a, b) => a + b, 0) + inset * 2
        readonly property real pillX: {
            let x = inset
            for (let i = 0; i < currentIndex; ++i) x += tabWidths[i]
            return x
        }
        readonly property real pillWidth: currentIndex >= 0 ? tabWidths[currentIndex] : 0

        function revealCurrent() {
            if (currentIndex < 0 || tabFlick.width <= 0)
                return
            const left = pillX - inset
            const right = pillX + pillWidth + inset
            const maxX = Math.max(0, tabFlick.contentWidth - tabFlick.width)
            if (left < tabFlick.contentX)
                tabFlick.contentX = Math.max(0, left)
            else if (right > tabFlick.contentX + tabFlick.width)
                tabFlick.contentX = Math.min(maxX, right - tabFlick.width)
        }

        onCurrentIndexChanged: revealCurrent()

        FontMetrics {
            id: tabMetrics
            font: Theme.font.label
        }

        implicitHeight: Theme.space.controlHeight - 4 * Theme.scale
        height: implicitHeight
        activeFocusOnTab: true
        Accessible.role: Accessible.PageTabList

        Keys.onLeftPressed: if (currentIndex > 0) activated(tabs[currentIndex - 1].id)
        Keys.onRightPressed: if (currentIndex >= 0 && currentIndex + 1 < tabs.length) activated(tabs[currentIndex + 1].id)

        Flickable {
            id: tabFlick
            objectName: "profileTabFlick"
            readonly property real glowPad: 20 * Theme.scale
            readonly property bool overflows: trackItem.width > bar.width
            anchors.fill: parent
            anchors.topMargin: -glowPad
            anchors.bottomMargin: -glowPad
            contentWidth: trackItem.width
            contentHeight: height
            // Only clip when the tabs actually overflow a narrow window; `glowPad` keeps the active pill's glow
            // unclipped vertically at every width.
            clip: overflows
            interactive: overflows
            boundsBehavior: Flickable.StopAtBounds
            flickableDirection: Flickable.HorizontalFlick
            SmoothScroll.enabled: overflows
            SmoothScroll.orientation: Qt.Horizontal
            SmoothScroll.scale: Theme.scale
            SmoothScroll.animated: Theme.motion.fast > 0

            Item {
                id: trackItem
                y: tabFlick.glowPad
                width: bar.totalTabsWidth
                height: bar.height

                Rectangle {
                    id: tabTrack
                    anchors.fill: parent
                    radius: Math.min(Theme.radius.button, height / 2)
                    color: Theme.dark ? Qt.rgba(0, 0, 0, 0.22) : Qt.rgba(0, 0, 0, 0.055)
                    border.width: Theme.space.hairline
                    border.color: Theme.dark ? Qt.rgba(1, 1, 1, 0.09) : Qt.rgba(0, 0, 0, 0.08)
                }

                Item {
                    visible: bar.currentIndex >= 0 && width > 0
                    x: bar.pillX
                    y: bar.inset
                    width: bar.pillWidth
                    height: bar.height - bar.inset * 2
                    Behavior on x { NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard } }
                    Behavior on width { NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard } }

                    Shadow {
                        anchors.fill: parent
                        z: -2
                        active: Graphics.hardware && !Theme.glass.flat
                        radius: tabPillFill.radius
                        blur: 10 * Theme.scale
                        spread: -2 * Theme.scale
                        offsetY: 2 * Theme.scale
                        color: Theme.dark ? Qt.rgba(0, 0, 0, 0.32) : Qt.rgba(0, 0, 0, 0.10)
                    }
                    Shadow {
                        anchors.fill: parent
                        z: -1
                        radius: tabPillFill.radius
                        blur: 18 * Theme.scale
                        spread: -6 * Theme.scale
                        color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                       Theme.glass.glowControls ? Theme.glass.glow * 0.65 : 0)
                    }
                    Rectangle {
                        id: tabPillFill
                        anchors.fill: parent
                        radius: Math.max(0, tabTrack.radius - bar.inset)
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
                        radius: tabPillFill.radius
                        reach: height * 0.5
                        visible: !Theme.glass.flat
                        color: Theme.dark ? Qt.rgba(1, 1, 1, 0.24) : Qt.rgba(1, 1, 1, 0.95)
                    }
                }

                Row {
                    x: bar.inset
                    anchors.verticalCenter: parent.verticalCenter
                    Repeater {
                        model: bar.tabs
                        delegate: Item {
                            id: tabItem
                            required property var modelData
                            required property int index
                            readonly property bool selected: index === bar.currentIndex
                            width: bar.tabWidths[index] || 0
                            height: bar.height - bar.inset * 2
                            Accessible.role: Accessible.PageTab
                            Accessible.name: modelData.label
                            Accessible.checked: selected

                            Text {
                                anchors.centerIn: parent
                                text: tabItem.modelData.label
                                font: Theme.font.label
                                color: tabItem.selected ? Theme.colors.textPrimary
                                                        : (tabArea.containsMouse ? Theme.colors.textPrimary
                                                                                 : Theme.colors.textSecondary)
                            }
                            MouseArea {
                                id: tabArea
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: bar.activated(tabItem.modelData.id)
                            }
                        }
                    }
                }
            }
        }

        FocusRing {
            target: bar
            targetRadius: Math.min(Theme.radius.button, bar.height / 2)
            visible: bar.activeFocus
        }
    }
}
