import QtQuick
import QtQuick.Effects
import Qt5Compat.GraphicalEffects
import "."

// Aerogel: the window body as a smoky, glowing solid - a *dark* aerogel.
//
// Real aerogel is milky and luminous: blue where light scatters near the
// surface, neutral white in the thick middle, warm where light has travelled
// through it.  The UI needs a dark body for its text, so the glow is kept in
// the haze and the edges while the body underneath stays dense enough to read.
//
// There is no system backdrop, so everything is built from the window's own
// layers (identical on every GPU and compositor):
//   1. the body: dark, with the aerogel's vertical hue drift
//      (cool blue at the top -> neutral -> warm at the bottom);
//   2. the cover blurred into a luminous, slowly drifting haze - it carries
//      the track's colour into the body;
//   3. scattering: blue light along the top and left edges, an inner bloom,
//      a warm transmitted glow low in the body;
//   4. a barely-there grain, strongest at the rim and fading toward the
//      middle (as on the cut edge of real aerogel);
//   5. a thin specular rim and a slow sheen;
//   6. a bottom veil so the transport controls stay readable.
// The parent clips everything to the rounded window shape.
Item {
    id: root

    property real density: 0.74          // 0.35 .. 0.95 (higher = denser, darker)
    property url cover: ""
    property url grain: ""
    property bool animated: true
    property real cornerRadius: 24

    // Style settings, 0..1 (the defaults reproduce the reference look).
    property real haze: 0.60             // cover light in the body
    property real scatter: 0.60          // edge light + inner glows
    property real warmth: 0.50           // light temperature: cool .. warm
    property real grainAmount: 0.50
    property real blurAmount: 0.75       // haze softness
    property real rim: 0.55              // rim light
    property real shine: 0.60            // sheen strength (0 = off)
    property real flow: 0.50             // drift speed (0 = still)
    property real veil: 0.50             // readability veil
    readonly property bool sheenOn: shine > 0.01
    readonly property bool driftOn: flow > 0.01
    readonly property real flowK: 0.25 + flow * 1.5      // 1.0 at the default
    readonly property real rimK: rim / 0.55
    readonly property real veilK: veil / 0.50

    // factors relative to the defaults
    readonly property real hazeK: haze / 0.60
    readonly property real scatterK: scatter / 0.60
    readonly property real coolK: Math.max(0, 1.0 - (warmth - 0.5) * 1.6)   // blue light
    readonly property real warmK: Math.max(0, 1.0 + (warmth - 0.5) * 1.6)   // amber light
    function mixc(a, b, t) { return Qt.rgba(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1); }
    // inner bloom: pale blue, drifting toward amber with warmth
    readonly property color bloomColor: warmth >= 0.5
        ? mixc(Qt.rgba(0.70, 0.82, 1.00, 1), Qt.rgba(1.00, 0.86, 0.66, 1), (warmth - 0.5) * 1.6)
        : mixc(Qt.rgba(0.70, 0.82, 1.00, 1), Qt.rgba(0.50, 0.70, 1.00, 1), (0.5 - warmth) * 1.6)

    readonly property bool hasCover: cover.toString().length > 0
    readonly property bool running: animated && visible && opacity > 0.01
    // 0 (most translucent) .. 1 (densest)
    readonly property real dense: Math.max(0, Math.min(1, (density - 0.35) / 0.60))

    // 1. body -------------------------------------------------------------
    Rectangle {
        anchors.fill: parent
        radius: root.cornerRadius
        gradient: Gradient {
            GradientStop { position: 0.00; color: Qt.rgba(0.075, 0.115, 0.190, Math.min(1, root.density * 0.98)) }  // cool
            GradientStop { position: 0.50; color: Qt.rgba(0.050, 0.068, 0.105, Math.min(1, root.density * 1.04)) }  // neutral
            GradientStop { position: 1.00; color: Qt.rgba(0.085, 0.066, 0.070, Math.min(1, root.density * 1.10)) }  // warm
        }
    }

    // 2. luminous haze from the cover ----------------------------------------
    Image {
        id: hazeArt
        source: root.cover
        sourceSize.width: 256       // blurred anyway: a small decode is enough
        sourceSize.height: 256
        fillMode: Image.PreserveAspectCrop
        asynchronous: true
        cache: true
        visible: false
        width: 256
        height: 256
    }
    Item {
        id: hazeDrift
        width: root.width * 1.45
        height: root.height * 1.45
        x: (root.width - width) / 2 + driftX
        y: (root.height - height) / 2 + driftY
        property real driftX: 0
        property real driftY: 0
        visible: root.hasCover && root.hazeK > 0.01
        opacity: Math.min(0.92, (0.44 + 0.16 * root.dense) * root.hazeK)

        MultiEffect {
            anchors.fill: parent
            source: hazeArt
            blurEnabled: true
            blur: Math.min(1.0, 0.25 + root.blurAmount)
            blurMax: 64
            saturation: 0.30
            brightness: 0.08
        }

        SequentialAnimation on driftX {
            running: root.running && root.hasCover && root.driftOn
            loops: Animation.Infinite
            NumberAnimation { to: 26; duration: 21000 / root.flowK; easing.type: Easing.InOutSine }
            NumberAnimation { to: -26; duration: 21000 / root.flowK; easing.type: Easing.InOutSine }
        }
        SequentialAnimation on driftY {
            running: root.running && root.hasCover && root.driftOn
            loops: Animation.Infinite
            NumberAnimation { to: -18; duration: 29000 / root.flowK; easing.type: Easing.InOutSine }
            NumberAnimation { to: 18; duration: 29000 / root.flowK; easing.type: Easing.InOutSine }
        }
    }

    // 3. scattering -----------------------------------------------------------
    Rectangle {                         // blue light entering along the top
        width: parent.width
        height: parent.height * 0.34
        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.rgba(0.50, 0.70, 1.00, 0.19 * root.scatterK * root.coolK) }
            GradientStop { position: 1.0; color: "transparent" }
        }
    }
    Rectangle {                         // ... and along the left edge
        width: parent.width * 0.16
        height: parent.height
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0; color: Qt.rgba(0.45, 0.66, 1.00, 0.18 * root.scatterK * root.coolK) }
            GradientStop { position: 1.0; color: "transparent" }
        }
    }
    RadialGradient {                    // inner bloom: pale, neutral-cool, behind the content
        width: root.width * 0.95
        height: root.height * 0.95
        x: root.width * 0.46 - width / 2
        y: root.height * 0.40 - height / 2
        horizontalRadius: width / 2
        verticalRadius: height / 2
        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.rgba(root.bloomColor.r, root.bloomColor.g, root.bloomColor.b, 0.20 * root.scatterK) }
            GradientStop { position: 0.6; color: Qt.rgba(root.bloomColor.r, root.bloomColor.g, root.bloomColor.b, 0.06 * root.scatterK) }
            GradientStop { position: 1.0; color: "transparent" }
        }
    }
    RadialGradient {                    // warm transmitted glow, low in the body
        width: root.width * 1.05
        height: root.height * 0.70
        x: root.width * 0.55 - width / 2
        y: root.height * 0.98 - height / 2
        horizontalRadius: width / 2
        verticalRadius: height / 2
        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.rgba(1.00, 0.78, 0.52, 0.17 * root.scatterK * root.warmK) }
            GradientStop { position: 0.6; color: Qt.rgba(1.00, 0.70, 0.45, 0.05 * root.scatterK * root.warmK) }
            GradientStop { position: 1.0; color: "transparent" }
        }
    }

    // 5a. slow sheen ------------------------------------------------------------
    Item {
        anchors.fill: parent
        clip: true
        visible: root.sheenOn
        Rectangle {
            id: sheen
            width: Math.max(260, root.width * 0.34)
            height: root.height * 1.9
            y: -root.height * 0.45
            rotation: 16
            x: -width + root.width * 0.62          // resting position when not animated
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: "transparent" }
                GradientStop { position: 0.5; color: Qt.rgba(0.85, 0.92, 1.0, Math.min(0.5, 0.05 * root.shine / 0.60)) }
                GradientStop { position: 1.0; color: "transparent" }
            }
            SequentialAnimation on x {
                running: root.running && root.sheenOn
                loops: Animation.Infinite
                NumberAnimation { to: root.width; duration: 16000; easing.type: Easing.InOutSine }
                PauseAnimation { duration: 7000 }
                NumberAnimation { to: -sheen.width; duration: 0 }
            }
        }
    }

    // 4. grain: rim only -----------------------------------------------------
    Item {
        id: grainLayer
        anchors.fill: parent
        visible: root.grain.toString().length > 0 && root.grainAmount > 0.01
        layer.enabled: visible
        layer.effect: OpacityMask {
            maskSource: RadialGradient {            // opaque at the rim, clear in the middle
                width: grainLayer.width
                height: grainLayer.height
                horizontalRadius: width * 0.75
                verticalRadius: height * 0.80
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "#00000000" }
                    GradientStop { position: 0.55; color: "#00000000" }
                    GradientStop { position: 1.0; color: "#FF000000" }
                }
            }
        }
        Image {
            anchors.fill: parent
            source: root.grain
            fillMode: Image.Tile
            smooth: false
            opacity: 0.10 * root.grainAmount / 0.50
        }
    }

    // 6. readability veil -------------------------------------------------------
    Rectangle {
        anchors.fill: parent
        radius: root.cornerRadius
        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.rgba(0.02, 0.03, 0.06, Math.min(0.9, 0.28 * root.veilK)) }
            GradientStop { position: 0.55; color: Qt.rgba(0.02, 0.03, 0.06, Math.min(0.9, 0.24 * root.veilK)) }
            GradientStop { position: 1.0; color: Qt.rgba(0.01, 0.02, 0.04, Math.min(0.95, 0.52 * root.veilK)) }
        }
    }

    // 5b. specular rim ---------------------------------------------------------------
    Rectangle {                         // body edge, cool
        anchors.fill: parent
        radius: root.cornerRadius
        color: "transparent"
        border.width: 1
        border.color: Qt.rgba(0.72, 0.82, 1.0, Math.min(1, 0.24 * root.rimK))
    }
    Rectangle {                         // lit upper lip
        x: root.cornerRadius
        width: root.width - root.cornerRadius * 2
        y: 1
        height: 1
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0; color: "transparent" }
            GradientStop { position: 0.3; color: Qt.rgba(1, 1, 1, Math.min(1, 0.34 * root.rimK)) }
            GradientStop { position: 0.7; color: Qt.rgba(0.85, 0.92, 1, Math.min(1, 0.18 * root.rimK)) }
            GradientStop { position: 1.0; color: "transparent" }
        }
    }
}
