#!/usr/bin/env python3
"""DualSense art for the game's controller guide (the pause menu's "how to drive" picture), drawn from our own geometry
in the look of the game's controller pictures: a grey body with a vertical gradient and a black outline, dark buttons
with light symbols, the controls that matter in yellow (#F4B71F) with 3 px yellow callout lines to white tags with a
translucent black border. Nothing of Nintendo's or Sony's art is used: every shape below is a number in this file,
the only things taken from the game are a handful of colours and sizes (read off its picture as numbers) and the canvas
size, so the pictures sit where the game's do. No PlayStation logo: the PS button is a plain round button.

The runtime (mkwr/runtime/ui/glyphs/pad_art.c) puts these in place of the game's GuideController_00..03, 08, 09
textures (1263x660 ASTC 4x4 sRGB) as they are uploaded; tools/ps5/build-mkwr.sh runs this into the title's
game/padart/. Pictures:
  stick_<face>   steering with the stick: L1, R1, the left stick, and the face button that is A (cross or circle)
  tilt_<face>    steering by tilting (motion): L1, R1, the A button, curved arrows either side
<face> is cross or circle: the button that confirms (and accelerates) on this console, the runtime picks the one
in use (MKW_PS5_ENTER_BUTTON / the system setting).

Usage (numpy: run in mkwr's uv environment):
  uv run --project mkwr python tools/ps5/pad_art.py OUT_DIR [--png-only]
writes OUT_DIR/<name>.png (upright, straight alpha) and OUT_DIR/<name>.astc (ASTC 4x4 by macOS ImageIO `sips`,
rows top-down as the game's storage has them; ImageIO writes images bottom-up, so it is given the picture flipped).
"""

import math
import os
import struct
import subprocess
import sys
import tempfile
import zlib

import numpy as np

W, H = 1263, 660   # the game's GuideController textures

# Colours (sRGB 0-255) and sizes read off the game's pictures, as numbers
YELLOW = (244, 183, 31)        # highlighted controls and callout lines
YELLOW_INK = (197, 149, 24)    # the symbol on a highlighted button
INK = (33, 33, 33)             # tag text
SYMBOL = (175, 175, 175)       # symbols on dark buttons
BUTTON = (50, 50, 50)          # face buttons
KEY = (64, 64, 64)             # d-pad keys, small buttons
TAG_BORDER_A = 0.75            # tags: black border at 75 %
OUTLINE = 3.5                  # the body's outline
LINE = 1.6                     # inner lines
CALLOUT = 3.0                  # callout lines


# ---- signed distances (negative inside), on a pixel grid of centres
class Grid:
    def __init__(self, x0, y0, x1, y1):
        x0, y0 = max(0, int(x0)), max(0, int(y0))
        x1, y1 = min(W, int(math.ceil(x1))), min(H, int(math.ceil(y1)))
        self.sl = (slice(y0, y1), slice(x0, x1))
        ys, xs = np.mgrid[y0:y1, x0:x1].astype(np.float64)
        self.x, self.y = xs + 0.5, ys + 0.5


def seg_dist(g, ax, ay, bx, by):
    px, py = g.x - ax, g.y - ay
    dx, dy = bx - ax, by - ay
    ll = dx * dx + dy * dy
    t = np.clip((px * dx + py * dy) / ll, 0.0, 1.0) if ll > 0 else 0.0
    return np.hypot(px - t * dx, py - t * dy)


def poly_sdf(g, pts):
    """Signed distance to a closed polygon (even-odd inside)."""
    d = np.full(g.x.shape, np.inf)
    inside = np.zeros(g.x.shape, dtype=bool)
    n = len(pts)
    for i in range(n):
        ax, ay = pts[i]
        bx, by = pts[(i + 1) % n]
        d = np.minimum(d, seg_dist(g, ax, ay, bx, by))
        cond = (ay > g.y) != (by > g.y)
        with np.errstate(divide="ignore", invalid="ignore"):
            xc = ax + (g.y - ay) * (bx - ax) / (by - ay)
        inside ^= cond & (g.x < xc)
    return np.where(inside, -d, d)


