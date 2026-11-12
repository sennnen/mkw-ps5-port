// DualSense art for the game's controller guide (the pause menu's "how to drive" picture). PS5 port, D-068 / D-074.
//
// A DualSense seen from the front in the look of the game's controller pictures: a body with a vertical gradient,
// fine grain and a black outline, thin black inner lines, the controls that matter in yellow (#F4B71F) with 3 px
// yellow callout lines to white tags with a translucent black border.
//
// Shape and proportions are not ours: the outlines (shell, centre piece, touchpad, bumper, d-pad key) and the places
// and sizes of the parts are read off the DualSense template of e7d/gamepad-viewer (MIT, Copyright (c) 2017-2020
// Michael "e7d" Ferrand; tools/ps5/LICENSE.gamepad-viewer, docs/REFERENCES.md) by tools/ps5/pad_trace.py, which fits
// them with cubic Beziers; its tables are the two TRACED blocks below (D-073 drew the pad from memory and its
// proportions were wrong). The look is the game's: from its picture only colours, line weights and the places of its
// tags were read, as numbers (the game writes its labels beside the tags, so they must stay where they are). Nothing
// of Nintendo's art and no pixel of the reference is in the pictures; no PlayStation logo (the PS button is a plain
// round button).
//
// Vector drawing: Core Graphics paths, rendered at 4x and averaged down in premultiplied space, then grain, straight
// alpha, colours bled into the transparent pixels (as the game's picture has them).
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
// Options for looking at variants: --body LIGHT,DARK (grey at the body's top and bottom: default 140,78, the game's own grey; the
// white pad is 210,142), --light-buttons (the white pad's own light buttons instead of the game's dark
// ones), --only NAME, --bare (the controller alone with nothing called out, for laying over the reference).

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
var bodyGrey = (140.0, 78.0)        // body gradient between gradY.0 and gradY.1: the game's own grey (the user's choice, 2026-11-12; the white pad: --body 210,142)
let gradY = (205.0, 565.0)
let darkGrey = (66.0, 40.0)         // the black centre piece, between the same rows
let lightBarGrey = 232.0            // the light bars beside the touchpad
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

// ---- the DualSense: places and sizes in millimetres, x from its centre line, y from the top of the shell; the
// silhouette is 160 mm wide. Read off the reference drawing by tools/ps5/pad_trace.py (see the head of this file).
// TRACED PLACES BEGIN (tools/ps5/pad_trace.py)
// Places and sizes (millimetres), from template.css and the sprites.
let dpadC = (-50.65, 29.81)   // left/right keys reach 12.74 mm, up/down 12.84 mm
let faceC = (51.16, 30.01)
let faceOffset = 12.03, faceOffsetY = 12.13, faceR = 5.55
let stickC = (26.39, 52.74)
let stickCapR = 11.01, stickRimR = 9.17, stickDishR = 7.13
let createC = (38.21, 12.23), createHalf = (2.19, 4.28), createLean = 12.79   // degrees, top outwards
let psC = (0.0, 50.8)
let speakerRows: [(y: Double, xs: [Double])] = [(40.71, [-5.91, -2.85, 0.2, 3.06, 6.11]), (43.36, [-4.59, -1.53, 1.43, 4.48])]
let speakerR = 0.64
let muteC = (0.0, 61.09), muteHalf = (3.77, 0.71)
let lightBarY = (2.09, 32.05)
// TRACED PLACES END

// ---- the controller's place: millimetres to pixels. The face buttons' centre is on the A tag's row.
let cx = 631.5
let mm = 3.2
let top = faceTagY - faceC.1 * mm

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
/// A closed outline symmetric about x = 0 from its right half: a start point and cubic segments (6 numbers: two
/// control points and the end) or lines (2 numbers); the closure places a point (x, y) of the outline on the canvas.
func symmetricPath(_ start: (Double, Double), _ segs: [[Double]], at: (Double, Double) -> CGPoint) -> CGPath {
    var pts: [(CGPoint, CGPoint, CGPoint, CGPoint)] = []   // p0 c1 c2 p1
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
    p.move(to: at(start.0, start.1))
    for s in pts { p.addCurve(to: at(s.3.x, s.3.y), control1: at(s.1.x, s.1.y), control2: at(s.2.x, s.2.y)) }
    p.addLine(to: at(-cur.x, cur.y))
    for s in pts.reversed() { p.addCurve(to: at(-s.0.x, s.0.y), control1: at(-s.2.x, s.2.y), control2: at(-s.1.x, s.1.y)) }
    p.closeSubpath()
    return p
}
/// The same about the controller's centre line, in millimetres.
func symmetric(_ start: (Double, Double), _ segs: [[Double]]) -> CGPath { symmetricPath(start, segs) { P($0, $1) } }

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

