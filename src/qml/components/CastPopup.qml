import QtQuick
import QtQuick.Templates as T
import Noctara

// Floating glass popover for selecting, controlling and disconnecting Google Cast and DLNA/UPnP devices.
T.Popup {
    id: popup

    property Item anchorItem: null
    property bool openBelow: false

    readonly property real pad: Math.max(Theme.space.md, bg.cornerInset)
    readonly property real innerRadius: Math.max(0, bg.radius - pad)

    function iconForKind(kind) {
        if (kind === "speaker")
            return "speaker"
        if (kind === "group")
            return "radio"
        return "tv"
    }

    function openNear(anchor, below) {
        anchorItem = anchor
        openBelow = below
        reposition()
        open()
    }

    function openDlnaInfo(buttonItem) {
        const overlay = dlnaInfoPopup.parent
        if (!overlay || !buttonItem)
            return
        const pos = buttonItem.mapToItem(overlay, buttonItem.width / 2, 0)
        const w = dlnaInfoPopup.implicitWidth
        const h = dlnaInfoPopup.implicitHeight
        const margin = Theme.space.sm
        const gap = Theme.space.xs
        dlnaInfoPopup.x = Math.max(margin, Math.min(pos.x - w / 2, overlay.width - w - margin))
        const aboveY = pos.y - h - gap
        const belowY = pos.y + buttonItem.height + gap
        dlnaInfoPopup.y = aboveY >= margin ? aboveY : Math.min(belowY, overlay.height - h - margin)
        dlnaInfoPopup.open()
    }

    function reposition() {
        const overlay = popup.parent
        if (!overlay || !anchorItem)
            return
        const pos = anchorItem.mapToItem(overlay, anchorItem.width / 2, 0)
        const w = popup.implicitWidth
        const h = popup.implicitHeight
        const margin = Theme.space.sm
        const gap = Theme.space.sm
        popup.x = Math.max(margin, Math.min(pos.x - w / 2, overlay.width - w - margin))
        const desiredY = openBelow ? (pos.y + anchorItem.height + gap) : (pos.y - h - gap)
        popup.y = Math.max(margin, Math.min(desiredY, overlay.height - h - margin))
    }

    parent: T.Overlay.overlay
    modal: false
    focus: true
    closePolicy: T.Popup.CloseOnEscape | T.Popup.CloseOnPressOutside
    leftPadding: pad
    rightPadding: pad
    topPadding: pad
    bottomPadding: pad
    implicitWidth: Math.round(356 * Theme.scale)
    implicitHeight: Math.min(Math.round(500 * Theme.scale), contentColumn.implicitHeight + topPadding + bottomPadding)

    property bool _discoveryWatching: false
    onVisibleChanged: {
        if (visible && !_discoveryWatching) {
            _discoveryWatching = true
            if (typeof Cast.beginDiscovery === "function")
                Cast.beginDiscovery()
        } else if (!visible && _discoveryWatching) {
            _discoveryWatching = false
            if (typeof Cast.endDiscovery === "function")
                Cast.endDiscovery()
        }
    }
    Component.onDestruction: {
        if (_discoveryWatching) {
            _discoveryWatching = false
            if (typeof Cast.endDiscovery === "function")
                Cast.endDiscovery()
        }
    }

    onImplicitHeightChanged: if (visible) reposition()
    onClosed: if (dlnaInfoPopup.visible) dlnaInfoPopup.close()

    background: GlassPanel {
        id: bg
        level: 2
        liquid: true
        radius: Theme.radius.lg
    }

    enter: Transition {
        NumberAnimation { property: "opacity"; from: 0; to: 1; duration: Theme.motion.fast }
        NumberAnimation {
            property: "scale"
            from: 0.95
            to: 1
            duration: Theme.motion.normal
            easing.type: Theme.motion.easingStandard
        }
    }
    exit: Transition {
        NumberAnimation { property: "opacity"; from: 1; to: 0; duration: Math.round(Theme.motion.fast / 2) }
    }

    // Minimalistic protocol badge ("Google Cast" or "DLNA" + info icon button).
    component ProtocolBadge: Row {
        id: badgeRoot
        property string protocol: "cast"
        readonly property bool isDlna: protocol === "dlna"
        spacing: Theme.space.xxs

        Rectangle {
            anchors.verticalCenter: parent.verticalCenter
            height: Math.round(18 * Theme.scale)
            width: badgeLabel.implicitWidth + Theme.space.sm * 1.5
            radius: height / 2
            color: badgeRoot.isDlna
                   ? Theme.colors.surfaceRaised
                   : Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.16)
            border.width: Theme.space.hairline
            border.color: badgeRoot.isDlna
                          ? Theme.colors.edge
                          : Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.36)

            Text {
                id: badgeLabel
                anchors.centerIn: parent
                text: badgeRoot.isDlna ? "DLNA" : "Google Cast"
                font.family: Theme.font.caption.family
                font.pixelSize: Math.max(9, Math.round(Theme.font.caption.pixelSize * 0.88))
                font.weight: Font.Medium
                color: badgeRoot.isDlna ? Theme.colors.textSecondary : Theme.colors.accentText
                textFormat: Text.PlainText
            }
        }

        Item {
            id: infoTrigger
            visible: badgeRoot.isDlna
            anchors.verticalCenter: parent.verticalCenter
            width: visible ? Math.round(20 * Theme.scale) : 0
            height: Math.round(20 * Theme.scale)

            Rectangle {
                anchors.fill: parent
                radius: width / 2
                color: infoMouse.containsMouse ? Theme.colors.surfaceRaised : "transparent"
            }
            Icon {
                anchors.centerIn: parent
                name: "info"
                size: Math.round(13 * Theme.scale)
                color: infoMouse.containsMouse ? Theme.targetColors.accent : Theme.targetColors.iconSecondary
            }
            MouseArea {
                id: infoMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: mouse => {
                    mouse.accepted = true
                    popup.openDlnaInfo(infoTrigger)
                }
            }
        }
    }

    contentItem: Column {
        id: contentColumn
        width: popup.availableWidth
        spacing: Theme.space.md

        // Header
        Row {
            width: parent.width
            spacing: Theme.space.sm

            Icon {
                anchors.verticalCenter: parent.verticalCenter
                name: "cast"
                size: Theme.space.iconSizeSmall
                color: Cast.connected ? Theme.targetColors.accent : Theme.targetColors.iconPrimary
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - Theme.space.iconSizeSmall - refreshBtn.width - Theme.space.sm * 2
                text: qsTr("Cast to device")
                font: Theme.font.bodyStrong
                color: Theme.colors.textPrimary
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
            IconButton {
                id: refreshBtn
                anchors.verticalCenter: parent.verticalCenter
                width: Theme.space.controlHeightSmall
                height: width
                material: "flat"
                iconSize: Theme.space.iconSizeSmall
                iconName: "refresh-cw"
                text: qsTr("Scan again")
                onClicked: Cast.refresh()
            }
        }

        // Active device card (connected)
        Rectangle {
            visible: Cast.connected
            width: parent.width
            height: visible ? activeCol.implicitHeight + Theme.space.md * 2 : 0
            radius: Math.min(height / 2, popup.innerRadius)
            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.14)
            border.width: Theme.space.hairline
            border.color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.35)

            Column {
                id: activeCol
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: Theme.space.md
                spacing: Theme.space.sm

                Row {
                    width: parent.width
                    spacing: Theme.space.sm

                    Icon {
                        anchors.verticalCenter: parent.verticalCenter
                        name: popup.iconForKind(Cast.deviceKind)
                        size: Theme.space.iconSize
                        color: Theme.targetColors.accent
                    }
                    Column {
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - Theme.space.iconSize - disconnectBtn.width - Theme.space.sm * 2
                        spacing: Theme.space.xxs
                        Text {
                            width: parent.width
                            text: Cast.deviceName
                            font: Theme.font.bodyStrong
                            color: Theme.colors.textPrimary
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                        }
                        Row {
                            width: parent.width
                            spacing: Theme.space.xs
                            ProtocolBadge {
                                anchors.verticalCenter: parent.verticalCenter
                                protocol: Cast.deviceProtocol
                            }
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(0, parent.width - parent.children[0].width - Theme.space.xs)
                                text: Cast.deviceModel
                                font: Theme.font.caption
                                color: Theme.colors.textSecondary
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                            }
                        }
                    }
                    Button {
                        id: disconnectBtn
                        anchors.verticalCenter: parent.verticalCenter
                        small: true
                        variant: "secondary"
                        text: qsTr("Disconnect")
                        onClicked: Cast.disconnectDevice()
                    }
                }

                // Device hardware volume control
                Row {
                    width: parent.width
                    spacing: Theme.space.xs

                    IconButton {
                        id: castMuteBtn
                        anchors.verticalCenter: parent.verticalCenter
                        width: Theme.space.controlHeightSmall
                        height: width
                        material: "flat"
                        iconSize: Theme.space.iconSizeSmall
                        iconName: Cast.deviceMuted || Cast.deviceVolume === 0
                                  ? "volume-x" : (Cast.deviceVolume < 0.5 ? "volume-1" : "volume-2")
                        text: Cast.deviceMuted ? qsTr("Unmute device") : qsTr("Mute device")
                        onClicked: Cast.toggleDeviceMute()
                    }
                    Slider {
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - castMuteBtn.width - Theme.space.xs
                        from: 0
                        to: 1
                        value: Cast.deviceMuted ? 0 : Cast.deviceVolume
                        Accessible.name: qsTr("Cast device volume")
                        onMoved: Cast.setDeviceVolume(value)
                    }
                }
            }
        }

        // Discovered devices list (scrollable if many devices are on the LAN)
        Flickable {
            width: parent.width
            height: Math.min(Math.round(240 * Theme.scale), deviceListCol.implicitHeight)
            contentWidth: width
            contentHeight: deviceListCol.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            SmoothScroll.enabled: true
            SmoothScroll.scale: Theme.scale
            SmoothScroll.animated: Theme.motion.fast > 0

            Column {
                id: deviceListCol
                width: parent.width
                spacing: Theme.space.xxs

                Repeater {
                    model: Cast.devices
                    delegate: Rectangle {
                        id: row
                        required property var modelData
                        readonly property bool isActive: modelData.connected === true
                        readonly property bool isConnecting: modelData.connecting === true

                        width: deviceListCol.width
                        height: Math.round(52 * Theme.scale)
                        radius: Math.min(height / 2, popup.innerRadius)
                        color: rowArea.containsMouse ? Theme.colors.surfaceRaised : "transparent"

                        MouseArea {
                            id: rowArea
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (row.isActive) {
                                    Cast.disconnectDevice()
                                } else {
                                    Cast.connectDevice(row.modelData.id)
                                }
                            }
                        }

                        Row {
                            anchors.fill: parent
                            anchors.leftMargin: Theme.space.sm
                            anchors.rightMargin: Theme.space.sm
                            spacing: Theme.space.sm

                            Icon {
                                anchors.verticalCenter: parent.verticalCenter
                                name: popup.iconForKind(row.modelData.kind)
                                size: Theme.space.iconSizeSmall
                                color: row.isActive ? Theme.targetColors.accent : Theme.targetColors.iconPrimary
                            }
                            Column {
                                anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(0, parent.width - Theme.space.iconSizeSmall - statusBadge.implicitWidth
                                                   - Theme.space.sm * 2)
                                spacing: 2
                                Text {
                                    width: parent.width
                                    text: row.modelData.name
                                    font: Theme.font.body
                                    color: row.isActive ? Theme.colors.accent : Theme.colors.textPrimary
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                }
                                Row {
                                    width: parent.width
                                    spacing: Theme.space.xs
                                    ProtocolBadge {
                                        id: rowBadge
                                        anchors.verticalCenter: parent.verticalCenter
                                        protocol: row.modelData.protocol || "cast"
                                    }
                                    Text {
                                        anchors.verticalCenter: parent.verticalCenter
                                        width: Math.max(0, parent.width - rowBadge.width - Theme.space.xs)
                                        text: row.modelData.address
                                        font: Theme.font.caption
                                        color: Theme.colors.textTertiary
                                        elide: Text.ElideRight
                                        textFormat: Text.PlainText
                                    }
                                }
                            }
                            Text {
                                id: statusBadge
                                anchors.verticalCenter: parent.verticalCenter
                                text: row.isActive ? qsTr("Connected")
                                                   : (row.isConnecting ? qsTr("Connecting…") : "")
                                font: Theme.font.caption
                                color: Theme.colors.accent
                                textFormat: Text.PlainText
                            }
                        }
                    }
                }

                // Empty state while scanning
                Text {
                    visible: Cast.devices.length === 0
                    width: parent.width
                    padding: Theme.space.sm
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    text: qsTr("No Cast or DLNA devices found yet. Make sure your TV or speaker is on the same network, or enter a Google Cast IP address below.")
                    font: Theme.font.caption
                    color: Theme.colors.textSecondary
                    textFormat: Text.PlainText
                }
            }
        }

        // Divider
        Rectangle {
            width: parent.width
            height: Theme.space.hairline
            color: Theme.colors.edge
        }

        // Manual IP / hostname entry (Google Cast)
        Row {
            width: parent.width
            spacing: Theme.space.xs

            TextField {
                id: manualInput
                width: parent.width - manualConnectBtn.implicitWidth - Theme.space.xs
                implicitHeight: Theme.space.controlHeightSmall
                placeholderText: qsTr("Cast IP address (e.g. 192.168.1.50)")
                onAccepted: {
                    if (text.trim().length > 0) {
                        Cast.connectManual(text)
                        text = ""
                    }
                }
            }
            Button {
                id: manualConnectBtn
                anchors.verticalCenter: parent.verticalCenter
                small: true
                variant: "primary"
                enabled: manualInput.text.trim().length > 0
                text: qsTr("Connect")
                onClicked: {
                    Cast.connectManual(manualInput.text)
                    manualInput.text = ""
                }
            }
        }
    }

    // Minimalistic glass popup explaining DLNA / UPnP protocol notes and limitations.
    T.Popup {
        id: dlnaInfoPopup
        objectName: "dlnaInfoPopup"
        parent: T.Overlay.overlay
        modal: false
        focus: true
        closePolicy: T.Popup.CloseOnEscape | T.Popup.CloseOnPressOutside
        readonly property real infoPad: Math.max(Theme.space.md, infoBg.cornerInset)
        leftPadding: infoPad
        rightPadding: infoPad
        topPadding: infoPad
        bottomPadding: infoPad
        implicitWidth: Math.round(300 * Theme.scale)
        implicitHeight: infoContent.implicitHeight + topPadding + bottomPadding

        background: GlassPanel {
            id: infoBg
            level: 2
            liquid: true
            radius: Theme.radius.md
        }

        enter: Transition {
            NumberAnimation { property: "opacity"; from: 0; to: 1; duration: Theme.motion.fast }
            NumberAnimation {
                property: "scale"
                from: 0.96
                to: 1
                duration: Theme.motion.fast
                easing.type: Theme.motion.easingStandard
            }
        }
        exit: Transition {
            NumberAnimation { property: "opacity"; from: 1; to: 0; duration: Math.round(Theme.motion.fast / 2) }
        }

        contentItem: Column {
            id: infoContent
            width: dlnaInfoPopup.availableWidth
            spacing: Theme.space.sm

            Row {
                width: parent.width
                spacing: Theme.space.xs
                Icon {
                    anchors.verticalCenter: parent.verticalCenter
                    name: "info"
                    size: Theme.space.iconSizeSmall
                    color: Theme.targetColors.accent
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - Theme.space.iconSizeSmall - infoCloseBtn.width - Theme.space.xs * 2
                    text: qsTr("About DLNA / UPnP")
                    font: Theme.font.bodyStrong
                    color: Theme.colors.textPrimary
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                }
                IconButton {
                    id: infoCloseBtn
                    anchors.verticalCenter: parent.verticalCenter
                    width: Math.round(24 * Theme.scale)
                    height: width
                    material: "flat"
                    iconSize: Math.round(14 * Theme.scale)
                    iconName: "x"
                    text: qsTr("Close")
                    onClicked: dlnaInfoPopup.close()
                }
            }

            Text {
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("• Protected (DRM) tracks cannot play over DLNA because the protocol lacks Widevine. They will play on this computer or be skipped according to your settings.")
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                textFormat: Text.PlainText
            }
            Text {
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("• Seeking, volume control and buffering delay depend on your TV or receiver model.")
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                textFormat: Text.PlainText
            }
            Text {
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("• Regular and local tracks stream from this computer over your local network.")
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                textFormat: Text.PlainText
            }
        }
    }
}
