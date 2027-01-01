import QtQuick
import QtQuick.Window
import Noctara

// Cover art or an avatar from the image cache, decoded off the GUI thread at the displayed size × DPR. The
// corners are rounded by the image provider (CPU), so the shape is the same with and without shader effects.
// A still skeleton shows until the image is ready; it then fades in.
Item {
    id: root

    property url source
    property string shape: Theme.coverShape  // "rounded" | "square" | "circle"
    property real radius: Theme.radius.sm
    // PreserveAspectCrop for list thumbnails; large cards may use PreserveAspectFit to show the whole cover.
    property int fillMode: Image.PreserveAspectCrop

    readonly property real cornerRadius: shape === "circle" ? Math.min(width, height) / 2
                                       : shape === "square" ? 0 : Math.min(radius, Math.min(width, height) / 2)
    readonly property real maskFraction: cornerRadius / Math.max(1, Math.min(width, height))
    // Non-square masked images include their aspect dimensions in the URL so a resize never reuses a
    // pixmap masked for an earlier aspect ratio.
    readonly property string maskBox: maskFraction > 0 && Math.abs(width - height) > 1
                                      ? Math.max(1, Math.round(width)) + "x" + Math.max(1, Math.round(height)) + "/"
                                      : ""

    Accessible.ignored: true

    Skeleton {
        anchors.fill: parent
        radius: root.cornerRadius
        visible: image.status !== Image.Ready || image.opacity < 1
    }

    Image {
        id: image
        anchors.fill: parent
        asynchronous: true
        fillMode: root.fillMode
        clip: true
        // Quantize decode dimensions upward to 64 px steps so window resizes reuse cached textures cleanly.
        sourceSize: Qt.size(Math.ceil(Math.max(1, root.width * Screen.devicePixelRatio) / 64) * 64,
                            Math.ceil(Math.max(1, root.height * Screen.devicePixelRatio) / 64) * 64)
        source: root.source.toString().length > 0 && root.width > 0
                ? "image://cover/mask/" + root.maskFraction.toFixed(3) + "/" + root.maskBox
                  + encodeURIComponent(root.source.toString())
                : ""
        opacity: status === Image.Ready ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: Theme.motion.normal; easing.type: Theme.motion.easingStandard } }
    }
}