// ---- the DualSense's outlines (millimetres), fitted to the reference drawing by tools/ps5/pad_trace.py
// TRACED OUTLINES BEGIN (tools/ps5/pad_trace.py)
// The silhouette of the shell and the centre piece, right half, clockwise from the top centre.
let shell = symmetric((0, 0), [
    [4.43, 0, 8.88, -0.02, 13.31, 0.19],
    [17, 0.37, 20.67, 0.75, 24.34, 1.09],
    [26.02, 1.24, 27.72, 1.38, 29.38, 1.65],
    [30.4, 1.82, 31.32, 2.2, 32.39, 2.28],
    [33.46, 2.36, 34.57, 2.21, 35.65, 2.26],
    [40.15, 2.47, 44.61, 2.93, 49.04, 3.74],
    [52.64, 4.4, 56.22, 5.09, 59.79, 5.84],
    [60.63, 6.01, 62.88, 6.38, 63.5, 6.82],
    [63.84, 7.05, 64.06, 7.44, 64.28, 7.77],
    [67.02, 11.94, 69.19, 16.5, 70.99, 21.14],
    [76.34, 34.91, 78.89, 49.97, 79.61, 64.69],
    [79.86, 69.81, 80.09, 74.93, 79.96, 80.06],
    [79.93, 81.06, 79.97, 82.07, 79.91, 83.07],
    [79.73, 86.31, 79.59, 89.56, 79.45, 92.8],
    [79.39, 94.06, 79.37, 96.82, 78.96, 97.91],
    [78.58, 98.9, 77.86, 99.82, 77.18, 100.61],
    [75.58, 102.47, 73.5, 104.05, 71.21, 104.94],
    [70.59, 105.18, 69.95, 105.31, 69.33, 105.5],
    [68.12, 105.87, 66.97, 106.19, 65.72, 106.39],
    [64.73, 106.54, 61.55, 107.02, 60.72, 106.72],
    [60.58, 106.67, 60.48, 106.54, 60.34, 106.49],
    [59.63, 105.46, 59.28, 104.16, 58.85, 102.98],
    [58.33, 101.55, 57.78, 100.12, 57.22, 98.71],
    [55.12, 93.44, 52.89, 88.24, 50.51, 83.09],
    [49.44, 80.77, 48.34, 78.46, 46.83, 76.38],
    [46.08, 75.33, 45.16, 74.36, 44.3, 73.41],
    [43.38, 72.39, 42.45, 71.36, 41.3, 70.6],
    [37.07, 67.84, 32, 69.33, 27.3, 69.55],
    [23.61, 69.72, 19.9, 69.66, 16.2, 69.66],
    [10.8, 69.66, 5.4, 69.66, 0, 69.66],
])

