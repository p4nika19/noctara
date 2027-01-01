import QtQuick
import Noctara
import "../components"

// Accounts page body: consented browser import and manual token sign-in share one verified session path.
// Secrets are persisted only through the configured secret store, never in the config file.
Flickable {
    id: root

    readonly property int state: Account.state
    readonly property bool signedIn: state === AccountController.SignedIn
    readonly property bool expired: state === AccountController.Expired
    readonly property real avatarSize: 64 * Theme.scale

    contentWidth: width
    contentHeight: column.implicitHeight
    boundsBehavior: Flickable.StopAtBounds
    flickableDirection: Flickable.VerticalFlick
    SmoothScroll.enabled: true
    SmoothScroll.scale: Theme.scale
    SmoothScroll.animated: Theme.motion.fast > 0
    // Clipped vertically by SettingsView's wider `paneClip` so card shadows and button glows fade naturally into
    // the left/right margins instead of slicing vertically at x = 0.
    clip: false
    ScrollBar.vertical: ScrollBar {}

    Column {
        id: column
        width: root.width - Theme.space.md
        spacing: Theme.space.lg
        topPadding: Theme.space.lg + Theme.space.sm
        bottomPadding: Theme.space.xxl + Theme.space.lg

        // --- Signed in -------------------------------------------------------------------------
        GlassPanel {
            id: accountCard
            objectName: "accountCard"
            width: parent.width
            level: 1
            radius: Theme.radius.lg
            visible: root.signedIn
            height: visible ? profile.implicitHeight + Theme.space.lg * 2 : 0

            Row {
                id: profile
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                // `parent` is the panel's inner content item, which has no cornerInset: name the panel.
                anchors.margins: Math.max(Theme.space.lg, accountCard.cornerInset)
                anchors.leftMargin: Math.max(Theme.space.xl, accountCard.cornerInset)
                anchors.rightMargin: Math.max(Theme.space.xl, accountCard.cornerInset)
                spacing: Theme.space.lg

                CoverArt {
                    width: root.avatarSize
                    height: width
                    shape: "circle"
                    source: Account.avatarUrl
                    anchors.verticalCenter: parent.verticalCenter
                }
                Column {
                    anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - root.avatarSize - signOut.width - parent.spacing * 2
                    spacing: Theme.space.xxs
                    Text {
                        width: parent.width
                        text: Account.displayName.length > 0 ? Account.displayName : qsTr("Signed in")
                        font: Theme.font.title
                        color: Theme.colors.textPrimary
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                    Text {
                        width: parent.width
                        visible: Account.username.length > 0
                        //: Shown under the account name; %1 is the SoundCloud username
                        text: qsTr("@%1").arg(Account.username)
                        font: Theme.font.body
                        color: Theme.colors.textSecondary
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                    // How the saved session is protected, also after a restart (not only in the sign-in toast).
                    Row {
                        width: parent.width
                        spacing: Theme.space.xs
                        Icon {
                            name: Account.keyringAvailable && !Account.keyringLocked ? "shield"
                                  : Account.keyringLocked ? "lock" : "triangle-alert"
                            size: Theme.space.iconSizeSmall
                            color: Account.keyringAvailable && !Account.keyringLocked ? Theme.targetColors.iconSecondary
                                                                                      : Theme.targetColors.warning
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text {
                            width: parent.width - Theme.space.iconSizeSmall - parent.spacing
                            anchors.verticalCenter: parent.verticalCenter
                            text: Account.keyringLocked
                                  ? qsTr("Your session is saved, but the desktop keyring is locked. Unlock it to sign in.")
                                : Account.keyringAvailable ? qsTr("Session saved in the desktop keyring.")
                                : Account.persistent ? qsTr("Session saved in Noctara's encrypted local store, because no desktop keyring is available.")
                                : qsTr("Session kept only until Noctara quits: no persistent secret store is available.")
                            font: Theme.font.caption
                            color: Account.keyringAvailable && !Account.keyringLocked ? Theme.colors.textTertiary
                                                                                      : Theme.colors.warning
                            wrapMode: Text.Wrap
                        }
                    }
                    Button {
                        visible: Account.keyringLocked
                        small: true
                        iconName: "lock"
                        text: qsTr("Unlock the keyring")
                        onClicked: Account.unlockKeyring()
                    }
                    Button {
                        visible: Account.permalinkUrl.length > 0
                        small: true
                        iconName: "external-link"
                        text: qsTr("View profile on SoundCloud")
                        onClicked: App.openLink(Account.permalinkUrl)
                    }
                }
                Button {
                    id: signOut
                    anchors.verticalCenter: parent.verticalCenter
                    iconName: "log-out"
                    text: qsTr("Sign out")
                    onClicked: Account.signOut()
                }
            }
        }

        // --- Session expired warning -----------------------------------------------------------
        GlassPanel {
            id: expiredBanner
            width: parent.width
            level: 1
            radius: Theme.radius.md
            visible: root.expired
            height: visible ? expiredRow.implicitHeight + Theme.space.md * 2 : 0

            Row {
                id: expiredRow
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.margins: Math.max(Theme.space.md, expiredBanner.cornerInset)
                spacing: Theme.space.sm
                Icon {
                    name: "triangle-alert"
                    size: Theme.space.iconSize
                    color: Theme.targetColors.warning
                    anchors.verticalCenter: parent.verticalCenter
                }
                Text {
                    width: parent.width - Theme.space.iconSize - parent.spacing
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("Your session has expired. Sign in again below to keep listening to your library and likes.")
                    font: Theme.font.body
                    color: Theme.colors.textPrimary
                    wrapMode: Text.Wrap
                }
            }
        }

        // --- Locked desktop keyring notice -----------------------------------------------------
        GlassPanel {
            id: keyringLockedBanner
            width: parent.width
            level: 1
            radius: Theme.radius.md
            visible: Account.keyringLocked && !root.signedIn
            height: visible ? keyringLockedContent.implicitHeight + Theme.space.md * 2 : 0

            Column {
                id: keyringLockedContent
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.margins: Math.max(Theme.space.md, keyringLockedBanner.cornerInset)
                spacing: Theme.space.sm

                Row {
                    width: parent.width
                    spacing: Theme.space.sm
                    Icon {
                        name: "lock"
                        size: Theme.space.iconSize
                        color: Theme.targetColors.warning
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        width: parent.width - Theme.space.iconSize - parent.spacing
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Your session is saved, but the desktop keyring is locked. Unlock it to sign in.")
                        font: Theme.font.body
                        color: Theme.colors.textPrimary
                        wrapMode: Text.Wrap
                    }
                }
                Button {
                    small: true
                    iconName: "lock"
                    text: qsTr("Unlock the keyring")
                    onClicked: Account.unlockKeyring()
                }
            }
        }

        // --- Sign in ---------------------------------------------------------------------------
        Column {
            id: signInColumn
            width: parent.width
            spacing: Theme.space.sm
            visible: !root.signedIn
            property string selectedProfile
            property bool tokenHelpOpen: false
            readonly property bool webAvailable: Account.webSignInAvailable === true
            readonly property bool webActive: Account.webSignInActive === true
            readonly property bool webPreparing: Account.webSignInPreparing === true
            readonly property bool anyBusy: Account.busy || Account.browserBusy || webActive

            // Keeps a listed profile selected, so Import is usable right away: after a scan, and when the pane is
            // recreated (every settings category switch) while the profiles of an earlier scan are still listed.
            function preselectProfile() {
                const profiles = Account.browserProfiles
                if (!profiles.some(entry => entry.id === selectedProfile))
                    selectedProfile = profiles.length > 0 ? profiles[0].id : ""
            }
            Component.onCompleted: preselectProfile()

            Text {
                width: parent.width
                text: qsTr("Sign in to SoundCloud")
                font: Theme.font.groupTitle
                color: Theme.colors.textTertiary
                Accessible.role: Accessible.Heading
            }
            Text {
                width: parent.width
                text: signInColumn.webAvailable
                      ? qsTr("Sign in through a temporary SoundCloud window, import your session from a browser, or paste an OAuth token. Noctara verifies every token with SoundCloud before saving it, and never stores it in the configuration file.")
                      : qsTr("Import your existing SoundCloud session from a browser, or paste an OAuth token. Noctara verifies every token with SoundCloud before saving it, and never stores it in the configuration file.")
                font: Theme.font.body
                color: Theme.colors.textSecondary
                wrapMode: Text.Wrap
            }
            Text {
                width: parent.width
                visible: !Account.persistent
                text: qsTr("No persistent secret store is available, so a saved session is kept only until Noctara quits.")
                font: Theme.font.caption
                color: Theme.colors.warning
                wrapMode: Text.Wrap
            }
            Text {
                width: parent.width
                visible: Account.persistent && !Account.keyringAvailable
                text: qsTr("No desktop keyring is available. Your session will use Noctara's encrypted local store; its owner-only key file does not provide the same protection as a desktop keyring.")
                font: Theme.font.caption
                color: Theme.colors.warning
                wrapMode: Text.Wrap
            }

            // --- 1. Interactive SoundCloud window ----------------------------------------------
            Item { width: 1; height: Theme.space.xs; visible: signInColumn.webAvailable }

            Text {
                width: parent.width
                visible: signInColumn.webAvailable
                text: qsTr("Sign in with a SoundCloud window")
                font: Theme.font.bodyStrong
                color: Theme.colors.textPrimary
            }
            Text {
                width: parent.width
                visible: signInColumn.webAvailable
                text: signInColumn.webActive && Account.webSignInStatus && Account.webSignInStatus.length > 0
                      ? Account.webSignInStatus
                      : qsTr("Opens a temporary SoundCloud sign-in window through your current proxy. Nothing is written to disk — only the session token is kept.")
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                wrapMode: Text.Wrap
            }
            Flow {
                width: parent.width
                visible: signInColumn.webAvailable
                spacing: Theme.space.sm
                Button {
                    objectName: "webSignInButton"
                    variant: "primary"
                    iconName: "globe"
                    text: signInColumn.webPreparing
                          ? qsTr("Preparing…")
                          : signInColumn.webActive ? qsTr("Waiting for sign-in…")
                          : qsTr("Open sign-in window")
                    enabled: !signInColumn.anyBusy
                    onClicked: Account.startWebSignIn()
                }
                Button {
                    objectName: "webSignInCancelButton"
                    visible: signInColumn.webActive
                    text: qsTr("Cancel")
                    onClicked: Account.cancelWebSignIn()
                }
            }

            // --- 2. Browser cookie import ------------------------------------------------------
            Item { width: 1; height: Theme.space.xs }

            Text {
                width: parent.width
                text: qsTr("Import from your browser")
                font: Theme.font.bodyStrong
                color: Theme.colors.textPrimary
            }
            Text {
                width: parent.width
                text: qsTr("Scanning only lists installed profiles. Noctara reads the selected profile's SoundCloud oauth_token cookie only after you confirm.")
                font: Theme.font.caption
                color: Theme.colors.textSecondary
                wrapMode: Text.Wrap
            }
            Flow {
                width: parent.width
                spacing: Theme.space.sm
                Button {
                    text: Account.browserBusy ? qsTr("Working…") : qsTr("Find browser profiles")
                    enabled: !signInColumn.anyBusy
                    onClicked: Account.discoverBrowsers()
                }
                Button {
                    visible: Account.browserProfiles.length > 0
                    variant: signInColumn.webAvailable ? "secondary" : "primary"
                    text: qsTr("Import session…")
                    enabled: !signInColumn.anyBusy && signInColumn.selectedProfile.length > 0
                    onClicked: {
                        for (const entry of Account.browserProfiles) {
                            if (entry.id === signInColumn.selectedProfile) {
                                consent.profileId = entry.id
                                consent.profileLabel = entry.label
                                consent.encrypted = entry.encrypted
                                consent.open()
                                break
                            }
                        }
                    }
                }
            }
            ComboBox {
                width: Math.min(parent.width, 480 * Theme.scale)
                visible: Account.browserProfiles.length > 0
                model: Account.browserProfiles
                currentId: signInColumn.selectedProfile
                enabled: !signInColumn.anyBusy
                onPicked: id => signInColumn.selectedProfile = id
            }
            Connections {
                target: Account
                function onBrowserProfilesChanged() { signInColumn.preselectProfile() }
                function onBrowserAppBoundBlocked(profileLabel) {
                    appBoundDialog.profileLabel = profileLabel
                    appBoundDialog.open()
                }
            }

            // --- 3. Manual OAuth token + collapsible instructions ------------------------------
            Item { width: 1; height: Theme.space.xs }

            Row {
                width: parent.width
                spacing: Theme.space.sm
                Text {
                    width: parent.width - tokenHelpToggle.width - parent.spacing
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("Or paste an OAuth token")
                    font: Theme.font.bodyStrong
                    color: Theme.colors.textPrimary
                    wrapMode: Text.Wrap
                }
                Button {
                    id: tokenHelpToggle
                    objectName: "tokenHelpToggle"
                    small: true
                    variant: "ghost"
                    text: signInColumn.tokenHelpOpen ? qsTr("Hide guide") : qsTr("How to find your token?")
                    onClicked: signInColumn.tokenHelpOpen = !signInColumn.tokenHelpOpen
                }
            }
            TextField {
                id: tokenField
                width: parent.width
                iconName: "lock"
                echoMode: TextInput.Password
                placeholderText: qsTr("OAuth token")
                enabled: !signInColumn.anyBusy
                onAccepted: signIn.clicked()
            }
            Button {
                id: signIn
                variant: signInColumn.webAvailable ? "secondary" : "primary"
                text: Account.busy ? qsTr("Checking…") : qsTr("Sign in")
                enabled: !signInColumn.anyBusy && tokenField.text.trim().length > 0
                onClicked: {
                    Account.signInWithToken(tokenField.text)
                    tokenField.text = ""
                }
            }
            GlassPanel {
                id: tokenHelpCard
                objectName: "tokenHelpCard"
                width: parent.width
                level: 1
                radius: Theme.radius.md
                visible: signInColumn.tokenHelpOpen
                height: visible ? tokenHelpContent.implicitHeight + Math.max(Theme.space.md, cornerInset) * 2 : 0

                Column {
                    id: tokenHelpContent
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.margins: Math.max(Theme.space.md, tokenHelpCard.cornerInset)
                    spacing: Theme.space.xs

                    Text {
                        width: parent.width
                        text: qsTr("1. Open soundcloud.com in your browser and sign in.")
                        font: Theme.font.caption
                        color: Theme.colors.textSecondary
                        wrapMode: Text.Wrap
                    }
                    Text {
                        width: parent.width
                        text: qsTr("2. Press F12, open Application (or Storage in Firefox) → Cookies → https://soundcloud.com.")
                        font: Theme.font.caption
                        color: Theme.colors.textSecondary
                        wrapMode: Text.Wrap
                    }
                    Text {
                        width: parent.width
                        text: qsTr("3. Find the cookie named oauth_token, copy its Value and paste it into the field above.")
                        font: Theme.font.caption
                        color: Theme.colors.textSecondary
                        wrapMode: Text.Wrap
                    }
                    Button {
                        small: true
                        iconName: "external-link"
                        text: qsTr("Open soundcloud.com")
                        onClicked: App.openLink("https://soundcloud.com/signin")
                    }
                }
            }

            Dialog {
                id: consent
                property string profileId
                property string profileLabel
                property bool encrypted
                readonly property string platform: Account.cookieConsentPlatform || "linux"
                title: qsTr("Allow browser cookie access?")
                message: !encrypted
                         //: %1 is the browser and profile, e.g. "Firefox — default-release"
                         ? qsTr("Noctara will make a temporary read-only copy of the cookie database of %1, read only the SoundCloud oauth_token cookie, and delete the copy. The token will be verified with SoundCloud and saved in your secret store. No other cookies are read.").arg(profileLabel)
                         : platform === "windows"
                         //: %1 is the browser and profile, e.g. "Google Chrome — Default"
                         ? qsTr("Noctara will make a temporary read-only copy of the cookie database of %1, decrypt it using Windows DPAPI, read only the SoundCloud oauth_token cookie, and delete the copy. The token will be verified with SoundCloud and saved in your secret store. No other cookies are read.").arg(profileLabel)
                         : platform === "macos"
                         //: %1 is the browser and profile, e.g. "Google Chrome — Default"
                         ? qsTr("Noctara will make a temporary read-only copy of the cookie database of %1, read only the SoundCloud oauth_token cookie, and delete the copy. This browser encrypts its cookies, so Noctara will also read the browser's cookie password from your macOS Keychain, which may ask for confirmation. The token will be verified with SoundCloud and saved in your secret store. No other cookies are read.").arg(profileLabel)
                         //: %1 is the browser and profile, e.g. "Chromium (Flatpak) — Personal"
                         : qsTr("Noctara will make a temporary read-only copy of the cookie database of %1, read only the SoundCloud oauth_token cookie, and delete the copy. This browser encrypts its cookies, so Noctara will also read the browser's cookie password from your desktop keyring or KWallet, which may ask you to unlock it. The token will be verified with SoundCloud and saved in your secret store. No other cookies are read.").arg(profileLabel)
                confirmText: qsTr("Read cookie and sign in")
                onAccepted: Account.importBrowserToken(profileId)
            }

            Dialog {
                id: appBoundDialog
                objectName: "appBoundDialog"
                property string profileLabel
                title: qsTr("Browser protects its cookies (v20)")
                //: %1 is the browser and profile, e.g. "Google Chrome — Default"
                message: qsTr("%1 uses Windows App-Bound Encryption (v20), which prevents other applications from reading its cookies. Sign in through a temporary SoundCloud window, choose another browser such as Firefox, or paste your oauth_token manually.").arg(profileLabel)
                confirmText: signInColumn.webAvailable ? qsTr("Open sign-in window") : qsTr("OK")
                cancelText: qsTr("Paste token manually")
                onAccepted: {
                    if (signInColumn.webAvailable)
                        Account.startWebSignIn()
                }
                onRejected: {
                    signInColumn.tokenHelpOpen = true
                    tokenField.forceActiveFocus()
                }
            }
        }
    }
}
