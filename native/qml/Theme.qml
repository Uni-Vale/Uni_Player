pragma Singleton
import QtQuick

QtObject {
    // Global switch for UI animations (Settings -> Interface).
    property bool animations: true
    // Hint plates: epoch bumps dismiss every visible plate (click, panel or
    // dialog opened, window deactivated); serial makes the newest plate the
    // only visible one.
    property int hintEpoch: 0
    property int hintSerial: 0
    // Window-level Item that hosts the visible hint plates (set by Main).
    property Item hintLayer: null
    // True while any panel/dialog is open.  Everything outside that overlay
    // (the player behind it) must not react to the cursor or show hints.
    property bool baseBlocked: false
    function covered(item) {
        if (!baseBlocked)
            return false;
        for (var p = item; p; p = p.parent) {
            if (p.isOverlay === true)
                return false;
        }
        return true;
    }
    readonly property color background: "#0A0D14"
    readonly property color surface: "#121824"
    readonly property color surfaceRaised: "#192131"
    readonly property color textPrimary: "#F4F7FC"
    // 0 = standard body, 1 = Aerogel body (driven by Main).  Aerogel is a
    // luminous body, so the secondary text tones are lifted to keep their
    // contrast; the shift follows the style cross-fade.
    property real aeroMix: 0
    function _mix(a, b) { return a + (b - a) * aeroMix; }
    readonly property color textSecondary: Qt.rgba(_mix(0.663, 0.790), _mix(0.702, 0.825), _mix(0.769, 0.890), 1)   // #A9B3C4 -> #C9D3E3
    readonly property color textMuted: Qt.rgba(_mix(0.431, 0.625), _mix(0.478, 0.680), _mix(0.557, 0.775), 1)       // #6E7A8E -> #A0ADC6
    readonly property color accent: "#FFB45E"
    readonly property color accentSoft: "#FFD39A"
    readonly property color accentDeep: "#F28A3C"
    readonly property color blue: "#7FA6FF"
    readonly property color danger: "#FF7A7A"
    readonly property color success: "#64D7A4"
    readonly property color track: "#2B3445"
    readonly property color border: "#24FFFFFF"
    readonly property color glass: "#B8141A26"
    readonly property int radiusLarge: 24
    readonly property int radiusMedium: 16
    readonly property int radiusSmall: 10
    // Must match WINDOW_CORNER_RADIUS in uni_audio/ui/window_effects.py and
    // the native window QRegion so compositor blur and the QML glass surface
    // have exactly the same geometry.
    property int radiusWindow: 24
    readonly property int radiusCover: 22
    readonly property string fontFamily: Qt.platform.os === "windows" ? "Segoe UI" : "Noto Sans"
    readonly property string monoFamily: Qt.platform.os === "windows" ? "Cascadia Mono" : "DejaVu Sans Mono"
}