// Everything between the two light wings (the centre piece and the touchpad): its seam with the wings.
let seam = symmetric((0, 0), [
    [4.45, 0, 8.92, -0.03, 13.36, 0.19],
    [16.86, 0.37, 20.34, 0.73, 23.82, 1.04],
    [26.07, 1.24, 28.46, 1.31, 30.62, 1.99],
    [31.33, 2.22, 32.07, 2.11, 32.65, 2.66],
    [33.69, 3.63, 34.55, 5.22, 34.52, 6.66],
    [34.5, 7.54, 34.26, 8.41, 34.08, 9.27],
    [33.87, 10.28, 33.69, 11.3, 33.46, 12.31],
    [32.96, 14.47, 32.51, 16.65, 32.01, 18.81],
    [31.45, 21.22, 30.83, 23.62, 30.51, 26.08],
    [30.23, 28.23, 29.89, 30.6, 30.57, 32.72],
    [31.03, 34.16, 32.2, 35.42, 33.1, 36.61],
    [34.92, 38.99, 36.84, 41.29, 38.7, 43.65],
    [39.98, 45.29, 41.29, 46.93, 42.43, 48.68],
    [43.17, 49.82, 43.81, 51.04, 44.5, 52.22],
    [46.03, 54.88, 47.53, 57.56, 48.98, 60.27],
    [50.63, 63.37, 52.25, 66.5, 53.72, 69.7],
    [56.39, 75.51, 58.79, 81.68, 60.99, 87.69],
    [61.83, 89.96, 62.7, 92.23, 63.43, 94.53],
    [64.4, 97.6, 65.22, 101.06, 66.86, 103.84],
    [67.11, 104.26, 67.39, 104.66, 67.74, 104.99],
    [67.98, 105.21, 68.27, 105.39, 68.45, 105.64],
    [67.54, 106.42, 62.23, 106.93, 60.98, 106.76],
    [60.71, 106.73, 60.57, 106.57, 60.34, 106.49],
    [59.63, 105.46, 59.28, 104.16, 58.85, 102.98],
    [58.33, 101.55, 57.78, 100.12, 57.22, 98.71],
    [55.12, 93.44, 52.89, 88.24, 50.51, 83.09],
    [49.44, 80.77, 48.34, 78.46, 46.83, 76.38],
    [46.08, 75.33, 45.16, 74.36, 44.3, 73.41],
    [43.38, 72.39, 42.45, 71.36, 41.3, 70.6],
    [37.07, 67.84, 32, 69.33, 27.3, 69.55],
    [23.61, 69.72, 19.9, 69.66, 16.2, 69.66],
    [10.8, 69.66, 5.4, 69.66, 0, 69.66],
])

// The touchpad.
let touchpad = symmetric((0, 0), [
    [4.45, 0, 8.92, -0.03, 13.36, 0.19],
    [17.04, 0.38, 20.72, 0.75, 24.39, 1.09],
    [25.55, 1.2, 26.72, 1.32, 27.89, 1.46],
    [30.14, 1.74, 31.89, 2.04, 32.49, 4.61],
    [32.95, 6.58, 32.36, 8.57, 31.94, 10.49],
    [31.72, 11.5, 31.53, 12.51, 31.3, 13.52],
    [30.41, 17.5, 29.67, 21.53, 28.84, 25.52],
    [28.59, 26.69, 28.45, 27.91, 28.09, 29.05],
    [27.28, 31.62, 25.3, 34.18, 22.8, 35.28],
    [21.54, 35.83, 20.19, 35.72, 18.85, 35.72],
    [17.7, 35.72, 16.54, 35.72, 15.39, 35.72],
    [10.26, 35.72, 5.13, 35.72, 0, 35.72],
])

// L1 / R1 as they show above the shell (traced on the left, given for the right).
func bumper(_ sx: Double) -> CGPath {
    Side(sx).m(39.89, 2.3)
        .c(39.98, 2.33, 40.05, 2.43, 40.14, 2.46)
        .c(40.76, 2.69, 41.97, 2.68, 42.68, 2.77)
        .c(44.51, 3.02, 46.35, 3.28, 48.18, 3.59)
        .c(50.88, 4.05, 53.58, 4.53, 56.25, 5.1)
        .c(57.89, 5.44, 59.96, 6.06, 61.58, 6.11)
        .c(61.6, 6.03, 61.7, 5.97, 61.72, 5.89)
        .c(61.76, 5.62, 61.66, 5.3, 61.61, 5.04)
        .c(61.28, 3.32, 59.63, 2.64, 58.25, 1.88)
        .c(53.33, -0.85, 50.84, -1.19, 45.21, -0.85)
        .c(44.31, -0.8, 43.4, -0.76, 42.49, -0.72)
        .c(42.05, -0.7, 41.59, -0.75, 41.17, -0.62)
        .c(40.19, -0.31, 39.7, 0.88, 39.76, 1.83)
        .c(39.77, 2.02, 39.86, 2.13, 39.89, 2.3)
        .z().p
}

// One d-pad key about the d-pad's centre, pointing up (right half).
let dpadKey: (start: (Double, Double), segs: [[Double]]) = ((0, -12.84), [
    [0.91, -12.84, 2.02, -13.04, 2.77, -12.4],
    [3.92, -11.41, 3.59, -9.48, 3.57, -8.15],
    [3.56, -7.53, 3.68, -6.8, 3.48, -6.2],
    [3.28, -5.56, 2.85, -5.11, 2.42, -4.61],
    [1.84, -3.93, 0.94, -2.45, 0, -2.45],
])
// TRACED OUTLINES END