def polyline_dist(g, pts):
    d = np.full(g.x.shape, np.inf)
    for i in range(len(pts) - 1):
        d = np.minimum(d, seg_dist(g, *pts[i], *pts[i + 1]))
    return d


def circle_sdf(g, cx, cy, r):
    return np.hypot(g.x - cx, g.y - cy) - r


def ellipse_sdf(g, cx, cy, rx, ry):
    # good enough near the edge for the sizes used (rx/ry < 2)
    k = np.hypot((g.x - cx) / rx, (g.y - cy) / ry)
    return (k - 1.0) * min(rx, ry)


def bbox(pts, pad):
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    return min(xs) - pad, min(ys) - pad, max(xs) + pad, max(ys) + pad


# ---- paths
def cubic(p0, p1, p2, p3, n=28):
    out = []
    for i in range(1, n + 1):
        t = i / n
        u = 1 - t
        out.append((u ** 3 * p0[0] + 3 * u * u * t * p1[0] + 3 * u * t * t * p2[0] + t ** 3 * p3[0],
                    u ** 3 * p0[1] + 3 * u * u * t * p1[1] + 3 * u * t * t * p2[1] + t ** 3 * p3[1]))
    return out


def path(start, segs):
    """start (x, y), then segments: (x, y) a line, or ((c1), (c2), (end)) a cubic."""
    pts = [start]
    for s in segs:
        if isinstance(s[0], tuple):
            pts += cubic(pts[-1], *s)
        else:
            pts.append(s)
    return pts


def mirror(pts, cx):
    return [(2 * cx - x, y) for x, y in pts]


def symmetric(cx, half):
    """A closed outline from its right half (top centre to bottom centre, clockwise) mirrored about x = cx."""
    right = [(cx + x, y) for x, y in half]
    left = mirror(right, cx)[::-1]
    return right + left[1:-1]


def rounded_poly(pts, r):
    return pts, r   # drawn as poly_sdf - r


def arc(cx, cy, r, a0, a1, n=48):
    return [(cx + r * math.cos(a0 + (a1 - a0) * i / n), cy + r * math.sin(a0 + (a1 - a0) * i / n)) for i in range(n + 1)]


# ---- the canvas: premultiplied linear-in-sRGB-values RGBA (the game's art is blended in sRGB values too)
class Canvas:
    def __init__(self):
        self.c = np.zeros((H, W, 4))

    def paint(self, g, cov, rgb, alpha=1.0):
        """Source-over: rgb a (3,) colour or (h, w, 3) array, cov coverage on g's grid."""
        a = np.clip(cov, 0, 1) * alpha
        rgb = np.asarray(rgb, dtype=np.float64) / 255.0
        dst = self.c[g.sl]
        src = np.empty(dst.shape)
        src[..., :3] = (rgb if rgb.ndim == 3 else rgb[None, None, :]) * a[..., None]
        src[..., 3] = a
        self.c[g.sl] = src + dst * (1 - a[..., None])

    def straight_rgba8(self):
        """Straight alpha; fully transparent texels take the colour of the nearby art (as the game's do), so filtering
        at the edges does not pull in black."""
        a = self.c[..., 3]
        pm = self.c[..., :3].copy()
        rgb = np.where(a[..., None] > 1e-6, pm / np.maximum(a[..., None], 1e-6), 0)
        # colour bleed: a few box-blur passes of the premultiplied colour and the alpha
        bc, ba = pm.copy(), a.copy()
        for _ in range(4):
            bc = blur(bc)
            ba = blur(ba)
        bleed = np.where(ba[..., None] > 1e-6, bc / np.maximum(ba[..., None], 1e-6), 0)
        rgb = np.where(a[..., None] > 1 / 255, rgb, bleed)
        out = np.concatenate([rgb, a[..., None]], axis=2)
        return (np.clip(out, 0, 1) * 255 + 0.5).astype(np.uint8)


