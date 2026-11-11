// DualSense art for the game's controller guide (the pause menu's "how to drive" picture). PS5 port, D-068 / D-073.
//
// A DualSense (CFI-ZCT1) seen from the front, drawn from our own geometry (millimetres, below) in the look of the
// game's controller pictures: a grey body with a vertical gradient, fine grain and a black outline, thin black inner
// lines, dark buttons with light symbols, the controls that matter in yellow (#F4B71F) with 3 px yellow callout lines
// to white tags with a translucent black border. Nothing of Nintendo's or Sony's art is used: every shape is a number
// in this file; from the game's picture only colours, line weights and the places of its tags were read, as numbers
// (the game writes its labels beside the tags, so they must stay where they are). No PlayStation logo.
//
// Vector drawing: Core Graphics paths (cubic Beziers), rendered at 4x and averaged down in premultiplied space, then
// grain, straight alpha, colours bled into the transparent pixels (as the game's picture has them).
//
// The runtime (mkwr/runtime/ui/glyphs/pad_art.c) puts these in place of the game's GuideController_00..03, 08, 09
// textures (1263x660 ASTC 4x4 sRGB) as they are uploaded; tools/ps5/build-mkwr.sh runs this into the title's
// game/padart/. Pictures:
//   stick_<face>   steering with the stick: L1, R1, the left stick, and the face button that is A (cross or circle)
//   tilt_<face>    steering by tilting (motion): L1, R1, the A button, curved arrows either side
//
// Usage:  swiftc -O -swift-version 5 tools/ps5/pad_art.swift -o pad_art && ./pad_art OUT_DIR [--png-only]
// writes OUT_DIR/<name>.png (upright, straight alpha) and OUT_DIR/<name>.astc (ASTC 4x4 by macOS ImageIO `sips`, rows
// top-down as the game's storage has them; ImageIO writes images bottom-up, so it is given the picture flipped).
// Options for looking at variants: --body LIGHT,DARK (grey at the body's top and bottom, default 210,142; the game's own grey is 140,78),
// --only NAME.

import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let W = 1263, H = 660          // the game's GuideController textures
let SS = 4                     // supersampling

// ---- the game's look, as numbers read off its picture
let yellow = (244.0, 183.0, 31.0)   // highlighted controls and callout lines
let ink = 33.0                      // tag letters
let symbolGrey = 176.0              // symbols on dark buttons
let buttonGrey = (68.0, 58.0)       // dark buttons, top to bottom
var bodyGrey = (210.0, 142.0)       // body gradient between gradY.0 and gradY.1 (the game's grey pad: 140, 78)
let gradY = (205.0, 565.0)
let darkGrey = (66.0, 40.0)         // the black centre piece, between the same rows
let outlineW = 3.3                  // the silhouette
let lineW = 1.5                     // inner lines
let buttonLineW = 1.8               // button outlines
let calloutW = 3.0
let tagBorder = 4.0                 // tags: black at 75 %, 4 px
let tagBorderAlpha = 0.75
let grainSigma = 2.1

// ---- where the game's tags are (pixels; the labels are written beside them)
let tagL = CGRect(x: 451, y: 60, width: 91, height: 65)
let tagR = CGRect(x: 722, y: 60, width: 91, height: 65)
let tagCalloutX = (496.5, 766.5)    // the vertical callouts under the tags
let tagCalloutY = 137.0
let faceTagY = 315.0
let faceTagX = (stick: 965.0, tilt: 1049.0)   // circle, 80 across
let faceTagR = 40.0
let stickIcon = CGRect(x: 256, y: 278, width: 81, height: 76)
let stickCalloutStart = CGPoint(x: 351, y: 316)
let tiltArrowBox = CGRect(x: 285, y: 225, width: 71, height: 306)   // left one; the right one is its mirror image

// ---- the controller's place: millimetres to pixels. 160 mm wide; the face buttons' centre on the A tag's row.
let cx = 631.5
let mm = 3.2
let faceY = 29.5                    // mm from the top: d-pad and face button centres
let top = faceTagY - faceY * mm

func P(_ x: Double, _ y: Double, _ sx: Double = 1) -> CGPoint { CGPoint(x: cx + sx * mm * x, y: top + mm * y) }

