import QtQuick
import QtQuick.Window
import Noctara
import "../components"

// A playlist or album: large cover, title, owner and facts, the actions, and its tracks.
Item {
    id: root

    required property PlaylistDetail detail
    property real topInset: 0
    property real topOverhang: 0
    readonly property string kindLabel: detail && detail.album
        ? (detail.setType === "ep" ? qsTr("EP") : detail.setType === "single" ? qsTr("Single")
                                                : detail.setType === "compilation" ? qsTr("Compilation") : qsTr("Album"))
        : qsTr("Playlist")

    // The search within the playlist's tracks; another playlist in the same page starts without one.
    CollectionFilter {
        id: listFilter
        source: root.detail ? root.detail.tracks : null
    }
    onDetailChanged: listFilter.text = ""

    CollectionView {
        id: tracksView
        anchors.fill: parent
        topInset: root.topInset
        topOverhang: root.topOverhang
        model: listFilter.model
        context: root.detail ? root.detail.title : ""
        emptyText: listFilter.active ? qsTr("No tracks in this playlist match “%1”.").arg(listFilter.text.trim())
                   : root.detail && root.detail.errorCode >= 0 ? Format.error(root.detail.errorCode)
                   : (!root.detail || root.detail.loading ? "" : qsTr("This playlist has no tracks."))
        header: Item {
            width: parent ? parent.width : 0
            height: headerCol.height + Theme.space.xl
            Column {
                id: headerCol
                width: parent.width
                spacing: Theme.space.lg

                Row {
                    id: headerRow
                    width: parent.width
                    spacing: Theme.space.xl
                    Item {
                        id: coverBox
                        objectName: "playlistCoverBox"
                        width: Math.min(220 * Theme.scale, parent.width * 0.3)
                        height: width
                        Shadow {
                            anchors.fill: parent
                            z: -1
                            radius: playlistCover.cornerRadius
                            blur: 60 * Theme.scale
                            offsetY: 20 * Theme.scale
                            spread: -8 * Theme.scale
                            color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                           Theme.glass.glowCover && !Theme.glass.flat ? Theme.glass.glow * 0.9 : 0)
                        }
                        CoverArt {
                            id: playlistCover
                            anchors.fill: parent
                            radius: Theme.radius.lg
                            source: root.detail ? root.detail.artwork : ""
                        }
                    }
                    Column {
                        width: parent.width - coverBox.width - parent.spacing
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.space.sm
                        Text {
                            text: root.kindLabel
                            font: Theme.font.eyebrow
                            color: Theme.colors.textTertiary
                        }
                        SelectableText {
                            objectName: "playlistTitleText"
                            width: parent.width
                            text: root.detail ? root.detail.title : ""
                            font: Theme.font.headline
                            color: Theme.colors.textPrimary
                            maxLines: 3
                            accessibleRole: Accessible.Heading
                        }
                        SelectableText {
                            objectName: "playlistOwnerText"
                            width: parent.width
                            text: root.detail ? root.detail.owner : ""
                            font: Theme.font.bodyStrong
                            color: Theme.colors.textSecondary
                            clickable: root.detail !== null && root.detail.ownerId > 0
                            maxLines: 1
                            extraContextActions: root.detail && root.detail.ownerId > 0
                                ? [{ text: qsTr("Go to owner"), icon: "user",
                                     run: () => Window.window.openUser(root.detail.ownerId) }]
                                : []
                            onActivated: if (root.detail && root.detail.ownerId > 0) Window.window.openUser(root.detail.ownerId)
                        }
                        Text {
                            width: parent.width
                            text: Format.revision < 0 || !root.detail ? "" : [
                                root.detail.trackCount > 0 ? qsTr("%n track(s)", "", root.detail.trackCount) : "",
                                root.detail.duration > 0 ? Format.duration(root.detail.duration) : "",
                                root.detail.likes !== undefined ? qsTr("%1 likes").arg(Format.count(root.detail.likes)) : "",
                                root.detail.published && !isNaN(root.detail.published) ? Format.date(root.detail.published) : ""
                            ].filter(s => s.length > 0).join(" · ")
                            font: Theme.font.caption
                            color: Theme.colors.textTertiary
                            elide: Text.ElideRight
                        }
                        Flow {
                            width: parent.width
                            spacing: Theme.space.sm
                            topPadding: Theme.space.sm
                            Button {
                                variant: "primary"
                                iconName: "play"
                                text: qsTr("Play")
                                enabled: (listFilter.model ? listFilter.model.count : 0) > 0
                                onClicked: if (root.detail) Player.playCollection(listFilter.model, 0, root.detail.title)
                            }
                            IconButton {
                                iconName: "shuffle"
                                text: qsTr("Shuffle")
                                enabled: (listFilter.model ? listFilter.model.count : 0) > 0
                                onClicked: if (root.detail) Player.shufflePlay(listFilter.model, root.detail.title)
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
                                onClicked: if (root.detail) {
                                    App.copyText(root.detail.permalink)
                                    App.showToast("info", qsTr("Link copied."), "", "")
                                }
                            }
                            FilterField {
                                width: Math.min(implicitWidth, parent.width)
                                visible: (root.detail && root.detail.tracks ? root.detail.tracks.count > 1 : false) || listFilter.active
                                filter: listFilter
                                prompt: qsTr("Search in this playlist")
                                onSummoned: tracksView.scrollToStart()
                            }
                        }
                    }
                }

                SelectableText {
                    id: playlistDescription
                    objectName: "playlistDescriptionText"
                    property bool expanded: false
                    width: parent.width
                    visible: root.detail !== null && root.detail.description.trim().length > 0
                    text: root.detail ? root.detail.description.trim() : ""
                    font: Theme.font.body
                    color: Theme.colors.textSecondary
                    maxLines: expanded ? 0 : 4
                }
                Text {
                    visible: playlistDescription.visible && (playlistDescription.truncated || playlistDescription.expanded)
                    text: playlistDescription.expanded ? qsTr("Show less") : qsTr("Show more")
                    font: Theme.font.label
                    color: moreArea.containsMouse ? Theme.colors.accent : Theme.colors.textTertiary
                    MouseArea {
                        id: moreArea
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: playlistDescription.expanded = !playlistDescription.expanded
                    }
                }
            }
        }
    }
}
