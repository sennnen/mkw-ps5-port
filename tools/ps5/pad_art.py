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
    """A closed outline from its right half (top centre to bottom centre, clockwise) mirrored about x = cx, the half's
    x scaled by SX."""
    right = [(cx + x * SX, y) for x, y in half]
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
SX = 0.95    # the body's outlines narrowed to fit between the game's tags as its Pro Controller does (x 370-899)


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
    pts = path((96, 224), [((108, 212), (132, 206), (168, 206)), ((200, 206), (226, 213), (243, 234)),
                           ((250, 244), (252, 254), (250, 260)), (180, 238)])
    return [(CX + s * SX * x, y) for x, y in pts]


def dpad(cv, cx, cy):
    """Four separate keys, each a rounded arrow pointing at the centre (the DualSense's)."""
    for ang in (0, 90, 180, 270):
        a = math.radians(ang)
        ca, sa = math.cos(a), math.sin(a)

        def rot(u, v):
            return (cx + u * ca - v * sa, cy + u * sa + v * ca)
        # in local coordinates: u outwards from the centre, v across
        loc = [(8, 0), (16, -11), (39, -11), (39, 11), (16, 11)]
        pts = [rot(u, v) for u, v in loc]
        g = Grid(*bbox(pts, 6))
        d = poly_sdf(g, pts) - 2.5
        fill(cv, g, d, KEY)
        stroke(cv, g, d, LINE, (0, 0, 0))
        tri = [rot(33, 0), rot(25, -5), rot(25, 5)]   # a small arrow, pointing out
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


FACE_R = 18.0


def face_buttons(cv, cx, cy, lit):
    """Triangle, circle, cross, square; lit: the one in yellow (its callout goes from it)."""
    pos = {"triangle": (0, -37), "circle": (37, 0), "cross": (0, 37), "square": (-37, 0)}
    for kind, (dx, dy) in pos.items():
        x, y = cx + dx, cy + dy
        g = Grid(x - 24, y - 24, x + 24, y + 24)
        d = circle_sdf(g, x, y, FACE_R)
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
    rim = path((CX - 205, 234), [((CX - 124, 228), (CX + 124, 228), (CX + 205, 234))])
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
        bar = path((CX + s * 107, 246), [((CX + s * 107, 278), (CX + s * 104.5, 302), (CX + s * 97, 324))])
        g = Grid(*bbox(bar, 5))
        dd = polyline_dist(g, bar)
        stroke(cv, g, dd - 1.6, 1.4, (0, 0, 0))
        fill(cv, g, dd - 1.6, (196, 196, 196))
    # create / options
    for s in (-1, 1):
        small_button(cv, [(CX + s * 118, 236), (CX + s * 123, 254)], 5.0)
    # d-pad, face buttons, sticks, PS and mute buttons
    dpad(cv, CX - 168, 298)
    faces = face_buttons(cv, CX + 168, 298, lit_face)
    stick(cv, CX - 78, 382, lit_stick)
    stick(cv, CX + 78, 382, False)
    g = Grid(CX - 16, 368, CX + 16, 400)
    d = circle_sdf(g, CX, 384, 10)
    fill(cv, g, d, KEY)
    stroke(cv, g, d, LINE, (0, 0, 0))
    small_button(cv, [(CX - 9, 418), (CX + 9, 418)], 4.5)
    # the outline last, over everything at the edge
    stroke(cv, gb, db, OUTLINE, (0, 0, 0))
    return {"faces": faces, "lstick": (CX - 78, 382)}


# ---- callouts and tags, where the game's are: the game writes its own labels ("Use item", "Steer", ...) beside them
# at fixed places, so every tag has the original's centre and outer size (border included), read off its pictures
TAG_L = (496.5, 92.5, 91, 65)     # centre x, y, outer width, height: [451, 542) x [60, 125)
TAG_R = (767.5, 92.5, 91, 65)
TAG_A = {"stick": (965.0, 315.0), "tilt": (1049.0, 315.0)}   # circles 80 across
TAG_A_D = 80
TAG_STICK = (296.5, 316.0, 81, 78)   # the stick icon: [256, 337) x [277, 355)
LINE_LR_Y = (137, 210)            # L / R callouts: from under the tag down into the bumper
LINE_A_Y = 315                    # the A callout's rows 314-316
LINE_STICK_Y = 316                # the stick callout's rows 315-317
LINE_GAP = 13                     # the game's callouts stop this far short of a round tag
BORDER = 2.35                     # how far a tag's border reaches past its shape (all of it)
BORDER_HALF = 1.4                 # ... where it is half opaque: the box edges measured on the game's tags


def callout(cv, pts):
    """A 3 px yellow line through pts; horizontal and vertical runs sit on whole pixels so they stay crisp as the
    game's (a run at x or y = n covers pixels n-1..n+1), turns are 45 degrees."""
    pts = [(x + 0.5, y + 0.5) for x, y in pts]
    g = Grid(*bbox(pts, 4))
    fill(cv, g, polyline_dist(g, pts) - CALLOUT / 2, YELLOW)


def tag_box(cv, tag, label):
    """A white tag with slightly uneven sides (hand-placed, as the game's, but inside the original's box) and a
    translucent black border."""
    cx, cy, w, h = tag
    hw, hh = w / 2 - BORDER_HALF - 12, h / 2 - BORDER_HALF - 12
    quad = [(-hw, -hh), (hw, -hh + 1.5), (hw - 1, hh), (-hw, hh - 1)]
    pts = [(cx + x, cy + y) for x, y in quad]
    g = Grid(*bbox(pts, 20))
    d = poly_sdf(g, pts) - 12
    fill(cv, g, d, radial(g, cx, cy, max(w, h) * 0.62, (253, 253, 253), (236, 236, 236)))
    stroke(cv, g, d + 0.25, 4.2, (0, 0, 0), TAG_BORDER_A)
    text(cv, label, cx + 0.5, cy + 0.5, 30, 9.5, INK)


