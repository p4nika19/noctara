import QtQuick
import QtQuick.Window
import Noctara
import "../components"

// Signed-in user's own SoundCloud profile: banner, avatar, handle, subscription tier, interactive stats, bio,
// external links, spotlight and tabbed collections (Tracks, All, Popular, Albums, Playlists, Reposts, Likes,
// Following, Followers). Offers quick sign-in / keyring unlock when signed out.
Item {
    id: root

    readonly property bool ready: Account.signedIn && Account.userId > 0
    readonly property UserDetail myDetail: ready ? Catalog.user(Account.userId) : null

    Loader {
        anchors.fill: parent
        active: root.ready && root.myDetail !== null
        visible: active
        sourceComponent: UserPage {
            isSelf: true
            detail: root.myDetail
            topOverhang: Window.window && Window.window.detailTopOverhang !== undefined
                         ? Window.window.detailTopOverhang : 0
            subscriptionLabel: Account.subscriptionLabel
            subscriptionTier: Account.subscriptionTier
        }
    }

    // Signed in via a saved session, waiting for /me to return the account's numeric user id.
    Item {
        anchors.fill: parent
        visible: Account.signedIn && !root.ready

        Column {
            anchors.centerIn: parent
            width: Math.min(parent.width - Theme.space.xl * 2, 420 * Theme.scale)
            spacing: Theme.space.md

            CoverArt {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 88 * Theme.scale
                height: width
                shape: "circle"
                source: Account.avatarUrl
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                text: Account.displayName.length > 0 ? Account.displayName : qsTr("Loading your profile…")
                font: Theme.font.title
                color: Theme.colors.textPrimary
                textFormat: Text.PlainText
                elide: Text.ElideRight
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                text: qsTr("Fetching account details from SoundCloud…")
                font: Theme.font.body
                color: Theme.colors.textSecondary
                wrapMode: Text.Wrap
            }
        }
    }

    // Signed out: invite sign-in (with keyring unlock shortcut when a saved session is locked).
    Item {
        anchors.fill: parent
        visible: !Account.signedIn

        GlassPanel {
            id: signedOutCard
            anchors.centerIn: parent
            width: Math.min(parent.width - Theme.space.xl * 2, 520 * Theme.scale)
            readonly property real pad: Math.max(Theme.space.xl, cornerInset + Theme.space.sm)
            height: signedOutCol.implicitHeight + pad * 2
            level: 1
            radius: Theme.radius.lg

            Column {
                id: signedOutCol
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: signedOutCard.pad
                anchors.rightMargin: signedOutCard.pad
                spacing: Theme.space.md

                Rectangle {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 64 * Theme.scale
                    height: width
                    radius: width / 2
                    color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                   Theme.dark ? 0.18 : 0.12)
                    border.width: Theme.space.hairline
                    border.color: Qt.rgba(Theme.colors.accent.r, Theme.colors.accent.g, Theme.colors.accent.b,
                                          Theme.dark ? 0.36 : 0.24)
                    Icon {
                        anchors.centerIn: parent
                        name: "user"
                        size: Theme.space.iconSizeLarge
                        color: Theme.targetColors.accent
                    }
                }

                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: qsTr("No SoundCloud account connected")
                    font: Theme.font.title
                    color: Theme.colors.textPrimary
                    wrapMode: Text.Wrap
                    Accessible.role: Accessible.Heading
                }

                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: Account.keyringLocked
                          ? qsTr("Your session is saved, but the desktop keyring is locked. Unlock it to load your profile.")
                          : qsTr("Sign in to view your avatar, profile stats, subscription plan, uploaded tracks, playlists and activity.")
                    font: Theme.font.body
                    color: Theme.colors.textSecondary
                    wrapMode: Text.Wrap
                }

                Row {
                    anchors.horizontalCenter: parent.horizontalCenter
                    spacing: Theme.space.sm
                    topPadding: Theme.space.xs

                    Button {
                        visible: Account.keyringLocked
                        variant: "primary"
                        iconName: "lock"
                        text: qsTr("Unlock the keyring")
                        onClicked: Account.unlockKeyring()
                    }
                    Button {
                        variant: Account.keyringLocked ? "secondary" : "primary"
                        iconName: "user"
                        text: qsTr("Sign in")
                        onClicked: {
                            if (Window.window && Window.window.settingsCategory !== undefined
                                && Window.window.page !== undefined) {
                                Window.window.settingsCategory = "accounts"
                                Window.window.page = "settings"
                            }
                        }
                    }
                    Button {
                        variant: "ghost"
                        iconName: "external-link"
                        text: qsTr("SoundCloud")
                        onClicked: App.openLink("https://soundcloud.com/signin")
                    }
                }
            }
        }
    }
}