def blur(x):
    p = np.pad(x, [(2, 2), (2, 2)] + [(0, 0)] * (x.ndim - 2), mode="edge")
    acc = np.zeros_like(x)
    for dy in range(5):
        for dx in range(5):
            acc += p[dy:dy + x.shape[0], dx:dx + x.shape[1]]
    return acc / 25


def fill(cv, g, d, rgb, alpha=1.0):
    cv.paint(g, 0.5 - d, rgb, alpha)


def stroke(cv, g, d, width, rgb, alpha=1.0):
    cv.paint(g, 0.5 - (np.abs(d) - width / 2), rgb, alpha)


def vgrad(g, y0, c0, y1, c1):
    t = np.clip((g.y - y0) / (y1 - y0), 0, 1)[..., None]
    return np.asarray(c0, float)[None, None, :] * (1 - t) + np.asarray(c1, float)[None, None, :] * t


def radial(g, cx, cy, r, c0, c1):
    t = np.clip(np.hypot(g.x - cx, g.y - cy) / r, 0, 1)[..., None] ** 2
    return np.asarray(c0, float)[None, None, :] * (1 - t) + np.asarray(c1, float)[None, None, :] * t


# ---- tag text: heavy rounded strokes (a capsule per stroke), in a box w x h at (x, y)
GLYPHS = {   # strokes in units of the cap height, and the advance
    "L": ([[(0.0, 0.0), (0.0, 1.0), (0.5, 1.0)]], 0.5),
    "R": ([[(0.0, 1.0), (0.0, 0.0), (0.28, 0.0)] + [(0.28 + 0.26 * math.sin(math.pi * i / 12),
                                                    0.26 - 0.26 * math.cos(math.pi * i / 12)) for i in range(13)]
           + [(0.0, 0.52)], [(0.24, 0.52), (0.54, 1.0)]], 0.54),
    "1": ([[(0.0, 0.2), (0.24, 0.0), (0.24, 1.0)]], 0.24),
}


def text(cv, s, cx, cy, h, width, rgb):
    gap = 0.42 * h
    total = sum(GLYPHS[c][1] * h for c in s) + gap * (len(s) - 1)
    x = cx - total / 2
    for ch in s:
        strokes, adv = GLYPHS[ch]
        for st in strokes:
            pts = [(x + px * h, cy - h / 2 + py * h) for px, py in st]
            g = Grid(*bbox(pts, width))
            fill(cv, g, polyline_dist(g, pts) - width / 2, rgb)
        x += adv * h + gap


# ---- PlayStation face symbols (outlines), centred at (cx, cy), size s
def ps_symbol(cv, kind, cx, cy, s, width, rgb):
    if kind == "cross":
        for a, b in (((-1, -1), (1, 1)), ((-1, 1), (1, -1))):
            pts = [(cx + a[0] * s * 0.42, cy + a[1] * s * 0.42), (cx + b[0] * s * 0.42, cy + b[1] * s * 0.42)]
            g = Grid(*bbox(pts, width + 2))
            fill(cv, g, polyline_dist(g, pts) - width / 2, rgb)
        return
    g = Grid(cx - s, cy - s, cx + s, cy + s)
    if kind == "circle":
        d = circle_sdf(g, cx, cy, s * 0.44)
    elif kind == "square":
        q = s * 0.4
        d = poly_sdf(g, [(cx - q, cy - q), (cx + q, cy - q), (cx + q, cy + q), (cx - q, cy + q)])
    else:   # triangle
        r = s * 0.5
        d = poly_sdf(g, [(cx, cy - r), (cx + r * 0.866, cy + r * 0.5), (cx - r * 0.866, cy + r * 0.5)])
    stroke(cv, g, d, width, rgb)


