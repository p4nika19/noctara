import QtQuick
import QtQuick.Window
import Noctara
import "../components"
import "network"

// Settings: category list + search on the left, generated rows on the right.
Item {
    id: root

    property string category: "general"
    signal categoryRequested(string id)
    readonly property bool searching: SettingsUi.searchText.trim().length > 0
    readonly property bool playbackSettingsShown: root.visible && !root.searching && root.category === "playback"
    property bool _castDiscoveryWatching: false
    onPlaybackSettingsShownChanged: syncCastDiscovery()
    Component.onCompleted: syncCastDiscovery()
    Component.onDestruction: {
        if (_castDiscoveryWatching) {
            _castDiscoveryWatching = false
            if (typeof Cast.endDiscovery === "function")
                Cast.endDiscovery()
        }
    }
    function syncCastDiscovery() {
        if (playbackSettingsShown && !_castDiscoveryWatching) {
            _castDiscoveryWatching = true
            if (typeof Cast.beginDiscovery === "function")
                Cast.beginDiscovery()
        } else if (!playbackSettingsShown && _castDiscoveryWatching) {
            _castDiscoveryWatching = false
            if (typeof Cast.endDiscovery === "function")
                Cast.endDiscovery()
        }
    }
    readonly property var currentCategory: SettingsUi.categories.find(c => c.id === root.category) || null
    // Clip margins inside `content` keep the scrollbar at the same place while giving panels and glowing controls
    // room to fade cleanly toward the glass borders instead of clipping against the pane's content edge.
    readonly property real paneLeft: Math.max(Theme.space.xl, content.cornerInset)
    readonly property real paneRight: Math.max(Theme.space.lg, content.cornerInset)
    // Controls that belong to a particular setting and are shown right under its row.
    readonly property var rowExtensions: ({
        "network.dns.mode": dnsTools,
        "network.proxy.mode": connectionTools,
        "network.proxy.port": proxyCredentials,
        "playback.protected.enabled": protectedTools,
    })

    // A category whose rows are all advanced leaves the sidebar when advanced settings are hidden.
    Connections {
        target: SettingsUi
        function onCategoriesChanged() {
            if (!SettingsUi.categories.some(c => c.id === root.category))
                root.categoryRequested("general")
        }
    }

    GlassPanel {
        id: sidebar
        level: 1
        liquid: true
        radius: Theme.radius.lg
        width: 260 * Theme.scale
        anchors.top: parent.top
        anchors.bottom: parent.bottom

        TextField {
            id: search
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: Math.max(Theme.space.md, sidebar.cornerInset)
            iconName: "search"
            clearable: true
            clearText: qsTr("Clear the search")
            dismissOnOutsideClick: true
            placeholderText: qsTr("Search settings")
            onTextEdited: SettingsUi.searchText = text
            onCleared: {
                SettingsUi.searchText = ""
                text = ""
            }
            onActiveFocusChanged: if (!activeFocus) deselect()
            function syncText() {
                if (text !== SettingsUi.searchText)
                    text = SettingsUi.searchText
            }
            Component.onCompleted: syncText()
            Connections {
                target: SettingsUi
                function onSearchTextChanged() { search.syncText() }
            }
            Connections {
                target: search.Window.window
                ignoreUnknownSignals: true
                function onPageChanged() { search.focus = false }
                function onDetailChanged() { search.focus = false }
            }
            Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape
            Keys.onEscapePressed: event => {
                focus = false
                event.accepted = true
            }
        }

        // Vertical clip only: horizontal bleed lets the selected category's accent glow fade naturally past the
        // sidebar border (matching NavRail) while keeping wheel/click hit-testing inside the sidebar.
        Item {
            id: categoriesClip
            objectName: "settingsCategoriesClip"
            anchors.top: search.bottom
            anchors.bottom: advanced.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: -Theme.space.xl
            anchors.rightMargin: -Theme.space.xl
            clip: true

            ListView {
                id: categories
                anchors.fill: parent
                anchors.leftMargin: Theme.space.xl
                anchors.rightMargin: Theme.space.xl
                topMargin: Theme.space.sm + Theme.space.xs
                bottomMargin: Theme.space.xl
                clip: false
                boundsBehavior: Flickable.StopAtBounds
                SmoothScroll.enabled: true
                SmoothScroll.scale: Theme.scale
                SmoothScroll.animated: Theme.motion.fast > 0
                model: SettingsUi.categories
                spacing: Theme.space.xxs
                keyNavigationEnabled: true
                activeFocusOnTab: true
                Accessible.role: Accessible.List
                Accessible.name: qsTr("Settings categories")

                delegate: Item {
                    id: entry
                    required property var modelData
                    readonly property bool selected: !root.searching && root.category === modelData.id
                    width: ListView.view ? ListView.view.width : 0
                    height: Theme.space.controlHeight + Theme.space.xxs
                    Accessible.role: Accessible.ListItem
                    Accessible.name: modelData.label
                    Accessible.selected: selected

                    Item {
                        id: inner
                        anchors.fill: parent
                        anchors.leftMargin: Theme.space.sm
                        anchors.rightMargin: Theme.space.sm

                        // Same lit-glass treatment as the active navigation item.
                        Shadow {
                            anchors.fill: parent
                            z: -1
                            radius: highlight.radius
                            blur: 30 * Theme.scale
                            spread: -10 * Theme.scale
                            offsetY: 8 * Theme.scale
                            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                           entry.selected && Theme.glass.glowControls && !Theme.glass.flat
                                               ? Theme.glass.glow * 0.9 : 0)
                        }
                        Rectangle {
                            id: highlight
                            anchors.fill: parent
                            radius: Math.min(Theme.radius.button, height / 2)
                            visible: entry.selected
                            color: Theme.dark ? Qt.rgba(1, 1, 1, 0.105) : Qt.rgba(1, 1, 1, 0.90)
                            border.width: Theme.space.hairline
                            border.color: Theme.dark ? Qt.rgba(1, 1, 1, 0.16)
                                                     : Qt.rgba(0, 0, 0, 0.08)
                        }
                        Loader {
                            anchors.fill: parent
                            active: entry.selected && !Theme.glass.flat
                            sourceComponent: RimLight {
                                radius: highlight.radius
                                reach: height * 0.5
                                color: Theme.dark ? Qt.rgba(1, 1, 1, 0.28) : Qt.rgba(1, 1, 1, 0.96)
                            }
                        }
                        StateLayer {
                            radius: Math.min(Theme.radius.button, height / 2)
                            hovered: area.containsMouse && !entry.selected
                            pressed: area.pressed
                        }
                        Row {
                            anchors.verticalCenter: parent.verticalCenter
                            x: Theme.space.md
                            spacing: Theme.space.md
                            Icon {
                                anchors.verticalCenter: parent.verticalCenter
                                name: entry.modelData.icon
                                size: Theme.space.iconSizeSmall
                                color: entry.selected ? Theme.targetColors.accent : Theme.targetColors.iconSecondary
                            }
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                width: inner.width - Theme.space.iconSizeSmall - Theme.space.md * 3
                                text: entry.modelData.label
                                font: Theme.font.bodyStrong
                                color: entry.selected ? Theme.colors.textPrimary : Theme.colors.textSecondary
                                elide: Text.ElideRight
                            }
                        }
                        MouseArea {
                            id: area
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                SettingsUi.searchText = ""
                                root.categoryRequested(entry.modelData.id)
                            }
                        }
                    }
                }
            }
        }

        Row {
            id: advanced
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: Math.max(Theme.space.md, sidebar.cornerInset)
            spacing: Theme.space.sm
            Text {
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - advancedSwitch.width - parent.spacing
                text: qsTr("Show advanced settings")
                font: Theme.font.label
                color: Theme.colors.textSecondary
                wrapMode: Text.Wrap
            }
            Switch {
                id: advancedSwitch
                checked: SettingsUi.showAdvanced
                Accessible.name: qsTr("Show advanced settings")
                onToggled: SettingsUi.showAdvanced = checked
            }
        }
    }

    GlassPanel {
        id: content
        level: 0
        radius: Theme.radius.lg
        anchors.left: sidebar.right
        anchors.leftMargin: Theme.space.lg
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom

        Item {
            id: header
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: Math.max(Theme.space.xl, content.cornerInset)
            height: Math.max(title.implicitHeight, resetPage.implicitHeight)

            Text {
                id: title
                anchors.left: parent.left
                anchors.right: resetPage.left
                anchors.verticalCenter: parent.verticalCenter
                text: root.searching ? qsTr("Search results") : (root.currentCategory ? root.currentCategory.label : "")
                font: Theme.font.headline
                color: Theme.colors.textPrimary
                // Long titles (Russian) shrink to fit before they are elided, never break mid-word.
                fontSizeMode: Text.HorizontalFit
                minimumPixelSize: Theme.font.title.pixelSize
                elide: Text.ElideRight
                Accessible.role: Accessible.Heading
            }
            Button {
                id: resetPage
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                visible: !root.searching && root.category !== "about" && root.category !== "accounts"
                iconName: "rotate-ccw"
                text: qsTr("Reset page")
                onClicked: SettingsUi.resetCategory(root.category)
            }
        }

        GlassPanel {
            id: restartBanner
            visible: SettingsUi.restartPending
            level: 2
            radius: Theme.radius.md
            anchors.top: header.bottom
            anchors.topMargin: Theme.space.md
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: Theme.space.xl
            anchors.rightMargin: Theme.space.xl
            height: visible ? Math.max(bannerText.implicitHeight, restartButton.implicitHeight) + Theme.space.md * 2 : 0
            Text {
                id: bannerText
                anchors.left: parent.left
                anchors.leftMargin: Theme.space.lg
                anchors.right: restartButton.left
                anchors.rightMargin: Theme.space.md
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Some changes take effect after Noctara restarts.")
                font: Theme.font.body
                color: Theme.colors.textPrimary
                wrapMode: Text.Wrap
            }
            Button {
                id: restartButton
                anchors.right: parent.right
                anchors.rightMargin: Theme.space.md
                anchors.verticalCenter: parent.verticalCenter
                variant: "primary"
                text: qsTr("Restart now")
                onClicked: App.restart()
            }
        }

        // Clips scrolled panes cleanly to the content panel while letting panel shadows and control glows fade
        // into the full left/right padding inside `content` instead of cutting off at the pane's content edge.
        Item {
            id: paneClip
            objectName: "settingsPaneClip"
            anchors.top: restartBanner.visible ? restartBanner.bottom : header.bottom
            anchors.topMargin: Theme.space.xs
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.bottomMargin: content.cornerInset
            clip: true

            Loader {
                anchors.fill: parent
                anchors.leftMargin: root.paneLeft
                anchors.rightMargin: root.paneRight
                sourceComponent: root.searching ? rows
                               : root.category === "about" ? about
                               : root.category === "accounts" ? accounts : rows
            }
        }

        Component {
            id: rows
            ListView {
                id: list
                clip: false
                reuseItems: true
                cacheBuffer: 400
                boundsBehavior: Flickable.StopAtBounds
                SmoothScroll.enabled: true
                SmoothScroll.scale: Theme.scale
                SmoothScroll.animated: Theme.motion.fast > 0
                topMargin: Theme.space.sm
                rightMargin: Theme.space.md
                bottomMargin: Theme.space.xl
                model: root.searching ? SettingsUi.searchResults : SettingsUi.page(root.category)
                ScrollBar.vertical: ScrollBar {}
                header: Loader {
                    property real previousHeight: 0
                    width: list.width - list.rightMargin
                    // Explicit: an unloaded Loader keeps the size of its last item, which left the Appearance
                    // header's height as an empty band at the top of the next page.
                    height: item ? item.implicitHeight : 0
                    // A header that grows after loading (status arriving) moves the list's origin; a list that
                    // was at the top stays at the top instead of showing the header cut off.
                    onHeightChanged: {
                        const grown = height - previousHeight
                        previousHeight = height
                        if (Math.abs(list.contentY - (list.originY + grown)) < 1)
                            list.contentY = list.originY
                    }
                    active: root.visible && !root.searching
                            && (root.category === "appearance" || root.category === "performance"
                                || root.category === "network" || root.category === "storage")
                    sourceComponent: root.category === "appearance" ? appearanceHeader
                                   : root.category === "network" ? networkHeader
                                   : root.category === "storage" ? storageHeader : performanceHeader
                }
                footer: Loader {
                    width: list.width - list.rightMargin
                    height: item ? item.implicitHeight : 0
                    active: root.visible && !root.searching && root.category === "network"
                    sourceComponent: networkDiagnostics
                }
                delegate: SettingsRow {
                    showCategory: root.searching
                    extension: root.rowExtensions[key] || null
                    headerShownAbove: !root.searching && root.category === "appearance" ? "appearance.theme" : ""
                    width: list.width - list.rightMargin
                }
                Text {
                    anchors.centerIn: parent
                    visible: root.searching && list.count === 0
                    text: qsTr("No settings match “%1”.").arg(SettingsUi.searchText)
                    font: Theme.font.body
                    color: Theme.colors.textSecondary
                }
            }
        }
        Component {
            id: about
            AboutPane {}
        }
        Component {
            id: accounts
            AccountsPane {}
        }
        Component {
            id: appearanceHeader
            AppearanceHeader {}
        }
        Component {
            id: performanceHeader
            PerformanceHeader {}
        }
        Component {
            id: networkHeader
            NetworkHeader {}
        }
        Component {
            id: storageHeader
            StorageHeader {}
        }
        Component {
            id: networkDiagnostics
            NetworkDiagnostics {}
        }
        Component {
            id: dnsTools
            DnsTools {}
        }
        Component {
            id: connectionTools
            ConnectionTools {}
        }
        Component {
            id: proxyCredentials
            ProxyCredentials {}
        }
        Component {
            id: protectedTools
            ProtectedTools {}
        }
    }
}
