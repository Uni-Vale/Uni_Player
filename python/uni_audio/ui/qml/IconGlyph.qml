import QtQuick

Item {
    id: root
    property string name: "play"
    property color color: "#FFFFFF"
    property real lineWidth: 2.0
    property real iconScale: 1.0

    // --- sprite animation -------------------------------------------------
    // hovered:  drives the animation (a parent button binds it to its hover
    //           state; autoHover makes a standalone icon react to the cursor).
    // hoverAmt: 0..1, smoothly follows `hovered` (for "pose" changes such as the
    //           folder opening or the plus turning).
    // pulse:    0..1 one-shot timeline replayed on hover-in, hover-out and on
    //           restartPulse() (for motion such as the wave or the shuffle flip).
    // dir:      +1 after hover-in, -1 after hover-out (motion can reverse).
    property bool hovered: false
    property bool autoHover: false
    property real hoverAmt: 0.0
    property real pulse: 0.0
    property int dir: 1
    property bool animated: true
    Behavior on hoverAmt { NumberAnimation { duration: Theme.animations ? 240 : 0; easing.type: Easing.OutCubic } }

    // A running animation is never cut short: a trigger that arrives meanwhile
    // is remembered, and once the animation has finished it is replayed only
    // if it still matters (the hover state really differs, or a click asked
    // for it).  Wiggling the mouse therefore cannot stack up or restart
    // animations - at most one follow-up plays.
    property int animDir: 1            // direction latched when an animation starts
    property bool playedHovered: false
    property bool replayPending: false
    property bool replayForced: false

    function restartPulse(forced) {
        if (!animated) return;
        if (pulseAnim.running) {
            replayPending = true;
            if (forced === true) replayForced = true;
            return;
        }
        startPulse();
    }
    function startPulse() {
        replayPending = false;
        replayForced = false;
        playedHovered = hovered;
        animDir = hovered ? 1 : -1;
        root.pulse = 0.0;
        pulseAnim.start();
        if (name === "repeat" && repeatMode !== 0 && !dotAnim.running) {
            dotAngle = -Math.PI / 4;
            dotAnim.to = -Math.PI / 4 + (repeatMode === 1 ? -2 : 2) * Math.PI;
            dotAnim.duration = Theme.animations ? (repeatMode === 1 ? 950 : 470) : 0;
            dotAnim.restart();
        }
    }
    NumberAnimation {
        id: pulseAnim
        target: root
        property: "pulse"
        from: 0.0
        to: 1.0
        duration: Theme.animations ? 720 : 0
        easing.type: Easing.Linear
        onFinished: {
            if (root.replayPending && (root.replayForced || root.hovered !== root.playedHovered))
                root.startPulse();
            else
                root.replayPending = false;
        }
    }
    onHoveredChanged: {
        hoverAmt = hovered ? 1.0 : 0.0;
        dir = hovered ? 1 : -1;
        restartPulse(false);
    }

    // --- repeat: the arrowhead orbits the ring and erases a window around itself ---------------------
    // repeatMode 0 = off (dot fades out), 1 = whole queue (one lap counter-
    // clockwise), 2 = single track (one lap clockwise, faster than the ring).
    property int repeatMode: 0
    property int dotMode: 0
    property real dotAngle: -Math.PI / 4
    property real dotAlpha: 0.0
    function syncDot() {
        if (dotAnim.running) return;          // finish the lap first
        if (dotMode === repeatMode) return;
        dotMode = repeatMode;
        if (repeatMode === 0) {
            dotFade.to = 0.0;
            dotFade.restart();
            return;
        }
        dotFade.to = 1.0;
        dotFade.restart();
        dotAngle = -Math.PI / 4;
        dotAnim.to = -Math.PI / 4 + (repeatMode === 1 ? -2 : 2) * Math.PI;
        dotAnim.duration = Theme.animations ? (repeatMode === 1 ? 950 : 470) : 0;
        dotAnim.restart();
    }
    onRepeatModeChanged: syncDot()
    NumberAnimation { id: dotAnim; target: root; property: "dotAngle"; easing.type: Easing.InOutSine
        onFinished: { root.dotAngle = -Math.PI / 4; root.syncDot(); } }
    NumberAnimation { id: dotFade; target: root; property: "dotAlpha"; duration: Theme.animations ? 320 : 0; easing.type: Easing.InOutQuad }

    // --- shuffle: sine "conveyor" between crossed and straight arrows -----------
    property bool shuffleOn: false
    property real morph: 1.0               // 1 crossed (on) .. 0 straight (off)
    NumberAnimation { id: morphAnim; target: root; property: "morph"; duration: Theme.animations ? 720 : 0; easing.type: Easing.InOutSine }
    onShuffleOnChanged: {
        morphAnim.stop();
        morphAnim.to = shuffleOn ? 1.0 : 0.0;
        morphAnim.start();
        if (!pulseAnim.running) restartPulse(true);
    }

    Component.onCompleted: {
        if (name === "shuffle") morph = shuffleOn ? 1.0 : 0.0;
        dotMode = repeatMode;
        dotAlpha = repeatMode === 0 ? 0.0 : 1.0;
    }
    HoverHandler {
        enabled: root.autoHover && !Theme.covered(root)
        onHoveredChanged: root.hovered = hovered
    }

    implicitWidth: 24
    implicitHeight: 24

    Canvas {
        id: canvas
        anchors.fill: parent
        antialiasing: true
        renderStrategy: Canvas.Cooperative

        onPaint: {
            var ctx = getContext("2d");
            ctx.clearRect(0, 0, width, height);
            if (width <= 0 || height <= 0) return;
            var s = Math.min(width, height) / 24.0 * root.iconScale;
            var ox = (width - 24 * s) / 2;
            var oy = (height - 24 * s) / 2;
            ctx.save();
            ctx.translate(ox, oy);
            ctx.scale(s, s);
            ctx.strokeStyle = root.color;
            ctx.fillStyle = root.color;
            ctx.lineWidth = root.lineWidth;
            ctx.lineCap = "round";
            ctx.lineJoin = "round";

            function line(x1, y1, x2, y2) {
                ctx.beginPath(); ctx.moveTo(x1, y1); ctx.lineTo(x2, y2); ctx.stroke();
            }
            var h = root.hoverAmt;
            var p = root.pulse;
            var env = Math.sin(Math.PI * p);              // 0 -> 1 -> 0
            var eased = p < 0.5 ? 2 * p * p : 1 - Math.pow(-2 * p + 2, 2) / 2;
            function clamp(v, lo, hi) { return Math.max(lo, Math.min(hi, v)); }
            function poly(points, close, fill) {
                ctx.beginPath();
                ctx.moveTo(points[0], points[1]);
                for (var i = 2; i < points.length; i += 2) ctx.lineTo(points[i], points[i + 1]);
                if (close) ctx.closePath();
                if (fill) ctx.fill(); else ctx.stroke();
            }

            switch (root.name) {
            case "play":
                poly([8, 4.5, 20, 12, 8, 19.5], true, true);
                break;
            case "pause":
                ctx.fillRect(7, 5, 3.6, 14);
                ctx.fillRect(13.4, 5, 3.6, 14);
                break;
            case "stop":
                ctx.fillRect(6.5, 6.5, 11, 11);
                break;
            case "next":
                poly([5, 5, 15.5, 12, 5, 19], true, true);
                ctx.fillRect(17, 5, 2.6, 14);
                break;
            case "prev":
                poly([19, 5, 8.5, 12, 19, 19], true, true);
                ctx.fillRect(4.4, 5, 2.6, 14);
                break;
            case "close":
                line(6, 6, 18, 18); line(18, 6, 6, 18);
                break;
            case "minimize":
                line(5, 12, 19, 12);
                break;
            case "plus":
                // quarter turn while hovered, with a small pop on the way
                ctx.translate(12, 12);
                ctx.rotate(Math.PI / 2 * h);
                ctx.scale(1 + 0.12 * env, 1 + 0.12 * env);
                ctx.translate(-12, -12);
                line(12, 5, 12, 19); line(5, 12, 19, 12);
                break;
            case "download":
                var dy = 2.4 * env;
                line(5, 15, 5, 19); line(5, 19, 19, 19); line(19, 19, 19, 15);
                line(12, 4 + dy, 12, 14 + dy);
                poly([7.8, 10.6 + dy, 12, 14.8 + dy, 16.2, 10.6 + dy], false, false);
                break;
            case "folder":
                // back panel with the tab, then a front flap that swings open
                ctx.beginPath();
                ctx.moveTo(3.5, 19);
                ctx.lineTo(3.5, 6);
                ctx.lineTo(9.5, 6);
                ctx.lineTo(11.5, 8.5);
                ctx.lineTo(20.5, 8.5);
                ctx.lineTo(20.5, 12);
                ctx.stroke();
                ctx.beginPath();
                ctx.moveTo(3.5, 19);
                ctx.lineTo(20.5, 19);
                ctx.lineTo(20.5 + 2.2 * h, 11.2 - 0.3 * h);
                ctx.lineTo(3.5 + 2.2 * h, 11.2 - 0.3 * h);
                ctx.closePath();
                ctx.stroke();
                break;
            case "queue":
                // rows slide out and back one after another
                var q0 = 3.2 * Math.sin(Math.PI * clamp(p * 1.5, 0, 1)) * root.animDir;
                var q1 = 3.2 * Math.sin(Math.PI * clamp(p * 1.5 - 0.2, 0, 1)) * root.animDir;
                var q2 = 3.2 * Math.sin(Math.PI * clamp(p * 1.5 - 0.4, 0, 1)) * root.animDir;
                line(4 + q0, 7, 20 + q0, 7);
                line(4 + q1, 12, 20 + q1, 12);
                line(4 + q2, 17, 14 + q2, 17);
                ctx.beginPath(); ctx.arc(17.5 + q2, 17, 1.7, 0, Math.PI * 2); ctx.fill();
                break;
            case "repeat":
                // The arrowhead is the orbiting marker.  The ring is drawn as
                // arcs minus a window around the marker, so the marker eats a
                // piece of the ring while it sits on it; round caps keep the
                // cut ends convex.  Off: the arrowhead stays put, dimmed.
                var TAU = Math.PI * 2;
                var ringRot = root.animDir * TAU * eased;
                var lapping = dotAnim.running;
                var mAng = lapping ? root.dotAngle : (-Math.PI / 4 + ringRot);
                var mDir = lapping ? (root.dotMode === 1 ? -1 : 1) : 1;
                var a0 = Math.PI * 0.15 + ringRot, a1 = Math.PI * 1.35 + ringRot;
                var win = 0.5;                      // half-width of the erased window, rad
                function wrap(v) { v = v % TAU; return v < 0 ? v + TAU : v; }
                // ring interval in [0, len], marker window as offsets from a0
                var len = a1 - a0;
                var wc = wrap(mAng - a0);
                var segs = [[0, len]];
                function cut(lo, hi) {
                    var out = [];
                    for (var i = 0; i < segs.length; i++) {
                        var sg = segs[i];
                        if (hi <= sg[0] || lo >= sg[1]) { out.push(sg); continue; }
                        if (lo > sg[0]) out.push([sg[0], lo]);
                        if (hi < sg[1]) out.push([hi, sg[1]]);
                    }
                    segs = out;
                }
                var capPad = root.lineWidth / 2 / 7.2;
                cut(wc - win, wc + win);
                cut(wc - win + TAU, wc + win + TAU);
                cut(wc - win - TAU, wc + win - TAU);
                for (var si = 0; si < segs.length; si++) {
                    if (segs[si][1] - segs[si][0] < 0.02) continue;
                    ctx.beginPath();
                    ctx.arc(12, 12, 7.2, a0 + segs[si][0], a0 + segs[si][1]);
                    ctx.stroke();
                }
                var ma = 0.55 + 0.45 * root.dotAlpha;
                ctx.globalAlpha = ma;
                var px = 12 + 7.2 * Math.cos(mAng), py = 12 + 7.2 * Math.sin(mAng);
                var tx = -Math.sin(mAng) * mDir, ty = Math.cos(mAng) * mDir;
                var nx = Math.cos(mAng), ny = Math.sin(mAng);
                poly([px + 2.6 * tx, py + 2.6 * ty,
                      px - 1.6 * tx + 2.3 * nx, py - 1.6 * ty + 2.3 * ny,
                      px - 1.6 * tx - 2.3 * nx, py - 1.6 * ty - 2.3 * ny], true, true);
                ctx.globalAlpha = 1;
                break;
            case "shuffle":
                // Two arrows that slide forward along a travelling sine wave and
                // stay in place.  morph 1: the lanes cross; morph 0: straight and
                // parallel.  One full wave period (p: 0 -> 1) per animation.
                var mo = root.morph;
                var wavePhase = 2 * Math.PI * p;
                for (var lane = -1; lane <= 1; lane += 2) {
                    var pts = [];
                    for (var i = 0; i <= 20; i++) {
                        var u = i / 20;
                        var yy = 12 + lane * (3.4 * (1 - mo) + 5.0 * mo * Math.cos(Math.PI * u - wavePhase));
                        pts.push(4 + 16 * u, yy);
                    }
                    ctx.beginPath();
                    ctx.moveTo(pts[0], pts[1]);
                    for (var k = 2; k < pts.length; k += 2) ctx.lineTo(pts[k], pts[k + 1]);
                    ctx.stroke();
                    var ex = pts[pts.length - 2], ey = pts[pts.length - 1];
                    var tx = ex - pts[pts.length - 4], ty = ey - pts[pts.length - 3];
                    var tl = Math.sqrt(tx * tx + ty * ty) || 1;
                    tx /= tl; ty /= tl;
                    var nx = -ty, ny = tx;
                    poly([ex + tx * 1.6, ey + ty * 1.6,
                          ex - tx * 2.0 + nx * 2.7, ey - ty * 2.0 + ny * 2.7,
                          ex - tx * 2.0 - nx * 2.7, ey - ty * 2.0 - ny * 2.7], true, true);
                }
                break;
            case "volume":
                ctx.beginPath();
                ctx.moveTo(4, 10); ctx.lineTo(8, 10); ctx.lineTo(12.5, 6);
                ctx.lineTo(12.5, 18); ctx.lineTo(8, 14); ctx.lineTo(4, 14);
                ctx.closePath(); ctx.fill();
                ctx.beginPath(); ctx.arc(13.5, 12, 4.2 + 1.2 * env, -Math.PI * 0.35, Math.PI * 0.35); ctx.stroke();
                ctx.globalAlpha = clamp(0.45 + 0.55 * Math.sin(Math.PI * clamp(p * 1.4 - 0.2, 0, 1)) + 0.0 * h, 0.35, 1);
                ctx.beginPath(); ctx.arc(13.5, 12, 7.5 + 1.2 * env, -Math.PI * 0.35, Math.PI * 0.35); ctx.stroke();
                ctx.globalAlpha = 1;
                break;
            case "effects":
                line(4, 7, 20, 7); line(4, 12, 20, 12); line(4, 17, 20, 17);
                // knobs glide along their rails
                ctx.beginPath(); ctx.arc(9 + 7 * h, 7, 2, 0, Math.PI * 2); ctx.fill();
                ctx.beginPath(); ctx.arc(16 - 8 * h, 12, 2, 0, Math.PI * 2); ctx.fill();
                ctx.beginPath(); ctx.arc(11 + 6 * h, 17, 2, 0, Math.PI * 2); ctx.fill();
                break;
            case "blur":
                // the soft discs drift apart while the sharp ring breathes
                var spread = 2.4 * h + 1.2 * env;
                ctx.globalAlpha = 0.55;
                ctx.beginPath(); ctx.arc(9 - spread, 12 + 0.8 * env, 5.5, 0, Math.PI * 2); ctx.fill();
                ctx.globalAlpha = 0.35;
                ctx.beginPath(); ctx.arc(15 + spread, 12 + 0.8 * env, 5.5, 0, Math.PI * 2); ctx.fill();
                ctx.globalAlpha = 1;
                ctx.beginPath(); ctx.arc(12, 8.5 - 0.8 * h, 4.2 + 1.3 * env, 0, Math.PI * 2); ctx.stroke();
                break;
            case "opacity":
                ctx.beginPath(); ctx.arc(12, 12, 7.5, 0, Math.PI * 2); ctx.stroke();
                ctx.beginPath(); ctx.arc(12, 12, 7.5, Math.PI * 0.5, Math.PI * 1.5); ctx.fill();
                break;
            case "check":
                poly([5, 12.5, 10, 17.5, 19.5, 7], false, false);
                break;
            case "chevronDown":
                line(6, 9, 12, 15); line(18, 9, 12, 15);
                break;
            case "chevronUp":
                line(6, 15, 12, 9); line(18, 15, 12, 9);
                break;
            case "speaker":
                ctx.beginPath(); ctx.moveTo(4, 9); ctx.lineTo(8, 9); ctx.lineTo(13, 5);
                ctx.lineTo(13, 19); ctx.lineTo(8, 15); ctx.lineTo(4, 15); ctx.closePath(); ctx.fill();
                // sound waves appear on hover and ripple outwards
                ctx.globalAlpha = clamp(h * (0.55 + 0.45 * Math.sin(2 * Math.PI * p)), 0, 1);
                ctx.beginPath(); ctx.arc(13.5, 12, 4.6 + 1.0 * env, -Math.PI * 0.32, Math.PI * 0.32); ctx.stroke();
                ctx.globalAlpha = clamp(h * (0.55 + 0.45 * Math.sin(2 * Math.PI * p - 1.2)), 0, 1);
                ctx.beginPath(); ctx.arc(13.5, 12, 8.0 + 1.4 * env, -Math.PI * 0.32, Math.PI * 0.32); ctx.stroke();
                ctx.globalAlpha = 1;
                break;
            case "wave":
                // five bars; a travelling sine wave runs through them on every
                // hover-in / hover-out, then they settle on their resting height
                var halves = [2, 5, 8, 4, 1];
                for (var b = 0; b < 5; b++) {
                    var swing = (2.0 + halves[b] * 0.5) * env * Math.sin(2 * Math.PI * p * 1.5 * root.animDir - b * 1.1);
                    var hh = clamp(halves[b] + swing, 0.8, 9.5);
                    line(4 + b * 4, 12 - hh, 4 + b * 4, 12 + hh);
                }
                break;
            case "settings":
                // gear: ring + eight teeth, turns a little on hover
                var gr = 0.7 * h;
                ctx.beginPath(); ctx.arc(12, 12, 3.2, 0, Math.PI * 2); ctx.stroke();
                ctx.beginPath(); ctx.arc(12, 12, 6.6, 0, Math.PI * 2); ctx.stroke();
                for (var t = 0; t < 8; t++) {
                    var ang = t * Math.PI / 4 + gr;
                    line(12 + Math.cos(ang) * 6.6, 12 + Math.sin(ang) * 6.6,
                         12 + Math.cos(ang) * 9.4, 12 + Math.sin(ang) * 9.4);
                }
                break;
            case "broadcast":
                // antenna dot with radio waves that ripple on hover
                ctx.beginPath(); ctx.arc(12, 12, 2, 0, Math.PI * 2); ctx.fill();
                ctx.beginPath(); ctx.arc(12, 12, 5.5 + 0.8 * env, -Math.PI * 0.6, Math.PI * 0.6); ctx.stroke();
                ctx.beginPath(); ctx.arc(12, 12, 5.5 + 0.8 * env, Math.PI * 0.4, Math.PI * 1.6); ctx.stroke();
                ctx.beginPath(); ctx.arc(12, 12, 9.2 + 0.8 * env, -Math.PI * 0.5, Math.PI * 0.5); ctx.stroke();
                ctx.beginPath(); ctx.arc(12, 12, 9.2 + 0.8 * env, Math.PI * 0.5, Math.PI * 1.5); ctx.stroke();
                break;
            case "clock":
                ctx.beginPath(); ctx.arc(12, 12, 8, 0, Math.PI * 2); ctx.stroke();
                line(12, 7.5, 12, 12); line(12, 12, 16, 14);
                break;
            default:
                ctx.beginPath(); ctx.arc(12, 12, 6, 0, Math.PI * 2); ctx.stroke();
            }
            ctx.restore();
        }

        Connections {
            target: root
            function onColorChanged() { canvas.requestPaint(); }
            function onNameChanged() { canvas.requestPaint(); }
            function onLineWidthChanged() { canvas.requestPaint(); }
            function onIconScaleChanged() { canvas.requestPaint(); }
            function onPulseChanged() { canvas.requestPaint(); }
            function onMorphChanged() { canvas.requestPaint(); }
            function onDotAngleChanged() { canvas.requestPaint(); }
            function onDotAlphaChanged() { canvas.requestPaint(); }
            function onHoverAmtChanged() { canvas.requestPaint(); }
        }
    }

    onWidthChanged: canvas.requestPaint()
    onHeightChanged: canvas.requestPaint()
}