# ---- the controller
CX = 632.0   # the game's pictures are centred here


def body_outline():
    # about 1.58 wide for 1 high, as the DualSense seen from the front
    half = path((0, 222), [
        (88, 221),
        ((135, 220), (186, 218), (216, 226)),     # top edge to the shoulder
        ((236, 232), (248, 252), (251, 282)),     # outer top corner
        ((256, 342), (274, 422), (277, 488)),     # the outer side, down the grip
        ((279, 546), (252, 573), (220, 572)),     # grip end
        ((192, 570), (174, 548), (160, 512)),     # inner side of the grip, up
        ((146, 476), (128, 452), (96, 449)),      # into the crotch
        ((60, 446), (28, 445), (0, 445)),         # the bottom between the grips
    ])
    return symmetric(CX, half)


def core_outline():
    """The dark centre (between the wings), clipped to the body when drawn."""
    half = path((0, 298), [
        (92, 298),
        ((108, 298), (116, 310), (118, 328)),     # under the touchpad's corner
        ((120, 350), (128, 364), (146, 378)),     # round the stick, outwards
        ((166, 396), (172, 430), (164, 470)),     # down into the grip's inner side
        (150, 600), (0, 600),
    ])
    return symmetric(CX, half)


def touchpad_outline():
    half = path((0, 224), [
        (92, 224),
        ((104, 224), (108, 230), (108, 242)),
        ((107, 268), (104, 290), (100, 304)),
        ((97, 314), (91, 318), (80, 318)),
        (0, 318),
    ])
    return symmetric(CX, half)


def bumper(side):
    s = 1 if side > 0 else -1
    pts = path((CX + s * 96, 224), [
        ((CX + s * 108, 212), (CX + s * 132, 206), (CX + s * 168, 206)),
        ((CX + s * 200, 206), (CX + s * 226, 213), (CX + s * 243, 234)),
        ((CX + s * 250, 244), (CX + s * 252, 254), (CX + s * 250, 260)),
        (CX + s * 180, 238),
    ])
    return pts


def dpad(cv, cx, cy):
    """Four separate keys, each a rounded arrow pointing at the centre (the DualSense's)."""
    for ang in (0, 90, 180, 270):
        a = math.radians(ang)
        ca, sa = math.cos(a), math.sin(a)

        def rot(u, v):
            return (cx + u * ca - v * sa, cy + u * sa + v * ca)
        # in local coordinates: u outwards from the centre, v across
        loc = [(8, 0), (16, -11.5), (41, -11.5), (41, 11.5), (16, 11.5)]
        pts = [rot(u, v) for u, v in loc]
        g = Grid(*bbox(pts, 6))
        d = poly_sdf(g, pts) - 2.5
        fill(cv, g, d, KEY)
        stroke(cv, g, d, LINE, (0, 0, 0))
        tri = [rot(34.5, 0), rot(26.5, -5), rot(26.5, 5)]   # a small arrow, pointing out
        g = Grid(*bbox(tri, 3))
        fill(cv, g, poly_sdf(g, tri), SYMBOL)


def small_button(cv, pts, r):
    g = Grid(*bbox(pts, r + 3))
    d = polyline_dist(g, pts) - r
    fill(cv, g, d, KEY)
    stroke(cv, g, d, LINE, (0, 0, 0))


def stick(cv, cx, cy, lit):
    g = Grid(cx - 46, cy - 46, cx + 46, cy + 46)
    ring = circle_sdf(g, cx, cy, 40)
    stroke(cv, g, ring, LINE, (0, 0, 0))
    base = circle_sdf(g, cx, cy, 33)
    fill(cv, g, base, (44, 44, 44))
    stroke(cv, g, base, 2.4, (0, 0, 0))
    cap = circle_sdf(g, cx, cy, 25)
    stroke(cv, g, cap, LINE, (0, 0, 0))
    top = circle_sdf(g, cx, cy, 21)
    fill(cv, g, top, YELLOW if lit else (58, 58, 58))
    if not lit:
        stroke(cv, g, top, LINE, (0, 0, 0))