def tag_circle(cv, cx, cy, symbol):
    g = Grid(cx - 46, cy - 46, cx + 46, cy + 46)
    d = circle_sdf(g, cx, cy, TAG_A_D / 2 - BORDER_HALF)
    fill(cv, g, d, radial(g, cx, cy, 42, (253, 253, 253), (236, 236, 236)))
    stroke(cv, g, d + 0.25, 4.2, (0, 0, 0), TAG_BORDER_A)
    if symbol == "cross":
        ps_symbol(cv, "cross", cx, cy, 46, 10, INK)
    else:
        g = Grid(cx - 30, cy - 30, cx + 30, cy + 30)
        stroke(cv, g, circle_sdf(g, cx, cy, 17), 9, INK)


def stick_icon(cv, tag):
    """The 'move the stick' icon: a round cap on a short stem, white with a dark border, filling the original's box."""
    cx, cy0, w, h = tag
    rx = w / 2 - BORDER
    top = cy0 - h / 2 + BORDER
    cap_ry, stem_ry = 26.0, 14.0
    cy = top + cap_ry                          # the cap's centre
    sy = cy0 + h / 2 - BORDER - stem_ry        # the stem's
    g = Grid(cx - w / 2 - 4, cy0 - h / 2 - 4, cx + w / 2 + 4, cy0 + h / 2 + 4)
    stem = ellipse_sdf(g, cx, sy, 18, stem_ry)
    fill(cv, g, stem, (240, 240, 240))
    stroke(cv, g, stem + 0.25, 4.2, (0, 0, 0), TAG_BORDER_A)
    cap = ellipse_sdf(g, cx, cy, rx, cap_ry)
    fill(cv, g, cap, radial(g, cx, cy - 4, 40, (253, 253, 253), (236, 236, 236)))
    stroke(cv, g, cap + 0.25, 4.2, (0, 0, 0), TAG_BORDER_A)


# The tilt arrows: the left one fills the original's box [285, 356) x [225, 531), 18 px thick; the right one is its
# mirror image (the original's is at [907, 978): mirrored about x = 631.5)
ARROW = {"outer_x": 285.0, "top": 226.0, "bottom": 530.0, "thick": 18.0, "head_back": 42.0, "head_half": 21.0}


def tilt_arrow(cv, side):
    """A thick white double-headed arc beside the controller: tilt to steer."""
    a = ARROW
    cy = (a["top"] + a["bottom"]) / 2
    chord = (a["bottom"] - a["top"]) / 2
    apex = a["outer_x"] + a["thick"] / 2     # the arc's centre line at its middle
    r = 222.0
    half = math.asin(chord / r)
    ccx = apex + r
    pts = arc(ccx, cy, r, math.pi - half * 0.84, math.pi + half * 0.84, 64)
    heads = []
    for end, sgn in ((math.pi - half, -1), (math.pi + half, 1)):
        tip = (ccx + r * math.cos(end), cy + r * math.sin(end))
        tx, ty = -math.sin(end) * sgn, math.cos(end) * sgn
        nx, ny = math.cos(end), math.sin(end)
        b, w = a["head_back"], a["head_half"]
        heads.append([tip, (tip[0] - tx * b + nx * w, tip[1] - ty * b + ny * w),
                      (tip[0] - tx * b - nx * w, tip[1] - ty * b - ny * w)])
    if side > 0:
        pts = [(W - x, y) for x, y in pts]
        heads = [[(W - x, y) for x, y in h] for h in heads]
    g = Grid(*bbox(pts, 40))
    fill(cv, g, polyline_dist(g, pts) - a["thick"] / 2, (255, 255, 255))
    for h in heads:
        g = Grid(*bbox(h, 4))
        fill(cv, g, poly_sdf(g, h) - 1.5, (255, 255, 255))


def picture(kind, face):
    cv = Canvas()
    tilt = kind == "tilt"
    if tilt:
        for side in (-1, 1):
            tilt_arrow(cv, side)
    parts = controller(cv, lit_stick=not tilt, lit_face=face)
    # L1 / R1: straight down from the tags into the bumpers
    for tag, label in ((TAG_L, "L1"), (TAG_R, "R1")):
        x = math.floor(tag[0])
        callout(cv, [(x, LINE_LR_Y[0]), (x, LINE_LR_Y[1])])
        tag_box(cv, tag, label)
    # the A button: level out of the tag, outside the body a 45-degree turn to the button's height
    fx, fy = parts["faces"][face]
    ax, ay = TAG_A[kind]
    y0 = LINE_A_Y
    yb = round(fy - 0.5)
    bend = 890
    end = round(fx + FACE_R) - 1
    callout(cv, [(ax - TAG_A_D / 2 - LINE_GAP, y0), (bend, y0), (bend - abs(yb - y0), yb), (end, yb)])
    tag_circle(cv, ax, ay, face)
    # the stick: level out of the icon, outside the body 45 degrees down to the stick's height, then to it
    if not tilt:
        sx, sy = parts["lstick"]
        y0 = LINE_STICK_Y
        yb = round(sy - 0.5)
        bend = 372
        start = TAG_STICK[0] + TAG_STICK[2] / 2 + 14
        callout(cv, [(start, y0), (bend, y0), (bend + (yb - y0), yb), (round(sx - 21), yb)])
        stick_icon(cv, TAG_STICK)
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