// ---- drawing context (y down, units = final pixels)
let space = CGColorSpace(name: CGColorSpace.sRGB)!
func makeContext() -> CGContext {
    let c = CGContext(data: nil, width: W * SS, height: H * SS, bitsPerComponent: 8, bytesPerRow: W * SS * 4, space: space,
                      bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    c.translateBy(x: 0, y: CGFloat(H * SS))
    c.scaleBy(x: CGFloat(SS), y: -CGFloat(SS))
    c.setShouldAntialias(true)
    c.setAllowsAntialiasing(true)
    return c
}
var g = makeContext()

func grey(_ v: Double, _ a: Double = 1) -> CGColor { CGColor(colorSpace: space, components: [v / 255, v / 255, v / 255, a])! }
func rgb(_ c: (Double, Double, Double), _ a: Double = 1) -> CGColor {
    CGColor(colorSpace: space, components: [c.0 / 255, c.1 / 255, c.2 / 255, a])!
}
let black = grey(0)
let yellowC = rgb(yellow)

func fill(_ p: CGPath, _ c: CGColor, evenOdd: Bool = false) {
    g.addPath(p); g.setFillColor(c); g.fillPath(using: evenOdd ? .evenOdd : .winding)
}
func stroke(_ p: CGPath, _ c: CGColor, _ w: Double, cap: CGLineCap = .butt, join: CGLineJoin = .round) {
    g.addPath(p); g.setStrokeColor(c); g.setLineWidth(w); g.setLineCap(cap); g.setLineJoin(join); g.setMiterLimit(4)
    g.strokePath()
}
/// A vertical grey gradient inside a path: grey a at row ya, b at row yb.
func gradient(_ p: CGPath, _ a: Double, _ ya: Double, _ b: Double, _ yb: Double) {
    g.saveGState()
    g.addPath(p); g.clip()
    let gr = CGGradient(colorsSpace: space, colors: [grey(a), grey(b)] as CFArray, locations: [0, 1])!
    g.drawLinearGradient(gr, start: CGPoint(x: 0, y: ya), end: CGPoint(x: 0, y: yb),
                         options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
    g.restoreGState()
}
func bodyAt(_ y: Double) -> Double { bodyGrey.0 + (bodyGrey.1 - bodyGrey.0) * (y - gradY.0) / (gradY.1 - gradY.0) }
func bodyGradient(_ p: CGPath, lift: Double = 0) {
    gradient(p, bodyGrey.0 + lift, gradY.0, bodyGrey.1 + lift, gradY.1)
}
func clipped(_ p: CGPath, _ body: () -> Void) {
    g.saveGState(); g.addPath(p); g.clip(); body(); g.restoreGState()
}

// ---- paths
/// A closed outline symmetric about the controller's centre line, from its right half: a start point and cubic
/// segments (6 numbers: two control points and the end) or lines (2 numbers), in millimetres.
func symmetric(_ start: (Double, Double), _ segs: [[Double]]) -> CGPath {
    var pts: [(CGPoint, CGPoint, CGPoint, CGPoint)] = []   // p0 c1 c2 p1 in mm
    var cur = CGPoint(x: start.0, y: start.1)
    for s in segs {
        let end = CGPoint(x: s[s.count - 2], y: s[s.count - 1])
        if s.count == 6 {
            pts.append((cur, CGPoint(x: s[0], y: s[1]), CGPoint(x: s[2], y: s[3]), end))
        } else {
            pts.append((cur, CGPoint(x: cur.x + (end.x - cur.x) / 3, y: cur.y + (end.y - cur.y) / 3),
                        CGPoint(x: cur.x + (end.x - cur.x) * 2 / 3, y: cur.y + (end.y - cur.y) * 2 / 3), end))
        }
        cur = end
    }
    let p = CGMutablePath()
    p.move(to: P(start.0, start.1))
    for s in pts { p.addCurve(to: P(s.3.x, s.3.y), control1: P(s.1.x, s.1.y), control2: P(s.2.x, s.2.y)) }
    p.addLine(to: P(cur.x, cur.y, -1))
    for s in pts.reversed() { p.addCurve(to: P(s.0.x, s.0.y, -1), control1: P(s.2.x, s.2.y, -1), control2: P(s.1.x, s.1.y, -1)) }
    p.closeSubpath()
    return p
}

/// One side's path in millimetres (sx = -1 mirrors it): "m", "l", "c" and "z" steps.
final class Side {
    let p = CGMutablePath()
    let sx: Double
    init(_ sx: Double) { self.sx = sx }
    @discardableResult func m(_ x: Double, _ y: Double) -> Side { p.move(to: P(x, y, sx)); return self }
    @discardableResult func l(_ x: Double, _ y: Double) -> Side { p.addLine(to: P(x, y, sx)); return self }
    @discardableResult func c(_ a: Double, _ b: Double, _ c: Double, _ d: Double, _ e: Double, _ f: Double) -> Side {
        p.addCurve(to: P(e, f, sx), control1: P(a, b, sx), control2: P(c, d, sx)); return self
    }
    @discardableResult func z() -> Side { p.closeSubpath(); return self }
}

func circle(_ c: CGPoint, _ r: Double) -> CGPath { CGPath(ellipseIn: CGRect(x: c.x - r, y: c.y - r, width: 2 * r, height: 2 * r), transform: nil) }

/// A closed polygon with rounded corners (one radius per corner).
func roundedPolygon(_ pts: [CGPoint], _ radii: [Double]) -> CGPath {
    let p = CGMutablePath()
    let n = pts.count
    let a = pts[n - 1], b = pts[0]
    p.move(to: CGPoint(x: (a.x + b.x) / 2, y: (a.y + b.y) / 2))
    for i in 0..<n { p.addArc(tangent1End: pts[i], tangent2End: pts[(i + 1) % n], radius: radii[i % radii.count]) }
    p.closeSubpath()
    return p
}

/// Points given about an origin, turned by a multiple of 90 degrees, in millimetres -> pixels.
func turned(_ pts: [(Double, Double)], quarter k: Int, about o: (Double, Double)) -> [CGPoint] {
    pts.map { q in
        var (x, y) = q
        for _ in 0..<k { (x, y) = (-y, x) }
        return P(o.0 + x, o.1 + y)
    }
}

// ---- the DualSense, millimetres from its centre line (x) and its top (y). 160 wide, 106 tall.
// Right half of the silhouette of the shell, clockwise from the top centre.
let shell = symmetric((0, 1.9), [
    [14, 1.7, 26, 1.7, 36, 2.1],             // the top edge over the touchpad
    [47, 2.5, 57.5, 3.6, 64.2, 6.3],         // the wing's top, falling to the shoulder
    [70.4, 8.8, 74.2, 13.2, 75.8, 19.6],     // the shoulder
    [77.3, 25.8, 79.7, 34, 80, 44.5],        // out to the widest place
    [80.4, 56, 79.4, 69, 76.8, 80],          // the grip's outer side
    [74.6, 89, 72.6, 96.5, 68.2, 101.6],
    [63.6, 106.8, 54.6, 107.2, 50.6, 101.2], // the grip's round end
    [47, 95.8, 41.6, 84, 37.2, 76.6],        // its inner side
    [35.2, 73.2, 32.2, 70.6, 27.4, 70.6],    // into the lower edge of the centre
    [18, 70.6, 9, 70.9, 0, 70.9],
])

// The black centre piece, by its seam with the light shell (everything inside the seam, cut to the silhouette).
let seam = symmetric((0, -4), [
    [35.2, -4],
    [35.2, 2.1],
    [34.45, 13.5, 33.15, 22, 31.75, 29.2],   // down the touchpad's side, behind the light bar
    [31.2, 32.6, 32, 35.4, 34.2, 38.4],      // out under the wing ...
    [37.6, 42.9, 40.8, 47, 42.6, 52],        // ... around the stick
    [44.1, 56.6, 44.9, 60, 45.5, 64],
    [46.7, 72, 49.4, 82, 50.6, 89.5],        // down the grip's inner face
    [51.2, 93.8, 50.9, 97, 49.6, 99.7],      // to nothing near its end
    [44, 112],
    [0, 112],
])

let touchpad = symmetric((0, 3.3), [
    [14, 3.1, 25, 3.1, 30.4, 3.2],
    [32.5, 3.2, 33.6, 4.3, 33.3, 6.3],
    [32.5, 14, 31.2, 22, 29.8, 28.8],
    [28.9, 33.7, 26, 37.1, 20.6, 37.5],
    [13.5, 38, 7, 38.2, 0, 38.2],
])

func lightBar(_ sx: Double) -> CGPath {
    Side(sx).m(34.5, 7.2).c(33.75, 14.4, 32.45, 22.2, 31.05, 29.2).c(30.15, 34.1, 27.8, 37.5, 23.6, 38.65).p
}

/// L1 / R1 as they show above the shell from the front.
func bumper(_ sx: Double) -> CGPath {
    Side(sx).m(37.2, 6).l(37.2, 2.3)
        .c(40, 0.3, 44, -1.3, 49, -1.3)
        .c(57, -1.3, 65.2, 1.5, 70.5, 5.7)
        .c(72.5, 7.3, 72.95, 11.3, 74.19, 15.17)  // ends on the shoulder, along it
        .l(68, 14).l(50, 8).z().p
}

let stickC = (26.0, 54.6)
let stickWellR = 13.3, stickCapR = 9.7, stickDishR = 6.9
let dpadC = (-52.0, faceY)
let faceC = (52.0, faceY)
let faceOffset = 12.6, faceR = 5.5

enum Face: String { case cross, circle }
enum Kind: String { case stick, tilt }

func faceCentre(_ i: Int) -> CGPoint {   // 0 triangle (top), 1 circle (right), 2 cross (bottom), 3 square (left)
    let d = [(0.0, -1.0), (1.0, 0.0), (0.0, 1.0), (-1.0, 0.0)][i]
    return P(faceC.0 + d.0 * faceOffset, faceC.1 + d.1 * faceOffset)
}

/// PlayStation face symbols as plain line figures about a centre, half-size r pixels.
func faceSymbol(_ i: Int, _ c: CGPoint, _ r: Double) -> CGPath {
    let p = CGMutablePath()
    switch i {
    case 0:
        let h = r * 1.08
        p.move(to: CGPoint(x: c.x, y: c.y - h))
        p.addLine(to: CGPoint(x: c.x + h * 0.95, y: c.y + h * 0.62))
        p.addLine(to: CGPoint(x: c.x - h * 0.95, y: c.y + h * 0.62))
        p.closeSubpath()
    case 1:
        p.addEllipse(in: CGRect(x: c.x - r * 0.93, y: c.y - r * 0.93, width: r * 1.86, height: r * 1.86))
    case 2:
        let h = r * 0.82
        p.move(to: CGPoint(x: c.x - h, y: c.y - h)); p.addLine(to: CGPoint(x: c.x + h, y: c.y + h))
        p.move(to: CGPoint(x: c.x + h, y: c.y - h)); p.addLine(to: CGPoint(x: c.x - h, y: c.y + h))
    default:
        let h = r * 0.8
        p.addRect(CGRect(x: c.x - h, y: c.y - h, width: 2 * h, height: 2 * h))
    }
    return p
}

func darkButton(_ p: CGPath, _ y0: Double, _ y1: Double) {
    gradient(p, buttonGrey.0, y0, buttonGrey.1, y1)
    stroke(p, black, buttonLineW)
}

func controller(litStick: Bool, litFace: Int) {
    // the bumpers, behind the shell
    for sx in [-1.0, 1.0] {
        let b = bumper(sx)
        fill(b, yellowC)
        stroke(b, black, outlineW - 0.6)
    }
    // the shell and the black centre piece
    bodyGradient(shell)
    clipped(shell) {
        gradient(seam, darkGrey.0, P(0, 30).y, darkGrey.1, P(0, 100).y)
        stroke(seam, black, lineW)
        // the light bars beside the touchpad
        for sx in [-1.0, 1.0] {
            let lb = lightBar(sx)
            stroke(lb, black, 1.0 * mm + 2 * lineW, cap: .round)
            stroke(lb, grey(204), 1.0 * mm, cap: .round)
        }
        bodyGradient(touchpad, lift: 7)
        stroke(touchpad, black, lineW)
    }

    // sticks: the well, the cap with its rim, the dish
    for sx in [-1.0, 1.0] {
        let c = P(stickC.0, stickC.1, sx)
        let lit = litStick && sx < 0
        let well = circle(c, stickWellR * mm)
        gradient(well, 44, c.y - stickWellR * mm, 30, c.y + stickWellR * mm)
        stroke(well, black, lineW)
        let cap = circle(c, stickCapR * mm)
        gradient(cap, 84, c.y - stickCapR * mm, 62, c.y + stickCapR * mm)
        stroke(cap, black, buttonLineW)
        stroke(circle(c, stickCapR * mm - 3.2), black, 1.1)
        let dish = circle(c, stickDishR * mm)
        if lit {
            fill(dish, yellowC)
        } else {
            gradient(dish, 66, c.y - stickDishR * mm, 80, c.y + stickDishR * mm)
            stroke(dish, black, lineW)
        }
    }

    // PS button (a plain round button: no logo), mute button, speaker holes
    let ps = circle(P(0, 55.4), 3.5 * mm)
    gradient(ps, 80, P(0, 51.9).y, 62, P(0, 58.9).y)
    stroke(ps, black, lineW)
    let mute = CGPath(roundedRect: CGRect(x: cx - 4.4 * mm, y: P(0, 63.1).y, width: 8.8 * mm, height: 2.7 * mm),
                      cornerWidth: 1.35 * mm, cornerHeight: 1.35 * mm, transform: nil)
    gradient(mute, 80, P(0, 63.1).y, 64, P(0, 65.8).y)
    stroke(mute, black, lineW)
    for row in 0..<3 {
        let n = row == 1 ? 6 : 5
        for i in 0..<n {
            let x = (Double(i) - Double(n - 1) / 2) * 1.9
            fill(circle(P(x, 43.4 + Double(row) * 1.75), 1.15), grey(18))
        }
    }

    // Create and Options: slim pills leaning with the touchpad's sides
    for sx in [-1.0, 1.0] {
        let c = P(41.3, 10.8, sx)
        var t = CGAffineTransform(translationX: c.x, y: c.y).rotated(by: sx * 12.5 * .pi / 180)
        let pill = CGPath(roundedRect: CGRect(x: -1.75 * mm, y: -4.2 * mm, width: 3.5 * mm, height: 8.4 * mm),
                          cornerWidth: 1.75 * mm, cornerHeight: 1.75 * mm, transform: &t)
        darkButton(pill, c.y - 4.2 * mm, c.y + 4.2 * mm)
    }

    // d-pad: four separate keys pointing at the centre, in a cross-shaped well
    let wellHalf = 6.0, wellArm = 16.2
    let wellPts: [(Double, Double)] = [
        (-wellHalf, -wellArm), (wellHalf, -wellArm), (wellHalf, -wellHalf), (wellArm, -wellHalf), (wellArm, wellHalf),
        (wellHalf, wellHalf), (wellHalf, wellArm), (-wellHalf, wellArm), (-wellHalf, wellHalf), (-wellArm, wellHalf),
        (-wellArm, -wellHalf), (-wellHalf, -wellHalf),
    ]
    let well = roundedPolygon(wellPts.map { P(dpadC.0 + $0.0, dpadC.1 + $0.1) },
                              [3.4, 3.4, 2.2].map { $0 * mm })
    bodyGradient(well, lift: -9)
    stroke(well, black, lineW)
    let key: [(Double, Double)] = [(0, -3.5), (4.35, -7.85), (4.35, -14.6), (-4.35, -14.6), (-4.35, -7.85)]
    for k in 0..<4 {
        let p = roundedPolygon(turned(key, quarter: k, about: dpadC), [0.7, 1.0, 1.9, 1.9, 1.0].map { $0 * mm })
        darkButton(p, P(0, dpadC.1 - 14.6).y, P(0, dpadC.1 + 14.6).y)
    }

    // face buttons
    for i in 0..<4 {
        let c = faceCentre(i)
        let b = circle(c, faceR * mm)
        let sym = faceSymbol(i, c, 2.85 * mm)
        if i == litFace {
            fill(b, yellowC)
            stroke(sym, black, 1.6)
        } else {
            darkButton(b, c.y - faceR * mm, c.y + faceR * mm)
            stroke(sym, grey(symbolGrey), 1.7)
        }
    }

    stroke(shell, black, outlineW)
}

// ---- tags, icons, callouts
/// A white tag: black at 75 % for 4 px inside its outline, white within, a touch of shade towards the middle.
func tag(_ p: CGPath) {
    let b = p.boundingBoxOfPath
    clipped(p) {
        let gr = CGGradient(colorsSpace: space, colors: [grey(243), grey(252)] as CFArray, locations: [0.35, 1])!
        g.saveGState()
        g.translateBy(x: b.midX, y: b.midY); g.scaleBy(x: 1, y: b.height / b.width)
        g.drawRadialGradient(gr, startCenter: .zero, startRadius: 0, endCenter: .zero, endRadius: b.width / 2,
                             options: [.drawsAfterEndLocation])
        g.restoreGState()
        g.setBlendMode(.copy)
        stroke(p, grey(0, tagBorderAlpha), 2 * tagBorder)
        g.setBlendMode(.normal)
    }
}

/// The shoulder button tag in a box: the outer top corner rounder, the top falling a little towards the middle.
func shoulderTagPath(_ r: CGRect, outerLeft: Bool) -> CGPath {
    func q(_ x: Double, _ y: Double) -> CGPoint {
        CGPoint(x: outerLeft ? r.minX + x : r.maxX - x, y: r.minY + y)
    }
    let w = Double(r.width), h = Double(r.height)
    let p = CGMutablePath()
    p.move(to: q(0, 26))
    p.addCurve(to: q(27, 0.2), control1: q(0, 10.5), control2: q(10, 0.6))
    p.addCurve(to: q(w - 14, 4.4), control1: q(46, 0), control2: q(64, 1.6))
    p.addCurve(to: q(w, 19.5), control1: q(w - 5, 6.3), control2: q(w, 11))
    p.addLine(to: q(w, h - 14))
    p.addCurve(to: q(w - 13, h - 0.6), control1: q(w, h - 6), control2: q(w - 4.5, h - 1))
    p.addCurve(to: q(13, h - 0.6), control1: q(w - 32, h + 0.2), control2: q(32, h + 0.2))
    p.addCurve(to: q(0, h - 14), control1: q(4.5, h - 1), control2: q(0, h - 6))
    p.closeSubpath()
    return p
}

// Heavy letters, our own: cap height 1, y down, x from 0; (path, advance width).
func glyph(_ ch: Character) -> (CGPath, Double) {
    let p = CGMutablePath()
    func poly(_ pts: [(Double, Double)]) {
        p.move(to: CGPoint(x: pts[0].0, y: pts[0].1))
        for q in pts.dropFirst() { p.addLine(to: CGPoint(x: q.0, y: q.1)) }
        p.closeSubpath()
    }
    switch ch {
    case "L":
        poly([(0, 0), (0.31, 0), (0.31, 0.72), (0.72, 0.72), (0.72, 1), (0, 1)])
        return (p, 0.72)
    case "1":
        poly([(0.0, 0), (0.48, 0), (0.48, 1), (0.17, 1), (0.17, 0.27), (0.0, 0.27)])
        return (p, 0.48)
    case "R":
        p.move(to: CGPoint(x: 0, y: 0))
        p.addLine(to: CGPoint(x: 0.47, y: 0))
        p.addCurve(to: CGPoint(x: 0.83, y: 0.345), control1: CGPoint(x: 0.70, y: 0), control2: CGPoint(x: 0.83, y: 0.13))
        p.addCurve(to: CGPoint(x: 0.635, y: 0.635), control1: CGPoint(x: 0.83, y: 0.48), control2: CGPoint(x: 0.755, y: 0.585))
        p.addLine(to: CGPoint(x: 0.87, y: 1))
        p.addLine(to: CGPoint(x: 0.535, y: 1))
        p.addLine(to: CGPoint(x: 0.345, y: 0.69))
        p.addLine(to: CGPoint(x: 0.31, y: 0.69))
        p.addLine(to: CGPoint(x: 0.31, y: 1))
        p.addLine(to: CGPoint(x: 0, y: 1))
        p.closeSubpath()
        p.move(to: CGPoint(x: 0.31, y: 0.25))                       // the counter
        p.addLine(to: CGPoint(x: 0.31, y: 0.45))
        p.addLine(to: CGPoint(x: 0.43, y: 0.45))
        p.addCurve(to: CGPoint(x: 0.53, y: 0.35), control1: CGPoint(x: 0.495, y: 0.45), control2: CGPoint(x: 0.53, y: 0.41))
        p.addCurve(to: CGPoint(x: 0.43, y: 0.25), control1: CGPoint(x: 0.53, y: 0.29), control2: CGPoint(x: 0.495, y: 0.25))
        p.closeSubpath()
        return (p, 0.87)
    default:
        return (p, 0.3)
    }
}

func label(_ s: String, centre: CGPoint, capHeight: Double, gap: Double = 0.1) {
    let gs = s.map { glyph($0) }
    let total = gs.reduce(0) { $0 + $1.1 } + gap * Double(gs.count - 1)
    var x = centre.x - total * capHeight / 2
    for (path, adv) in gs {
        var t = CGAffineTransform(translationX: x, y: centre.y - capHeight / 2).scaledBy(x: capHeight, y: capHeight)
        let q = path.copy(using: &t)!
        fill(q, grey(ink), evenOdd: true)
        stroke(q, grey(ink), 1.2)       // soft corners, as the game's letters have
        x += (adv + gap) * capHeight
    }
}

func shoulderTags() {
    for (r, left, text, x) in [(tagL, true, "L1", tagCalloutX.0), (tagR, false, "R1", tagCalloutX.1)] {
        tag(shoulderTagPath(r, outerLeft: left))
        label(text, centre: CGPoint(x: r.midX + (left ? 0.5 : -0.5), y: r.midY + 0.5), capHeight: 31)
        let line = CGMutablePath()
        line.move(to: CGPoint(x: x, y: tagCalloutY)); line.addLine(to: CGPoint(x: x, y: P(0, 2).y))
        stroke(line, yellowC, calloutW)
    }
}

func faceTag(_ face: Face, x: Double) {
    let c = CGPoint(x: x, y: faceTagY)
    tag(circle(c, faceTagR))
    let p = CGMutablePath()
    switch face {
    case .cross:
        let h = 15.5
        p.move(to: CGPoint(x: c.x - h, y: c.y - h)); p.addLine(to: CGPoint(x: c.x + h, y: c.y + h))
        p.move(to: CGPoint(x: c.x + h, y: c.y - h)); p.addLine(to: CGPoint(x: c.x - h, y: c.y + h))
        stroke(p, grey(ink), 8, cap: .round)
    case .circle:
        stroke(circle(c, 17), grey(ink), 8)
    }
}

/// The stick icon of the "steer" callout: a mushroom, cap over stem.
func stickIconDraw() {
    let r = stickIcon
    let stem = CGMutablePath()
    let sx = Double(r.midX), sw = 20.5, sy = Double(r.minY) + 44, sb = Double(r.maxY)
    stem.move(to: CGPoint(x: sx - sw, y: sy))
    stem.addLine(to: CGPoint(x: sx + sw, y: sy))
    stem.addCurve(to: CGPoint(x: sx, y: sb), control1: CGPoint(x: sx + sw, y: sb - 6), control2: CGPoint(x: sx + 12, y: sb))
    stem.addCurve(to: CGPoint(x: sx - sw, y: sy), control1: CGPoint(x: sx - 12, y: sb), control2: CGPoint(x: sx - sw, y: sb - 6))
    stem.closeSubpath()
    tag(stem)
    tag(CGPath(ellipseIn: CGRect(x: r.minX, y: r.minY, width: r.width, height: 58), transform: nil))
}

/// A curved double arrow in the tilt pictures (white), the left one; mirrored for the right.
func tiltArrow(mirrored: Bool) {
    let b = tiltArrowBox
    let w = 17.5, radius = 238.0
    let cy = Double(b.midY)
    let cxa = Double(b.minX) + w / 2 + radius
    let headLen = 33.0, headHalf = 21.0
    // the head's base angle: its tip on the box's top
    var a = 0.5
    for _ in 0..<40 { a = asin((cy - Double(b.minY) - headLen * cos(a)) / radius) }
    func pt(_ ang: Double, _ along: Double = 0, _ across: Double = 0) -> CGPoint {
        // a point on the arc at angle ang (up positive), moved along the tangent (towards the tip) and across (outwards)
        let s = ang >= 0 ? 1.0 : -1.0
        let x = cxa - radius * cos(ang) + along * sin(abs(ang)) - across * cos(ang)
        let y = cy - radius * sin(ang) - s * along * cos(ang) - across * sin(ang)
        return CGPoint(x: mirrored ? Double(W) - x : x, y: y)
    }
    let p = CGMutablePath()
    let n = 48
    p.move(to: pt(a, 1))
    for i in 0...n { p.addLine(to: pt(a - 2 * a * Double(i) / Double(n))) }
    p.addLine(to: pt(-a, 1))
    stroke(p, grey(255), w)
    for s in [1.0, -1.0] {
        let h = CGMutablePath()
        h.move(to: pt(s * a, headLen))
        h.addLine(to: pt(s * a, 0, headHalf))
        h.addLine(to: pt(s * a, 0, -headHalf))
        h.closeSubpath()
        fill(h, grey(255))
    }
}

func callout(_ pts: [CGPoint]) {
    let p = CGMutablePath()
    p.addLines(between: pts)
    stroke(p, yellowC, calloutW, join: .miter)
}

func picture(_ kind: Kind, _ face: Face) {
    let lit = face == .cross ? 2 : 1
    let tagX = kind == .stick ? faceTagX.stick : faceTagX.tilt
    let fc = faceCentre(lit)

    shoulderTags()
    controller(litStick: kind == .stick, litFace: lit)

    // the face button's callout: level from the tag as the game's; to the Cross button it turns down at 45 degrees
    let start = CGPoint(x: tagX - faceTagR - 12, y: faceTagY)
    if abs(fc.y - faceTagY) < 0.5 {
        callout([start, CGPoint(x: fc.x + faceR * mm - 2, y: faceTagY)])
    } else {
        let dy = Double(fc.y) - faceTagY
        let bend = 899.0
        callout([start, CGPoint(x: bend, y: faceTagY), CGPoint(x: bend - dy, y: fc.y), CGPoint(x: fc.x + faceR * mm - 2, y: fc.y)])
    }
    if kind == .stick {
        let sc = P(stickC.0, stickC.1, -1)
        let dy = Double(sc.y - stickCalloutStart.y)
        let bend = 372.0
        callout([stickCalloutStart, CGPoint(x: bend, y: stickCalloutStart.y), CGPoint(x: bend + dy, y: sc.y),
                 CGPoint(x: sc.x - stickDishR * mm + 2, y: sc.y)])
        stickIconDraw()
    } else {
        tiltArrow(mirrored: false)
        tiltArrow(mirrored: true)
    }
    faceTag(face, x: tagX)
}

// ---- pixels out
func hash(_ x: Int, _ y: Int, _ k: UInt32) -> Double {
    var h = UInt32(truncatingIfNeeded: x) &* 0x9E3779B1 ^ UInt32(truncatingIfNeeded: y) &* 0x85EBCA77 ^ k &* 0xC2B2AE3D
    h ^= h >> 15; h = h &* 0x2C1B3C6D; h ^= h >> 12; h = h &* 0x297A2D39; h ^= h >> 15
    return Double(h) / 4294967296.0
}

/// The 4x picture averaged down (premultiplied), grain on the greys, straight alpha, colours bled outwards.
func resolve() -> [UInt8] {
    let src = g.data!.assumingMemoryBound(to: UInt8.self)
    let sw = W * SS
    var out = [UInt8](repeating: 0, count: W * H * 4)
    var have = [Bool](repeating: false, count: W * H)
    let n = Double(SS * SS)
    for y in 0..<H {
        for x in 0..<W {
            var acc = (0, 0, 0, 0)
            for j in 0..<SS {
                var i = ((y * SS + j) * sw + x * SS) * 4
                for _ in 0..<SS {
                    acc.0 += Int(src[i]); acc.1 += Int(src[i + 1]); acc.2 += Int(src[i + 2]); acc.3 += Int(src[i + 3])
                    i += 4
                }
            }
            if acc.3 == 0 { continue }
            let a = Double(acc.3) / n
            var r = Double(acc.0) / n * 255 / a, gg = Double(acc.1) / n * 255 / a, b = Double(acc.2) / n * 255 / a
            // grain: on the greys between the outline and the tags (the game's body has it)
            if abs(r - gg) < 3, abs(gg - b) < 3, r > 24, r < 200, a > 250 {
                let u = hash(x, y, 1) + hash(x, y, 2) + hash(x, y, 3) + hash(x, y, 4) - 2   // sigma 0.577
                let d = u / 0.577 * grainSigma
                r += d; gg += d; b += d
            }
            let o = (y * W + x) * 4
            out[o] = UInt8(max(0, min(255, r.rounded()))); out[o + 1] = UInt8(max(0, min(255, gg.rounded())))
            out[o + 2] = UInt8(max(0, min(255, b.rounded()))); out[o + 3] = UInt8(max(0, min(255, a.rounded())))
            have[y * W + x] = true
        }
    }
    // bleed: transparent pixels take the colour of their neighbours, so filtering does not darken the edges
    for _ in 0..<6 {
        var add: [(Int, UInt8, UInt8, UInt8)] = []
        for y in 0..<H {
            for x in 0..<W where !have[y * W + x] {
                var r = 0, gg = 0, b = 0, c = 0
                for (dx, dy) in [(-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (1, -1), (-1, 1), (1, 1)] {
                    let xx = x + dx, yy = y + dy
                    if xx < 0 || yy < 0 || xx >= W || yy >= H || !have[yy * W + xx] { continue }
                    let o = (yy * W + xx) * 4
                    r += Int(out[o]); gg += Int(out[o + 1]); b += Int(out[o + 2]); c += 1
                }
                if c > 0 { add.append((y * W + x, UInt8(r / c), UInt8(gg / c), UInt8(b / c))) }
            }
        }
        for (i, r, gg, b) in add { out[i * 4] = r; out[i * 4 + 1] = gg; out[i * 4 + 2] = b; have[i] = true }
    }
    return out
}

func writePNG(_ path: String, _ rgba: [UInt8], flipped: Bool = false) {
    var px = rgba
    if flipped {
        for y in 0..<H / 2 {
            let a = y * W * 4, b = (H - 1 - y) * W * 4
            for i in 0..<W * 4 { px.swapAt(a + i, b + i) }
        }
    }
    let data = Data(px) as CFData
    let img = CGImage(width: W, height: H, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: W * 4, space: space,
                      bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.last.rawValue), provider: CGDataProvider(data: data)!,
                      decode: nil, shouldInterpolate: false, intent: .defaultIntent)!
    let dst = CGImageDestinationCreateWithURL(URL(fileURLWithPath: path) as CFURL, UTType.png.identifier as CFString, 1, nil)!
    CGImageDestinationAddImage(dst, img, nil)
    if !CGImageDestinationFinalize(dst) { fatalError("\(path): not written") }
}

/// ASTC 4x4 by ImageIO (sips), rows top-down: ImageIO stores the image bottom-up, so it gets it flipped.
func writeASTC(_ path: String, _ rgba: [UInt8]) {
    let tmp = NSTemporaryDirectory() + "pad_art_\(getpid())_flipped.png"
    writePNG(tmp, rgba, flipped: true)
    defer { try? FileManager.default.removeItem(atPath: tmp) }
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/bin/sips")
    p.arguments = ["-s", "format", "astc", tmp, "--out", path]
    p.standardOutput = FileHandle.nullDevice
    try! p.run(); p.waitUntilExit()
    guard p.terminationStatus == 0, let d = FileManager.default.contents(atPath: path), d.count >= 16 else {
        fatalError("\(path): sips failed")
    }
    let w = Int(d[7]) | Int(d[8]) << 8 | Int(d[9]) << 16, h = Int(d[10]) | Int(d[11]) << 8 | Int(d[12]) << 16
    if d[0] != 0x13 || d[1] != 0xAB || d[2] != 0xA1 || d[3] != 0x5C || d[4] != 4 || d[5] != 4 || d[6] != 1 || w != W || h != H
        || d.count != 16 + ((W + 3) / 4) * ((H + 3) / 4) * 16 {
        fatalError("\(path): sips wrote \(d[4])x\(d[5])x\(d[6]) blocks, \(w)x\(h), \(d.count) bytes: 4x4x1 \(W)x\(H) expected")
    }
}

// ---- main
var args = Array(CommandLine.arguments.dropFirst())
var pngOnly = false
var only: String? = nil
var outDir: String? = nil
while !args.isEmpty {
    let a = args.removeFirst()
    switch a {
    case "--png-only": pngOnly = true
    case "--only": only = args.removeFirst()
    case "--body":
        let v = args.removeFirst().split(separator: ",").compactMap { Double($0) }
        bodyGrey = (v[0], v[1])
    default: outDir = a
    }
}
guard let out = outDir else {
    FileHandle.standardError.write("usage: pad_art OUT_DIR [--png-only] [--only NAME] [--body LIGHT,DARK]\n".data(using: .utf8)!)
    exit(2)
}
try! FileManager.default.createDirectory(atPath: out, withIntermediateDirectories: true)
for kind in [Kind.stick, Kind.tilt] {
    for face in [Face.cross, Face.circle] {
        let name = "\(kind.rawValue)_\(face.rawValue)"
        if let o = only, o != name { continue }
        g = makeContext()
        picture(kind, face)
        let rgba = resolve()
        writePNG("\(out)/\(name).png", rgba)
        if !pngOnly { writeASTC("\(out)/\(name).astc", rgba) }
        print("pad_art: \(name)")
    }
}
