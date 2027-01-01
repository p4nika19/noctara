import QtQuick
import QtQuick.Shapes
import Noctara

// Light caught by the top of a rounded rectangle's edge, as from a light above. It is stroked exactly on the
// 1 px edge and follows the rounded corners, fading out down the sides, so it reads as the edge being lit
// rather than as a separate line. (A straight inner line stopped short of the corners and doubled the edge.)
Shape {
    id: root

    property real radius: 0
    property color color: Theme.colors.rimHighlight
    // How far down the sides the light reaches before it has faded completely.
    property real reach: Math.min(height * 0.6, Math.max(radius * 1.6, 28 * Theme.scale))

    readonly property real stroke: Theme.space.hairline
    readonly property real halfStroke: stroke / 2
    readonly property real effRadius: Math.max(0, Math.min(radius, width / 2, height / 2) - halfStroke)
    // When the gradient reaches alpha 0 before the bottom corners start, stroke only the top arc and upper sides
    // instead of tessellating the invisible bottom 50-85% of the perimeter.
    readonly property bool openTopOnly: width > stroke && height > stroke && (reach + 1) <= (height - effRadius)
    readonly property real sideEndY: Math.max(halfStroke + effRadius, Math.min(height - halfStroke - effRadius, reach + 1))

    preferredRendererType: Shape.CurveRenderer  // anti-aliased curves
    enabled: false
    Accessible.ignored: true

    ShapePath {
        strokeWidth: root.openTopOnly ? root.stroke : -1
        fillColor: "transparent"
        strokeGradient: LinearGradient {
            x1: 0
            y1: 0
            x2: 0
            y2: root.reach
            GradientStop { position: 0.0; color: root.color }
            GradientStop { position: 1.0; color: Qt.rgba(root.color.r, root.color.g, root.color.b, 0) }
        }
        startX: root.halfStroke
        startY: root.sideEndY
        PathLine { x: root.halfStroke; y: root.halfStroke + root.effRadius }
        PathArc {
            x: root.halfStroke + root.effRadius
            y: root.halfStroke
            radiusX: root.effRadius
            radiusY: root.effRadius
            direction: PathArc.Clockwise
        }
        PathLine {
            x: Math.max(root.halfStroke + root.effRadius, root.width - root.halfStroke - root.effRadius)
            y: root.halfStroke
        }
        PathArc {
            x: Math.max(root.halfStroke, root.width - root.halfStroke)
            y: root.halfStroke + root.effRadius
            radiusX: root.effRadius
            radiusY: root.effRadius
            direction: PathArc.Clockwise
        }
        PathLine { x: Math.max(root.halfStroke, root.width - root.halfStroke); y: root.sideEndY }
    }

    ShapePath {
        strokeWidth: root.openTopOnly ? -1 : root.stroke
        fillColor: "transparent"
        strokeGradient: LinearGradient {
            x1: 0
            y1: 0
            x2: 0
            y2: root.reach
            GradientStop { position: 0.0; color: root.color }
            GradientStop { position: 1.0; color: Qt.rgba(root.color.r, root.color.g, root.color.b, 0) }
        }
        PathRectangle {
            x: root.halfStroke
            y: root.halfStroke
            width: Math.max(0, root.width - root.stroke)
            height: Math.max(0, root.height - root.stroke)
            radius: root.effRadius
        }
    }
}