def face_buttons(cv, cx, cy, lit):
    """Triangle, circle, cross, square; lit: the one in yellow (its callout goes from it)."""
    pos = {"triangle": (0, -38), "circle": (38, 0), "cross": (0, 38), "square": (-38, 0)}
    for kind, (dx, dy) in pos.items():
        x, y = cx + dx, cy + dy
        g = Grid(x - 24, y - 24, x + 24, y + 24)
        d = circle_sdf(g, x, y, 18.5)
        on = kind == lit
        fill(cv, g, d, YELLOW if on else BUTTON)
        if not on:
            stroke(cv, g, d, LINE, (0, 0, 0))
        ps_symbol(cv, kind, x, y, 19, 2.6, YELLOW_INK if on else SYMBOL)
    return {k: (cx + dx, cy + dy) for k, (dx, dy) in pos.items()}


def controller(cv, lit_stick, lit_face, lit_bumpers=True):
    # shoulder buttons first: the body covers their lower part
    for side in (-1, 1):
        pts = bumper(side)
        g = Grid(*bbox(pts, 6))
        d = poly_sdf(g, pts)
        fill(cv, g, d, YELLOW if lit_bumpers else (70, 70, 70))
        stroke(cv, g, d, 2.6, (0, 0, 0))
    body = body_outline()
    gb = Grid(*bbox(body, 6))
    db = poly_sdf(gb, body)
    fill(cv, gb, db, vgrad(gb, 222, (140, 140, 140), 572, (84, 84, 84)))
    # a light rim under the top edge, as the game's pictures have
    rim = path((CX - 216, 234), [((CX - 130, 228), (CX + 130, 228), (CX + 216, 234))])
    g = Grid(*bbox(rim, 4))
    stroke(cv, g, np.maximum(polyline_dist(g, rim), 0), 2.0, (168, 168, 168), 0.8)
    # the dark centre, inside the body
    core = core_outline()
    dc = np.maximum(poly_sdf(gb, core), db)
    fill(cv, gb, dc, vgrad(gb, 298, (74, 74, 74), 470, (52, 52, 52)))
    stroke(cv, gb, np.maximum(poly_sdf(gb, core), db + 1), LINE, (0, 0, 0))
    # touchpad and the light bars down its sides
    tp = touchpad_outline()
    g = Grid(*bbox(tp, 4))
    d = poly_sdf(g, tp)
    fill(cv, g, d, vgrad(g, 224, (156, 156, 156), 318, (128, 128, 128)))
    stroke(cv, g, d, LINE, (0, 0, 0))
    for s in (-1, 1):
        bar = path((CX + s * 113, 246), [((CX + s * 113, 278), (CX + s * 110, 302), (CX + s * 102, 324))])
        g = Grid(*bbox(bar, 5))
        dd = polyline_dist(g, bar)
        stroke(cv, g, dd - 1.6, 1.4, (0, 0, 0))
        fill(cv, g, dd - 1.6, (196, 196, 196))
    # create / options
    for s in (-1, 1):
        small_button(cv, [(CX + s * 125, 236), (CX + s * 130, 254)], 5.0)
    # d-pad, face buttons, sticks, PS and mute buttons
    dpad(cv, CX - 174, 298)
    faces = face_buttons(cv, CX + 174, 298, lit_face)
    stick(cv, CX - 80, 382, lit_stick)
    stick(cv, CX + 80, 382, False)
    g = Grid(CX - 16, 368, CX + 16, 400)
    d = circle_sdf(g, CX, 384, 10)
    fill(cv, g, d, KEY)
    stroke(cv, g, d, LINE, (0, 0, 0))
    small_button(cv, [(CX - 9, 418), (CX + 9, 418)], 4.5)
    # the outline last, over everything at the edge
    stroke(cv, gb, db, OUTLINE, (0, 0, 0))
    return {"faces": faces, "lstick": (CX - 80, 382), "bumpers": [(CX - 125, 207), (CX + 125, 207)]}


