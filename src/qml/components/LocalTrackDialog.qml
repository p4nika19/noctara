import QtQuick
import QtQuick.Dialogs
import QtQuick.Templates as T
import Noctara

// Modal dialog for attaching an alternative audio source (YouTube or local file) to a restricted SoundCloud track,
// adding a standalone custom track with metadata preview/editing, or editing an existing custom track's metadata.
T.Dialog {
    id: dialog

    // "attach" (override a SoundCloud preview/unavailable track) | "add" (new standalone track) |
    // "replace" (replace audio on an existing standalone track) | "edit" (edit metadata of a standalone track)
    property string mode: "add"
    property string sourceTab: "youtube"  // "youtube" | "file"
    property real targetTrackId: 0
    property string originalTitle: ""
    property string originalArtist: ""
    property string originalArtwork: ""
    property string pickedFilePath: ""
    property string stagedCoverUrl: ""
    property string displayCoverUrl: ""
    property bool previewPopulated: false

    readonly property bool isAttach: mode === "attach"
    readonly property bool isEdit: mode === "edit"
    readonly property bool isStandalone: mode === "add" || mode === "replace" || mode === "edit"
    readonly property bool previewReady: isEdit || (LocalTracks.preview && LocalTracks.preview.ready === true)
    readonly property bool canConfirm: {
        if (LocalTracks.busy || LocalTracks.probing || LocalTracks.installingTool)
            return false
        if (isEdit)
            return titleField.text.trim().length > 0
        if (!previewReady)
            return false
        if (isAttach)
            return true
        return titleField.text.trim().length > 0
    }

    function openAttach(trackId, title, artist, artwork) {
        LocalTracks.resetDialog()
        mode = "attach"
        sourceTab = "youtube"
        targetTrackId = trackId
        originalTitle = title || ""
        originalArtist = artist || ""
        originalArtwork = artwork || ""
        urlField.text = ""
        pickedFilePath = ""
        stagedCoverUrl = ""
        displayCoverUrl = ""
        previewPopulated = false
        titleField.text = originalTitle
        artistField.text = originalArtist
        albumField.text = ""
        open()
    }

    function openAdd() {
        LocalTracks.resetDialog()
        mode = "add"
        sourceTab = "youtube"
        targetTrackId = 0
        originalTitle = ""
        originalArtist = ""
        originalArtwork = ""
        urlField.text = ""
        pickedFilePath = ""
        stagedCoverUrl = ""
        displayCoverUrl = ""
        previewPopulated = false
        titleField.text = ""
        artistField.text = ""
        albumField.text = ""
        open()
    }

    function openReplace(trackId) {
        LocalTracks.resetDialog()
        const info = LocalTracks.trackInfo(trackId)
        mode = "replace"
        sourceTab = "youtube"
        targetTrackId = trackId
        originalTitle = info.title || ""
        originalArtist = info.artist || ""
        originalArtwork = info.coverUrl || ""
        urlField.text = info.sourceUrl || ""
        pickedFilePath = ""
        stagedCoverUrl = ""
        displayCoverUrl = info.coverUrl || ""
        previewPopulated = false
        titleField.text = info.title || ""
        artistField.text = info.artist || ""
        albumField.text = info.album || ""
        open()
    }

    function openEdit(trackId) {
        LocalTracks.resetDialog()
        const info = LocalTracks.trackInfo(trackId)
        mode = "edit"
        targetTrackId = trackId
        originalTitle = info.title || ""
        originalArtist = info.artist || ""
        originalArtwork = info.coverUrl || ""
        urlField.text = ""
        pickedFilePath = ""
        stagedCoverUrl = ""
        displayCoverUrl = info.coverUrl || ""
        previewPopulated = false
        titleField.text = info.title || ""
        artistField.text = info.artist || ""
        albumField.text = info.album || ""
        open()
    }

    function submit() {
        if (!canConfirm)
            return
        if (isEdit) {
            LocalTracks.updateMetadata(targetTrackId, titleField.text, artistField.text, albumField.text, stagedCoverUrl)
            return
        }
        const coverArg = isAttach ? "" : stagedCoverUrl
        const titleArg = isAttach ? originalTitle : titleField.text
        const artistArg = isAttach ? originalArtist : artistField.text
        const albumArg = isAttach ? "" : albumField.text
        if (sourceTab === "youtube") {
            LocalTracks.commitYouTube(targetTrackId, urlField.text, titleArg, artistArg, albumArg, coverArg)
        } else {
            LocalTracks.commitLocalFile(targetTrackId, pickedFilePath, titleArg, artistArg, albumArg, coverArg)
        }
    }

    Connections {
        target: LocalTracks
        function onStateChanged() {
            if (!dialog.opened || dialog.isEdit)
                return
            const p = LocalTracks.preview
            if (!p || p.ready !== true) {
                dialog.previewPopulated = false
                return
            }
            if (!dialog.previewPopulated) {
                dialog.previewPopulated = true
                if (dialog.mode === "add") {
                    titleField.text = p.title || ""
                    artistField.text = p.artist || ""
                    albumField.text = p.album || ""
                    if (dialog.stagedCoverUrl.length === 0)
                        dialog.displayCoverUrl = p.coverPreviewUrl || ""
                } else if (dialog.mode === "replace" && dialog.stagedCoverUrl.length === 0
                           && dialog.displayCoverUrl.length === 0) {
                    dialog.displayCoverUrl = p.coverPreviewUrl || ""
                }
            }
        }
        function onSaved() {
            if (dialog.opened)
                dialog.close()
        }
    }

    parent: T.Overlay.overlay
    x: Math.round(((parent ? parent.width : 800) - width) / 2)
    y: Math.round(((parent ? parent.height : 600) - height) / 2)
    modal: true
    focus: true
    width: Math.min(540 * Theme.scale, parent ? parent.width - Theme.space.xl * 2 : 540 * Theme.scale)
    height: Math.min(contentCol.implicitHeight + topPadding + bottomPadding,
                     parent ? parent.height - Theme.space.xl * 2 : 680 * Theme.scale)
    padding: Math.max(Theme.space.xl, panel.cornerInset)
    closePolicy: LocalTracks.busy ? T.Popup.NoAutoClose : (T.Popup.CloseOnEscape | T.Popup.CloseOnPressOutside)
    onClosed: LocalTracks.resetDialog()
    onOpened: {
        if (isEdit)
            titleField.forceActiveFocus()
        else if (sourceTab === "youtube")
            urlField.forceActiveFocus()
    }

    T.Overlay.modal: Rectangle {
        color: Theme.colors.scrim
        Behavior on opacity { NumberAnimation { duration: Theme.motion.fast } }
    }
    background: Rectangle {
        id: panel
        radius: Theme.radius.lg
        color: Theme.colors.solidOverlay
        border.width: Math.max(1, Theme.space.hairline)
        border.color: Theme.glass.flat ? Theme.colors.divider : Theme.colors.edge
        readonly property real cornerInset: Math.min(radius, dialog.width / 2) * (1 - Math.SQRT1_2)
        Shadow {
            anchors.fill: parent
            z: -1
            active: Graphics.hardware && !Theme.glass.flat
            radius: panel.radius
            color: Theme.colors.shadow
            blur: 64 * Theme.scale
            spread: 0
            offsetY: 20 * Theme.scale
        }
    }

    FileDialog {
        id: audioFileDialog
        title: qsTr("Choose audio file")
        nameFilters: [qsTr("Audio files (*.mp3 *.flac *.m4a *.opus *.ogg *.webm *.wav *.aac)")]
        onAccepted: {
            dialog.pickedFilePath = selectedFile.toString()
            LocalTracks.probeLocalFile(dialog.pickedFilePath)
        }
    }

    FileDialog {
        id: coverFileDialog
        title: qsTr("Choose cover image")
        nameFilters: [qsTr("Images (*.jpg *.jpeg *.png *.webp)")]
        onAccepted: {
            const staged = LocalTracks.stageCoverPreview(selectedFile.toString())
            if (staged.length > 0) {
                dialog.stagedCoverUrl = staged
                dialog.displayCoverUrl = staged
            }
        }
    }

    FileDialog {
        id: cookiesFileDialog
        title: qsTr("Choose cookies.txt file")
        nameFilters: [qsTr("Netscape cookies (*.txt)"), qsTr("All files (*)")]
        onAccepted: LocalTracks.setCookies("file", selectedFile.toString())
    }

    contentItem: Column {
        id: contentCol
        spacing: Theme.space.md
        Accessible.role: Accessible.Dialog
        Accessible.name: dialogTitle.text

        Text {
            id: dialogTitle
            width: parent.width
            text: dialog.isEdit ? qsTr("Edit track details")
                : dialog.isAttach ? qsTr("Alternative audio source")
                : dialog.mode === "replace" ? qsTr("Replace audio file")
                : qsTr("Add custom track")
            font: Theme.font.title
            color: Theme.colors.textPrimary
            wrapMode: Text.Wrap
            Accessible.role: Accessible.Heading
        }

        // Original SoundCloud track banner when attaching an alternative source.
        Rectangle {
            visible: dialog.isAttach
            width: parent.width
            height: origRow.implicitHeight + Theme.space.sm * 2
            radius: Theme.radius.sm
            color: Theme.colors.surfaceRaised
            border.width: Theme.space.hairline
            border.color: Theme.colors.divider

            Row {
                id: origRow
                x: Theme.space.sm
                y: Theme.space.sm
                width: parent.width - Theme.space.sm * 2
                spacing: Theme.space.md

                CoverArt {
                    anchors.verticalCenter: parent.verticalCenter
                    width: 40 * Theme.scale
                    height: width
                    radius: Theme.radius.xs
                    source: dialog.originalArtwork
                }
                Column {
                    width: parent.width - 40 * Theme.scale - parent.spacing
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.space.xxs
                    Text {
                        width: parent.width
                        text: dialog.originalTitle
                        font: Theme.font.bodyStrong
                        color: Theme.colors.textPrimary
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                    Text {
                        width: parent.width
                        text: dialog.originalArtist.length > 0
                              ? qsTr("%1 · SoundCloud track").arg(dialog.originalArtist)
                              : qsTr("SoundCloud track")
                        font: Theme.font.caption
                        color: Theme.colors.textSecondary
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                }
            }
        }

        // Source selector ("YouTube" | "Local file") for non-edit modes.
        SegmentedControl {
            visible: !dialog.isEdit
            width: parent.width
            currentId: dialog.sourceTab
            enabled: !LocalTracks.busy && !LocalTracks.probing
            model: [
                { id: "youtube", label: qsTr("YouTube") },
                { id: "file", label: qsTr("Audio file") }
            ]
            onActivated: id => {
                dialog.sourceTab = id
                dialog.previewPopulated = false
                if (dialog.mode === "add" && dialog.stagedCoverUrl.length === 0)
                    dialog.displayCoverUrl = ""
                LocalTracks.resetDialog()
                dialog.pickedFilePath = ""
            }
        }

        // YouTube input section.
        Column {
            visible: !dialog.isEdit && dialog.sourceTab === "youtube"
            width: parent.width
            spacing: Theme.space.sm

            // Inline 1-click yt-dlp setup banner when yt-dlp is not found on the system.
            Rectangle {
                visible: !LocalTracks.ytDlpAvailable
                width: parent.width
                height: toolCol.implicitHeight + Theme.space.md * 2
                radius: Theme.radius.sm
                color: Theme.colors.surfaceRaised
                border.width: Theme.space.hairline
                border.color: Theme.colors.divider

                Column {
                    id: toolCol
                    x: Theme.space.md
                    y: Theme.space.md
                    width: parent.width - Theme.space.md * 2
                    spacing: Theme.space.sm

                    Text {
                        width: parent.width
                        text: qsTr("yt-dlp is needed to fetch audio from YouTube. Noctara can download the official release automatically (verified by SHA-256).")
                        font: Theme.font.caption
                        color: Theme.colors.textSecondary
                        wrapMode: Text.Wrap
                    }
                    Rectangle {
                        visible: LocalTracks.installingTool
                        width: parent.width
                        height: 6 * Theme.scale
                        radius: height / 2
                        color: Theme.colors.skeletonBase
                        Rectangle {
                            width: Math.max(height, parent.width * LocalTracks.installProgress)
                            height: parent.height
                            radius: height / 2
                            color: Theme.colors.accent
                        }
                    }
                    Text {
                        visible: LocalTracks.toolError.length > 0
                        width: parent.width
                        text: LocalTracks.toolError
                        font: Theme.font.caption
                        color: Theme.colors.danger
                        wrapMode: Text.Wrap
                    }
                    Flow {
                        width: parent.width
                        spacing: Theme.space.sm
                        Button {
                            small: true
                            variant: "primary"
                            iconName: "download"
                            text: LocalTracks.installingTool ? qsTr("Downloading yt-dlp…") : qsTr("Install yt-dlp")
                            enabled: !LocalTracks.installingTool
                            onClicked: LocalTracks.installYtDlp(false)
                        }
                        Button {
                            small: true
                            visible: LocalTracks.directInstallAvailable && !LocalTracks.installingTool
                            text: qsTr("Download directly (no proxy)")
                            onClicked: LocalTracks.installYtDlp(true)
                        }
                    }
                }
            }

            Row {
                width: parent.width
                spacing: Theme.space.sm
                TextField {
                    id: urlField
                    width: parent.width - checkBtn.implicitWidth - parent.spacing
                    enabled: !LocalTracks.busy && !LocalTracks.probing && LocalTracks.ytDlpAvailable
                    placeholderText: qsTr("https://www.youtube.com/watch?v=…")
                    onAccepted: if (checkBtn.enabled) LocalTracks.probeYouTube(urlField.text)
                }
                Button {
                    id: checkBtn
                    anchors.verticalCenter: parent.verticalCenter
                    text: LocalTracks.probing ? qsTr("Checking…") : qsTr("Check")
                    enabled: !LocalTracks.busy && !LocalTracks.probing && LocalTracks.ytDlpAvailable
                             && urlField.text.trim().length > 0
                    onClicked: LocalTracks.probeYouTube(urlField.text)
                }
            }

            // Optional YouTube cookies selector (explicit user choice; auto-highlighted if YouTube requests sign-in).
            Item {
                visible: LocalTracks.ytDlpAvailable
                width: parent.width
                height: cookieRow.implicitHeight

                Row {
                    id: cookieRow
                    width: parent.width
                    spacing: Theme.space.sm

                    Text {
                        id: cookieLabel
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("YouTube cookies")
                        font: Theme.font.caption
                        color: LocalTracks.authRequired ? Theme.colors.accentText : Theme.colors.textSecondary
                    }
                    ComboBox {
                        id: cookieCombo
                        anchors.verticalCenter: parent.verticalCenter
                        enabled: !LocalTracks.busy && !LocalTracks.probing
                        currentId: LocalTracks.cookiesBrowser
                        Accessible.name: cookieLabel.text
                        model: [
                            { id: "", label: qsTr("None") },
                            { id: "firefox", label: "Firefox" },
                            { id: "chrome", label: "Chrome" },
                            { id: "chromium", label: "Chromium" },
                            { id: "brave", label: "Brave" },
                            { id: "vivaldi", label: "Vivaldi" },
                            { id: "edge", label: "Edge" },
                            { id: "opera", label: "Opera" },
                            { id: "file", label: qsTr("cookies.txt file…") }
                        ]
                        onPicked: id => {
                            if (id === "file") {
                                if (LocalTracks.cookiesFile.length > 0)
                                    LocalTracks.setCookies("file", LocalTracks.cookiesFile)
                                else
                                    cookiesFileDialog.open()
                            } else {
                                LocalTracks.setCookies(id, "")
                            }
                        }
                    }
                    Button {
                        anchors.verticalCenter: parent.verticalCenter
                        visible: LocalTracks.cookiesBrowser === "file"
                        small: true
                        variant: "ghost"
                        text: LocalTracks.cookiesFile.length > 0 ? qsTr("Change file…") : qsTr("Choose file…")
                        enabled: !LocalTracks.busy && !LocalTracks.probing
                        onClicked: cookiesFileDialog.open()
                    }
                }
            }
            Text {
                visible: LocalTracks.ytDlpAvailable && LocalTracks.cookiesBrowser === "file"
                         && LocalTracks.cookiesFile.length > 0
                width: parent.width
                text: LocalTracks.cookiesFile
                font: Theme.font.monoSmall
                color: Theme.colors.textTertiary
                elide: Text.ElideMiddle
                textFormat: Text.PlainText
            }
        }

        // Local audio file picker section.
        Row {
            visible: !dialog.isEdit && dialog.sourceTab === "file"
            width: parent.width
            spacing: Theme.space.sm
            Button {
                iconName: "hard-drive"
                text: dialog.pickedFilePath.length > 0 ? qsTr("Choose another file…") : qsTr("Choose audio file…")
                enabled: !LocalTracks.busy && !LocalTracks.probing
                onClicked: audioFileDialog.open()
            }
            Text {
                width: Math.max(0, parent.width - x)
                anchors.verticalCenter: parent.verticalCenter
                visible: LocalTracks.preview && LocalTracks.preview.origin === "file"
                text: LocalTracks.preview ? (LocalTracks.preview.sourceTitle || "") : ""
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                elide: Text.ElideMiddle
                textFormat: Text.PlainText
            }
        }

        // Preview card for "attach" mode (verifying YouTube/file title, duration & format before replacing preview).
        Rectangle {
            visible: dialog.isAttach && dialog.previewReady
            width: parent.width
            height: attachPrevRow.implicitHeight + Theme.space.md * 2
            radius: Theme.radius.sm
            color: Theme.colors.surfaceRaised
            border.width: Theme.space.hairline
            border.color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b, 0.4)

            Row {
                id: attachPrevRow
                x: Theme.space.md
                y: Theme.space.md
                width: parent.width - Theme.space.md * 2
                spacing: Theme.space.md

                CoverArt {
                    anchors.verticalCenter: parent.verticalCenter
                    width: 56 * Theme.scale
                    height: width
                    radius: Theme.radius.sm
                    source: LocalTracks.preview ? (LocalTracks.preview.coverPreviewUrl || "") : ""
                }
                Column {
                    width: parent.width - 56 * Theme.scale - parent.spacing
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.space.xxs
                    Text {
                        width: parent.width
                        text: qsTr("Matched source")
                        font: Theme.font.eyebrow
                        color: Theme.colors.accentText
                    }
                    Text {
                        width: parent.width
                        text: LocalTracks.preview ? (LocalTracks.preview.sourceTitle || LocalTracks.preview.title || "") : ""
                        font: Theme.font.bodyStrong
                        color: Theme.colors.textPrimary
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                    Text {
                        width: parent.width
                        text: {
                            const p = LocalTracks.preview
                            if (!p || Format.revision < 0)
                                return ""
                            const parts = []
                            if (p.durationMs > 0)
                                parts.push(Format.duration(p.durationMs))
                            if (p.codec && p.codec.length > 0)
                                parts.push(p.codec.toUpperCase())
                            if (p.bitrateKbps > 0)
                                parts.push(qsTr("%1 kbps").arg(p.bitrateKbps))
                            return parts.join(" · ")
                        }
                        font: Theme.font.caption
                        color: Theme.colors.textSecondary
                        elide: Text.ElideRight
                    }
                }
            }
        }

        // Preview + editable metadata section for standalone tracks ("add", "replace", "edit").
        Column {
            visible: dialog.isStandalone && dialog.previewReady
            width: parent.width
            spacing: Theme.space.sm

            Row {
                width: parent.width
                spacing: Theme.space.md

                Item {
                    id: coverPicker
                    width: 84 * Theme.scale
                    height: width
                    anchors.verticalCenter: parent.verticalCenter

                    CoverArt {
                        anchors.fill: parent
                        radius: Theme.radius.sm
                        source: dialog.displayCoverUrl
                    }
                    Rectangle {
                        anchors.fill: parent
                        radius: Theme.radius.sm
                        color: coverHover.hovered ? Qt.rgba(0, 0, 0, 0.45) : "transparent"
                        Behavior on color { ColorAnimation { duration: Theme.motion.fast } }
                        Text {
                            anchors.centerIn: parent
                            visible: coverHover.hovered || dialog.displayCoverUrl.length === 0
                            text: qsTr("Cover")
                            font: Theme.font.caption
                            color: "#ffffff"
                        }
                    }
                    HoverHandler {
                        id: coverHover
                        cursorShape: Qt.PointingHandCursor
                    }
                    MouseArea {
                        anchors.fill: parent
                        enabled: !LocalTracks.busy
                        onClicked: coverFileDialog.open()
                    }
                }

                Column {
                    width: parent.width - coverPicker.width - parent.spacing
                    spacing: Theme.space.xs

                    TextField {
                        id: titleField
                        width: parent.width
                        enabled: !LocalTracks.busy
                        placeholderText: qsTr("Track title")
                        onAccepted: dialog.submit()
                    }
                    TextField {
                        id: artistField
                        width: parent.width
                        enabled: !LocalTracks.busy
                        placeholderText: qsTr("Artist")
                        onAccepted: dialog.submit()
                    }
                }
            }

            TextField {
                id: albumField
                width: parent.width
                enabled: !LocalTracks.busy
                placeholderText: qsTr("Album (optional)")
                onAccepted: dialog.submit()
            }

            Text {
                visible: !dialog.isEdit && text.length > 0
                width: parent.width
                text: {
                    const p = LocalTracks.preview
                    if (!p || Format.revision < 0)
                        return ""
                    const parts = []
                    if (p.durationMs > 0)
                        parts.push(Format.duration(p.durationMs))
                    if (p.codec && p.codec.length > 0)
                        parts.push(p.codec.toUpperCase())
                    if (p.bitrateKbps > 0)
                        parts.push(qsTr("%1 kbps").arg(p.bitrateKbps))
                    return parts.join(" · ")
                }
                font: Theme.font.caption
                color: Theme.colors.textTertiary
                elide: Text.ElideRight
            }
        }

        // Progress bar during probe/download/waveform generation.
        Column {
            visible: LocalTracks.busy || LocalTracks.probing
            width: parent.width
            spacing: Theme.space.xs
            Text {
                width: parent.width
                text: LocalTracks.phaseText
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                elide: Text.ElideRight
            }
            Rectangle {
                visible: LocalTracks.busy
                width: parent.width
                height: 6 * Theme.scale
                radius: height / 2
                color: Theme.colors.skeletonBase
                Rectangle {
                    width: Math.max(height, parent.width * LocalTracks.progress)
                    height: parent.height
                    radius: height / 2
                    color: Theme.colors.accent
                    Behavior on width { NumberAnimation { duration: Theme.motion.fast } }
                }
            }
        }

        // Error message.
        Text {
            visible: LocalTracks.errorText.length > 0
            width: parent.width
            text: LocalTracks.errorText
            font: Theme.font.caption
            color: Theme.colors.danger
            wrapMode: Text.Wrap
        }

        // Footer buttons.
        Row {
            anchors.right: parent.right
            topPadding: Theme.space.xs
            spacing: Theme.space.sm

            Button {
                text: LocalTracks.busy || LocalTracks.probing ? qsTr("Cancel") : qsTr("Close")
                onClicked: {
                    if (LocalTracks.busy || LocalTracks.probing)
                        LocalTracks.cancel()
                    else
                        dialog.close()
                }
            }
            Button {
                variant: "primary"
                text: dialog.isEdit ? qsTr("Save")
                    : dialog.isAttach
                      ? (dialog.sourceTab === "youtube" ? qsTr("Download & attach") : qsTr("Attach"))
                    : (dialog.sourceTab === "youtube" ? qsTr("Download & save") : qsTr("Save"))
                enabled: dialog.canConfirm
                onClicked: dialog.submit()
            }
        }
    }

    enter: Transition {
        NumberAnimation { property: "opacity"; from: 0; to: 1; duration: Theme.motion.fast }
        NumberAnimation { property: "scale"; from: 0.96; to: 1; duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard }
    }
    exit: Transition { NumberAnimation { property: "opacity"; from: 1; to: 0; duration: Theme.motion.fast } }
}
