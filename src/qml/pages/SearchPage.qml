import QtQuick
import Noctara
import "../components"

// Search across SoundCloud: a field, the kind of result, and a lazily paginated list. States: nothing typed yet,
// first page loading (skeleton rows), results, nothing found, and errors with a retry.
Item {
    id: root

    readonly property CollectionModel results: Catalog.searchResults
    readonly property bool hasQuery: Catalog.query.length > 0

    // The "search" shortcut: focus the field, ready to type over the last query.
    function focusField() {
        field.forceActiveFocus()
        field.selectAll()
    }

    Column {
        id: header
        width: parent.width
        spacing: Theme.space.lg

        Text {
            text: qsTr("Search")
            font: Theme.font.display
            color: Theme.colors.textPrimary
            Accessible.role: Accessible.Heading
        }

        TextField {
            id: field
            width: Math.min(parent.width, 560 * Theme.scale)
            iconName: "search"
            clearable: true
            clearText: qsTr("Clear the search")
            dismissOnOutsideClick: true
            placeholderText: qsTr("Tracks, playlists, albums and people")
            onTextEdited: Catalog.search(text, kinds.currentId)
            onCleared: {
                text = ""
                Catalog.search("", kinds.currentId)
            }
            Keys.onReturnPressed: {
                Catalog.search(field.text, kinds.currentId)
                Catalog.searchNow()
            }
            Keys.onEnterPressed: {
                Catalog.search(field.text, kinds.currentId)
                Catalog.searchNow()
            }
            Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape
            Keys.onEscapePressed: event => {
                focus = false
                event.accepted = true
            }
            Component.onCompleted: text = Catalog.query
            onActiveFocusChanged: if (!activeFocus) deselect()

            Connections {
                target: field.Window.window
                ignoreUnknownSignals: true
                function onPageChanged() { field.focus = false }
                function onDetailChanged() { field.focus = false }
            }
            Connections {
                target: Catalog
                ignoreUnknownSignals: true
                function onResolvedItemOpened(kind, id) {
                    if (!root.Window.window)
                        return
                    if (kind === "track")
                        root.Window.window.openTrack(id)
                    else if (kind === "playlist")
                        root.Window.window.openPlaylist(id)
                    else if (kind === "user")
                        root.Window.window.openUser(id)
                }
            }
        }

        SegmentedControl {
            id: kinds
            currentId: Catalog.searchKind
            model: [
                { id: "all", label: qsTr("All") },
                { id: "tracks", label: qsTr("Tracks") },
                { id: "playlists", label: qsTr("Playlists") },
                { id: "albums", label: qsTr("Albums") },
                { id: "users", label: qsTr("People") }
            ]
            onActivated: id => Catalog.search(field.text, id)
        }
    }

    GlassPanel {
        id: panel
        anchors.top: header.bottom
        anchors.topMargin: Theme.space.lg
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        radius: Theme.radius.lg
        visible: root.hasQuery

        CollectionView {
            underPlayer: false
            anchors.fill: parent
            anchors.margins: Math.max(Theme.space.sm, panel.cornerInset)
            model: root.results
            context: qsTr("Search")
            emptyText: qsTr("Nothing found for “%1”.").arg(Catalog.query)
        }
    }

    EmptyPage {
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        visible: !root.hasQuery
        iconName: "search"
        title: qsTr("Search SoundCloud")
        message: qsTr("Find tracks, playlists, albums and people. Results load as you scroll.")
    }
}
