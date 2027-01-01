import QtQuick
import QtQuick.Window
import Noctara

// Background of every button-like control, aligned with Apple HIG (macOS 26 Tahoe Liquid Glass & Vibrancy)
// and Fluent 2 frosted button geometry:
//   frosted  clean matte-translucent neutral with subtle 1px top specular bevel & crisp contrast hairline (no plastic sheen)
//   liquid   real optical edge refraction + razor-thin dual-pole diagonal specular rim via liquid.frag (no Frutiger Aero gloss)
//   tinted   accent-tinted translucent glass with a subtle accent edge
//   plain    flat translucent fill and hairline (for flat surfaces)
//   clear    outline only
//   solid    opaque surface
//   flat     invisible until hovered (toolbar/icon buttons)
//   primary  main actions: filled | material | outline | gradient (.glassProminent style)
Item {
    id: root

    property string material: Theme.glass.buttons
    property real radius: Math.min(Theme.radius.button, height / 2)
    property bool hovered: false
    property bool pressed: false
    property bool active: false
    property real glowScale: 1.0
    property color accent: Theme.colors.accent

    readonly property bool primary: material === "primary"
    readonly property bool dark: Theme.dark
    readonly property string drawn: !primary ? material
                                   : Theme.glass.primary === "material" ? Theme.glass.buttons : Theme.glass.primary
    readonly property bool accentFill: drawn === "filled" || drawn === "gradient"
    readonly property bool accentDependent: accentFill || drawn === "outline" || drawn === "tinted"
    readonly property bool liquidButton: drawn === "liquid"
    readonly property bool frostedButton: drawn === "frosted"
    readonly property Item blurSource: liquidButton && Theme.glass.blurred && Graphics.hardware
                                       && Window.window && Window.window.backdropTexture !== undefined
                                       && Window.window.backdropTexture
                                       ? Window.window.backdropTexture : null
    readonly property bool showContactShadow: drawn !== "flat" && drawn !== "clear" && !Theme.glass.flat

    function alpha(c, a) { return Qt.rgba(c.r, c.g, c.b, a) }
    function white(a) { return Qt.rgba(1, 1, 1, a) }
    function black(a) { return Qt.rgba(0, 0, 0, a) }

    readonly property color fillColor: {
        switch (drawn) {
        case "filled":
            return pressed ? Qt.darker(accent, 1.08)
                 : hovered ? Qt.tint(accent, white(dark ? 0.10 : 0.08)) : accent
        case "gradient":
            return accent
        case "outline":
            return alpha(accent, pressed ? 0.18 : hovered ? 0.12 : 0.04)
        case "tinted":
            return alpha(accent, pressed ? 0.34 : hovered ? 0.26 : 0.17)
        case "plain":
            return dark ? white(pressed ? 0.05 : hovered ? 0.11 : 0.065)
                        : black(pressed ? 0.09 : hovered ? 0.07 : 0.04)
        case "solid":
            return dark ? Qt.tint(Theme.colors.solidRaised, white(pressed ? 0.03 : hovered ? 0.11 : 0.06))
                        : Qt.tint(Theme.colors.solidRaised, black(pressed ? 0.08 : hovered ? 0.05 : 0.025))
        case "clear":
        case "flat":
            return hovered || pressed ? Theme.colors.stateHover : "transparent"
        case "liquid":
            // Clear optical interior so backdrop refraction + dual-pole specular edge carry the Liquid Glass look.
            return dark ? white(pressed ? 0.04 : hovered ? 0.105 : 0.055)
                        : white(pressed ? 0.48 : hovered ? 0.78 : 0.60)
        default: // frosted
            // Clean neutral-tinted frosted fill (no chalky gray wash, no plastic two-tone top sheen). Uses
            // targetColors.accent so an ongoing accent crossfade never restarts the fill ColorAnimation per frame.
            return dark
                ? Qt.tint(white(pressed ? 0.04 : hovered ? 0.115 : 0.072), alpha(Theme.targetColors.accent, 0.03))
                : white(pressed ? 0.56 : hovered ? 0.92 : 0.76)
        }
    }

    readonly property color edgeColor: {
        if (primary && !accentFill)
            return alpha(accent, drawn === "outline" ? 0.95 : 0.68)
        switch (drawn) {
        case "filled":
            return dark ? white(0.14) : black(0.08)
        case "gradient":
            return dark ? white(0.20) : black(0.08)
        case "flat":
            return "transparent"
        case "tinted":
            return alpha(accent, 0.45)
        case "solid":
            return Theme.colors.outline
        case "plain":
            return active ? alpha(accent, 0.55) : Theme.colors.divider
        case "liquid":
            return active ? alpha(accent, 0.58)
                 : (dark ? white(hovered ? 0.20 : 0.12) : black(hovered ? 0.13 : 0.085))
        default: // frosted
            return active ? alpha(accent, 0.58)
                 : (dark ? white(hovered ? 0.18 : 0.11) : black(hovered ? 0.14 : 0.095))
        }
    }

    // Subtle physical contact shadow lifts glass/frosted buttons off their host panel.
    Shadow {
        anchors.fill: parent
        z: -2
        active: root.showContactShadow && Graphics.hardware
        radius: root.radius
        blur: (root.accentFill ? 14 : 10) * Theme.scale
        spread: -2 * Theme.scale
        offsetY: (root.accentFill ? 3 : 2) * Theme.scale
        color: root.dark ? root.black(root.pressed ? 0.14 : 0.30)
                         : root.black(root.pressed ? 0.04 : 0.085)
    }

    // Accent halo: prominent on primary & active controls, restrained on plain hover so frosted/liquid buttons
    // stay crisp instead of glowing like neon pads on every hover.
    Shadow {
        id: accentHalo
        anchors.fill: parent
        z: -1
        radius: root.radius
        blur: 24 * Theme.scale
        spread: -5 * Theme.scale
        offsetY: root.accentFill ? 5 * Theme.scale : 0
        // Only the strength animates; the hue follows the accent directly so crossfades never restart animations.
        property real strength: !Theme.glass.glowControls ? 0
                                : Theme.glass.glow * root.glowScale
                                  * (root.accentFill ? (Theme.glass.flat ? 0.45 : 0.72)
                                     : root.primary ? (root.hovered ? 0.55 : 0.28)
                                     : root.active ? 0.65
                                     : (root.hovered && root.material !== "flat") ? 0.32 : 0)
        property bool everLit: strength > 0.004
        onStrengthChanged: if (strength > 0.004) everLit = true
        Behavior on strength { NumberAnimation { duration: Theme.motion.normal } }
        active: Graphics.hardware && Theme.glass.glowControls && everLit
        color: strength > 0.004 ? root.alpha(root.accent, strength) : "transparent"
    }

    // Real optical Liquid Glass refraction & razor-thin dual-pole specular rim on GPU-backed liquid buttons.
    Loader {
        id: liquidShader
        objectName: "liquidButtonShader"
        anchors.fill: parent
        active: root.blurSource !== null
        sourceComponent: ShaderEffect {
            readonly property real lightAngle: Theme.glass.lightAngle * Math.PI / 180
            property Item source: root.blurSource
            property real ndcYSign: Graphics.ndcYUp ? -1 : 1
            property vector2d itemSize: Qt.vector2d(width, height)
            property vector2d windowSize: Qt.vector2d(Window.width, Window.height)
            property real radius: root.radius
            property real saturation: root.dark ? 1.24 : 1.15
            property real brightness: root.dark ? (root.hovered ? 0.03 : 0.01) : 0.015
            property real refraction: 7.0 * Theme.scale
            property real thickness: 6.5 * Theme.scale
            property real dispersion: root.dark ? 0.035 : 0.02
            property real specular: root.dark ? (root.hovered ? 0.50 : 0.36) : (root.hovered ? 0.62 : 0.48)
            property real fresnel: root.dark ? 0.08 : 0.10
            property real rimDarkening: root.dark ? 0.04 : 0.03
            property vector2d lightDir: Qt.vector2d(Math.cos(lightAngle), -Math.sin(lightAngle))
            property vector4d rimTint: root.active || root.primary
                ? Qt.vector4d(root.accent.r * 0.24, root.accent.g * 0.24, root.accent.b * 0.24, 0)
                : (root.dark ? Qt.vector4d(root.accent.r * 0.12, root.accent.g * 0.12, root.accent.b * 0.12, 0)
                             : Qt.vector4d(0.14, 0.15, 0.18, 0))
            property real grain: Theme.glass.grain * 0.015
            vertexShader: "qrc:/shaders/glass.vert.qsb"
            fragmentShader: "qrc:/shaders/liquid.frag.qsb"
        }
    }

    Rectangle {
        id: base
        anchors.fill: parent
        radius: root.radius
        color: root.fillColor
        border.width: root.drawn === "outline" ? 1.5 * Theme.scale : Theme.space.hairline
        border.color: root.edgeColor
        gradient: root.drawn === "gradient" ? primaryGradient : null
        // Accent-driven fills already crossfade via Theme.colors.accent; avoid restarting ColorAnimation per frame.
        Behavior on color { enabled: !root.accentDependent; ColorAnimation { duration: Theme.motion.fast } }
    }

    // Modern .glassProminent-style subtle luminous gradient (no glossy white Aqua cap).
    Gradient {
        id: primaryGradient
        GradientStop {
            position: 0.0
            color: root.drawn === "gradient"
                ? Qt.tint(root.accent, root.white(root.hovered ? 0.14 : 0.08)) : "transparent"
        }
        GradientStop {
            position: 0.55
            color: root.drawn === "gradient" ? root.accent : "transparent"
        }
        GradientStop {
            position: 1.0
            color: root.drawn === "gradient"
                ? Qt.tint(root.accent, root.alpha(Theme.colors.accentLight, 0.42)) : "transparent"
        }
    }

    // Subtle accent tint inside "material" primary buttons so they read clearly as primary without loud neon.
    Rectangle {
        anchors.fill: parent
        anchors.margins: Theme.space.hairline
        radius: Math.max(0, root.radius - Theme.space.hairline)
        visible: root.primary && !root.accentFill && root.drawn !== "outline"
        color: visible ? root.alpha(root.accent, root.hovered ? 0.16 : 0.10) : "transparent"
    }

    // Crisp 1 px directional top rim catch (tactile glass bevel, zero 40% milky sheen wash).
    Loader {
        anchors.fill: parent
        active: !Theme.glass.flat && (root.frostedButton || root.accentFill || (root.liquidButton && root.blurSource === null))
        sourceComponent: RimLight {
            radius: root.radius
            reach: Math.min(height * 0.48, Math.max(radius * 1.1, 18 * Theme.scale))
            color: root.drawn === "gradient" ? root.white(0.42)
                 : root.drawn === "filled" ? root.white(0.24)
                 : root.liquidButton ? root.white(root.dark ? 0.34 : 0.92)
                 : root.white(root.dark ? (root.hovered ? 0.26 : 0.18) : 0.95)
        }
    }

    // Subtle pressed darkening (clean uniform recess, no heavy plastic bottom gradient).
    Rectangle {
        anchors.fill: parent
        radius: root.radius
        color: root.black(root.dark ? 0.14 : 0.06)
        opacity: root.pressed ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: Theme.motion.fast } }
    }
}