enum Face: String { case cross, circle }
enum Kind: String { case stick, tilt }

func faceCentre(_ i: Int) -> CGPoint {   // 0 triangle (top), 1 circle (right), 2 cross (bottom), 3 square (left)
    let d = [(0.0, -faceOffsetY), (faceOffset, 0.0), (0.0, faceOffsetY), (-faceOffset, 0.0)][i]
    return P(faceC.0 + d.0, faceC.1 + d.1)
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

/// Buttons: the game's dark buttons with a light symbol on either body (--light-buttons: light with a dark symbol, as
/// the white DualSense's own; judged worse against the game's pictures, kept for comparison).
var lightButtons = false
func button(_ p: CGPath, _ y0: Double, _ y1: Double) {
    if lightButtons { bodyGradient(p, lift: -17) } else { gradient(p, buttonGrey.0, y0, buttonGrey.1, y1) }
    stroke(p, black, buttonLineW)
}

func controller(litStick: Bool, litFace: Int, litBumpers: Bool = true) {
    // the bumpers, behind the shell
    for sx in [-1.0, 1.0] {
        let b = bumper(sx)
        if litBumpers { fill(b, yellowC) } else { gradient(b, 60, P(0, -1).y, 40, P(0, 6).y) }
        stroke(b, black, outlineW - 0.8)
    }
    // the shell, and between its two wings the black centre piece with the touchpad
    bodyGradient(shell)
    clipped(shell) {
        gradient(seam, darkGrey.0, P(0, 30).y, darkGrey.1, P(0, 100).y)
        // the light bars: the gap between the touchpad and the wings, bright down to where it turns the corner
        g.saveGState()
        let gap = CGMutablePath()
        gap.addPath(seam); gap.addPath(touchpad)
        g.addPath(gap); g.clip(using: .evenOdd)
        let bar = CGGradient(colorsSpace: space, colors: [grey(lightBarGrey), grey(lightBarGrey), grey(lightBarGrey, 0)] as CFArray,
                             locations: [0, 0.72, 1])!
        g.drawLinearGradient(bar, start: CGPoint(x: 0, y: P(0, lightBarY.0).y), end: CGPoint(x: 0, y: P(0, lightBarY.1 + 3).y),
                             options: [.drawsBeforeStartLocation])
        g.restoreGState()
        bodyGradient(touchpad, lift: 7)
        stroke(touchpad, black, lineW)
        stroke(seam, black, lineW)
    }

    // sticks: the cap's outer ring, its rim, the dish
    for sx in [-1.0, 1.0] {
        let c = P(stickC.0, stickC.1, sx)
        let cap = circle(c, stickCapR * mm)
        gradient(cap, 36, c.y - stickCapR * mm, 24, c.y + stickCapR * mm)
        stroke(cap, black, buttonLineW)
        let rim = circle(c, stickRimR * mm)
        gradient(rim, 58, c.y - stickRimR * mm, 42, c.y + stickRimR * mm)
        stroke(rim, black, 1.1)
        let dish = circle(c, stickDishR * mm)
        if litStick && sx < 0 {
            fill(dish, yellowC)
        } else {
            gradient(dish, 64, c.y - stickDishR * mm, 80, c.y + stickDishR * mm)
            stroke(dish, black, lineW)
        }
    }

    // PS button (a plain round button: no logo), mute button, speaker holes
    let psR = 3.6
    let ps = circle(P(psC.0, psC.1), psR * mm)
    gradient(ps, 80, P(0, psC.1 - psR).y, 60, P(0, psC.1 + psR).y)
    stroke(ps, black, lineW)
    let mh = (muteHalf.0, max(muteHalf.1, 0.95))
    let mute = CGPath(roundedRect: CGRect(x: P(muteC.0 - mh.0, 0).x, y: P(0, muteC.1 - mh.1).y, width: 2 * mh.0 * mm, height: 2 * mh.1 * mm),
                      cornerWidth: mh.1 * mm, cornerHeight: mh.1 * mm, transform: nil)
    gradient(mute, 84, P(0, muteC.1 - mh.1).y, 68, P(0, muteC.1 + mh.1).y)
    stroke(mute, black, lineW)
    for row in speakerRows {
        for x in row.xs { fill(circle(P(x, row.y), speakerR * mm), grey(14)) }
    }

    // Create and Options: slim pills leaning outwards at the top
    for sx in [-1.0, 1.0] {
        let c = P(createC.0, createC.1, sx)
        let hw = (createHalf.0 - 0.2) * mm, hl = (createHalf.1 - 0.2) * mm
        var t = CGAffineTransform(translationX: c.x, y: c.y).rotated(by: sx * createLean * .pi / 180)
        let pill = CGPath(roundedRect: CGRect(x: -hw, y: -hl, width: 2 * hw, height: 2 * hl), cornerWidth: hw, cornerHeight: hw, transform: &t)
        button(pill, c.y - hl, c.y + hl)
    }

    // d-pad: four separate keys pointing at the centre
    for k in 0..<4 {
        let key = symmetricPath(dpadKey.start, dpadKey.segs) { x, y in
            var (a, b) = (x, y)
            for _ in 0..<k { (a, b) = (-b, a) }
            return P(dpadC.0 + a, dpadC.1 + b)
        }
        button(key, P(0, dpadC.1 - 13).y, P(0, dpadC.1 + 13).y)
        // its arrow, small and light as the game's d-pad has them
        let arrow = CGMutablePath()
        let tri = [(0.0, -9.35), (1.15, -7.45), (-1.15, -7.45)].map { q -> CGPoint in
            var (a, b) = q
            for _ in 0..<k { (a, b) = (-b, a) }
            return P(dpadC.0 + a, dpadC.1 + b)
        }
        arrow.addLines(between: tri); arrow.closeSubpath()
        fill(arrow, lightButtons ? grey(58) : grey(symbolGrey))
        stroke(arrow, lightButtons ? grey(58) : grey(symbolGrey), 0.8)
    }

    // face buttons
    for i in 0..<4 {
        let c = faceCentre(i)
        let b = circle(c, (faceR - 0.15) * mm)
        let sym = faceSymbol(i, c, 2.9 * mm)
        if i == litFace {
            fill(b, yellowC)
            stroke(sym, black, 1.6)
        } else {
            button(b, c.y - faceR * mm, c.y + faceR * mm)
            stroke(sym, lightButtons ? grey(58) : grey(symbolGrey), 1.7)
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
        line.move(to: CGPoint(x: x, y: tagCalloutY)); line.addLine(to: CGPoint(x: x, y: P(0, 1.2).y))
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
    if bare {            // the controller alone, nothing called out: for laying over the reference
        controller(litStick: false, litFace: -1, litBumpers: false)
        return
    }
    let lit = face == .cross ? 2 : 1
    let tagX = kind == .stick ? faceTagX.stick : faceTagX.tilt
    let fc = faceCentre(lit)

    shoulderTags()
    controller(litStick: kind == .stick, litFace: lit)

    // the face button's callout: level from the tag as the game's; to the Cross button it turns down at 45 degrees
    let start = CGPoint(x: tagX - faceTagR - 12, y: faceTagY)
    if abs(fc.y - faceTagY) < 0.5 {
        callout([start, CGPoint(x: fc.x + faceR * mm - 3, y: faceTagY)])
    } else {
        let dy = Double(fc.y) - faceTagY
        let bend = 893.0
        callout([start, CGPoint(x: bend, y: faceTagY), CGPoint(x: bend - dy, y: fc.y), CGPoint(x: fc.x + faceR * mm - 3, y: fc.y)])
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
var bare = false
var only: String? = nil
var outDir: String? = nil
while !args.isEmpty {
    let a = args.removeFirst()
    switch a {
    case "--png-only": pngOnly = true
    case "--bare": bare = true
    case "--light-buttons": lightButtons = true
    case "--only": only = args.removeFirst()
    case "--body":
        let v = args.removeFirst().split(separator: ",").compactMap { Double($0) }
        bodyGrey = (v[0], v[1])
    default: outDir = a
    }
}
guard let out = outDir else {
    FileHandle.standardError.write("usage: pad_art OUT_DIR [--png-only] [--only NAME] [--body LIGHT,DARK] [--bare] [--light-buttons]\n".data(using: .utf8)!)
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