# ---- callouts and tags
def callout(cv, a, b):
    """A 3 px yellow line, kept on whole pixels so it stays crisp as the game's."""
    (ax, ay), (bx, by) = a, b
    if ax == bx:
        ax = bx = math.floor(ax) + 0.5
    if ay == by:
        ay = by = math.floor(ay) + 0.5
    g = Grid(min(ax, bx) - 4, min(ay, by) - 4, max(ax, bx) + 4, max(ay, by) + 4)
    d = seg_dist(g, ax, ay, bx, by)
    # square ends: no round caps past the ends, along the line
    if ax == bx:
        d = np.where((g.y < min(ay, by)) | (g.y > max(ay, by)), 99, d)
    elif ay == by:
        d = np.where((g.x < min(ax, bx)) | (g.x > max(ax, bx)), 99, d)
    fill(cv, g, d - CALLOUT / 2, YELLOW)


def tag_box(cv, cx, cy, w, h, label=None, tilt=0.0):
    """A white tag with slightly uneven sides (hand-placed, as the game's) and a translucent black border."""
    hw, hh = w / 2 - 12, h / 2 - 12
    t = math.radians(tilt)
    quad = [(-hw, -hh - 1.5), (hw + 1.5, -hh + 1), (hw, hh), (-hw - 1, hh - 0.5)]
    pts = [(cx + x * math.cos(t) - y * math.sin(t), cy + x * math.sin(t) + y * math.cos(t)) for x, y in quad]
    g = Grid(*bbox(pts, 20))
    d = poly_sdf(g, pts) - 12
    fill(cv, g, d, radial(g, cx, cy, max(w, h) * 0.62, (253, 253, 253), (236, 236, 236)))
    stroke(cv, g, d + 0.25, 4.2, (0, 0, 0), TAG_BORDER_A)
    if label:
        text(cv, label, cx + 1, cy + 1, 30, 9.5, INK)


def tag_circle(cv, cx, cy, symbol):
    g = Grid(cx - 44, cy - 44, cx + 44, cy + 44)
    d = circle_sdf(g, cx, cy, 36)
    fill(cv, g, d, radial(g, cx, cy, 40, (253, 253, 253), (236, 236, 236)))
    stroke(cv, g, d + 0.25, 4.2, (0, 0, 0), TAG_BORDER_A)
    if symbol == "cross":
        ps_symbol(cv, "cross", cx, cy, 44, 9.5, INK)
    else:
        g = Grid(cx - 30, cy - 30, cx + 30, cy + 30)
        stroke(cv, g, circle_sdf(g, cx, cy, 16), 8.5, INK)


def stick_icon(cv, cx, cy):
    """The 'move the stick' icon: a round cap on a short stem, white with a dark border."""
    g = Grid(cx - 46, cy - 36, cx + 46, cy + 50)
    stem = ellipse_sdf(g, cx, cy + 27, 18, 13)
    stroke(cv, g, stem, 4.0, (0, 0, 0), TAG_BORDER_A)
    fill(cv, g, stem, (240, 240, 240))
    cap = ellipse_sdf(g, cx, cy, 38, 26)
    fill(cv, g, cap, radial(g, cx, cy - 4, 40, (253, 253, 253), (236, 236, 236)))
    stroke(cv, g, cap + 0.25, 4.2, (0, 0, 0), TAG_BORDER_A)


def tilt_arrow(cv, side):
    """A thick white double-headed arc beside the controller: tilt to steer."""
    s = -1 if side < 0 else 1
    apex_x = CX + s * 372
    r = 200.0
    ccx = apex_x - s * r
    half = math.asin(140 / r)
    a_mid = 0.0 if s > 0 else math.pi
    pts = arc(ccx, 380, r, a_mid - half * 0.86, a_mid + half * 0.86, 64)
    g = Grid(*bbox(pts, 40))
    fill(cv, g, polyline_dist(g, pts) - 8.0, (255, 255, 255))
    for end, sgn in ((a_mid - half, -1), (a_mid + half, 1)):
        tip = (ccx + r * math.cos(end), 380 + r * math.sin(end))
        # tangent at the tip, pointing away from the arc
        tx, ty = -math.sin(end) * sgn, math.cos(end) * sgn
        nx, ny = math.cos(end), math.sin(end)
        back = 44
        head = [tip, (tip[0] - tx * back + nx * 25, tip[1] - ty * back + ny * 25),
                (tip[0] - tx * back - nx * 25, tip[1] - ty * back - ny * 25)]
        g = Grid(*bbox(head, 4))
        fill(cv, g, poly_sdf(g, head) - 2.0, (255, 255, 255))


def picture(kind, face):
    cv = Canvas()
    tilt = kind == "tilt"
    if tilt:
        for side in (-1, 1):
            tilt_arrow(cv, side)
    parts = controller(cv, lit_stick=not tilt, lit_face=face)
    # L1 / R1
    for (bx, by), label, dx in zip(parts["bumpers"], ("L1", "R1"), (-0.0, 0.0)):
        x = math.floor(bx) + 0.5
        callout(cv, (x, 137), (x, by + 2))
        tag_box(cv, x, 96, 108, 62, label, tilt=-1.2 if label == "L1" else 1.0)
    # the A button
    fx, fy = parts["faces"][face]
    lx = 1092 if tilt else 1000
    callout(cv, (fx + 20, fy), (lx - 38, fy))
    tag_circle(cv, lx, fy, face)
    # the stick
    if not tilt:
        sx, sy = parts["lstick"]
        callout(cv, (316, sy), (sx, sy))
        stick_icon(cv, 266, sy - 6)
    return cv.straight_rgba8()


# ---- output
def png(path_, rgba):
    h, w, _ = rgba.shape
    raw = b"".join(b"\0" + rgba[y].tobytes() for y in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path_, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def astc(path_, rgba):
    """ASTC 4x4 by ImageIO (sips), rows top-down: ImageIO stores the image bottom-up, so it gets it flipped."""
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "flipped.png")
        png(src, rgba[::-1].copy())
        subprocess.run(["sips", "-s", "format", "astc", src, "--out", path_], check=True, stdout=subprocess.DEVNULL)
    with open(path_, "rb") as f:
        head = f.read(16)
    magic, bw, bh, bd = struct.unpack_from("<IBBB", head)
    w = int.from_bytes(head[7:10], "little")
    h = int.from_bytes(head[10:13], "little")
    if magic != 0x5CA1AB13 or (bw, bh, bd) != (4, 4, 1) or (w, h) != (W, H):
        raise SystemExit(f"{path_}: sips wrote {bw}x{bh}x{bd} blocks, {w}x{h}: 4x4x1 {W}x{H} expected")
    if os.path.getsize(path_) != 16 + ((W + 3) // 4) * ((H + 3) // 4) * 16:
        raise SystemExit(f"{path_}: unexpected size")


def main(argv):
    if not argv or argv[0].startswith("-"):
        print(__doc__, file=sys.stderr)
        return 2
    out = argv[0]
    png_only = "--png-only" in argv
    os.makedirs(out, exist_ok=True)
    for kind in ("stick", "tilt"):
        for face in ("cross", "circle"):
            rgba = picture(kind, face)
            name = f"{kind}_{face}"
            png(os.path.join(out, name + ".png"), rgba)
            if not png_only:
                astc(os.path.join(out, name + ".astc"), rgba)
            print(f"pad_art: {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
