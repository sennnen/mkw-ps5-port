#!/usr/bin/env python3
"""Trace the reference DualSense drawing into the Bezier tables of tools/ps5/pad_art.swift (D-074).

The reference is the DualSense template of e7d/gamepad-viewer (MIT, docs/REFERENCES.md): a flat front-view drawing,
`base-white.png` (1200x698) with its parts as sprites placed by `template.css`. It is not in this repository:
download it into $MKW_WORK_DIR/padart-src/gamepad-viewer-dualsense/ (REFERENCES.md has the URL, commit and hashes).

What is read off it: the outline of the shell and the centre piece together (the silhouette), the outline of
everything that is not the two light wings (the centre piece with the touchpad: its seam with the wings), the touchpad,
one bumper, one d-pad key, the Create button's place and lean, and the places and sizes of the sticks, face buttons,
PS button, mute button and speaker holes. Outlines are followed on the anti-aliased coverage enlarged 4x, smoothed (sigma 2.5 px), made
symmetric about the centre line (each half averaged with the mirror image of the other), cut at their corners and
fitted with cubic Beziers (Schneider's least-squares fit, 0.3 px). Everything is printed in millimetres: x from the
centre line, y from the top of the shell, the silhouette's width taken as the pad's 160 mm.

Usage (numpy: mkwr's uv environment):
  cd mkwr && uv run python ../tools/ps5/pad_trace.py REFERENCE_DIR [--dump DIR]
prints the Swift tables (two blocks; each goes between its TRACED markers in pad_art.swift); --dump writes the
regions as PGM files.
"""

import math
import re
import struct
import sys
import zlib

import numpy as np


# ---- PNG (8-bit RGBA or RGB, not interlaced)
def read_png(path):
    data = open(path, "rb").read()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", path
    pos, idat, w = 8, b"", 0
    while pos < len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
            assert depth == 8 and ctype in (2, 6) and interlace == 0, (path, depth, ctype, interlace)
            bpp = 4 if ctype == 6 else 3
        elif kind == b"IDAT":
            idat += body
    raw = zlib.decompress(idat)
    stride = w * bpp
    out = np.zeros((h, stride), np.uint8)
    prev = bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        if f == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif f == 3:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 255
        elif f == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out[y] = np.frombuffer(bytes(line), np.uint8)
        prev = line
    img = out.reshape(h, w, bpp).astype(np.int32)
    if bpp == 3:
        img = np.concatenate([img, np.full((h, w, 1), 255, np.int32)], axis=2)
    return img


# ---- regions
def flood(allowed, seeds):
    reg = np.zeros_like(allowed)
    for x, y in seeds:
        assert allowed[y, x], ("seed not in region", x, y)
        reg[y, x] = True
    n = 0
    while True:
        g = reg.copy()
        g[1:] |= reg[:-1]
        g[:-1] |= reg[1:]
        g[:, 1:] |= reg[:, :-1]
        g[:, :-1] |= reg[:, 1:]
        g &= allowed
        m = int(g.sum())
        if m == n:
            return g
        n, reg = m, g


def close1(mask):
    """Fill one-pixel gaps (dilate, then erode)."""
    d = mask.copy()
    d[1:] |= mask[:-1]; d[:-1] |= mask[1:]; d[:, 1:] |= mask[:, :-1]; d[:, :-1] |= mask[:, 1:]
    e = d.copy()
    e[1:] &= d[:-1]; e[:-1] &= d[1:]; e[:, 1:] &= d[:, :-1]; e[:, :-1] &= d[:, 1:]
    return e | mask


def contour(mask):
    """The outer boundary of the region holding the first pixel in scan order, along pixel edges, clockwise."""
    m = np.pad(mask, 1)
    ys, xs = np.nonzero(m)
    i = np.lexsort((xs, ys))[0]
    sx, sy = int(xs[i]), int(ys[i])
    step = [(1, 0), (0, 1), (-1, 0), (0, -1)]
    right = [(0, 0), (-1, 0), (-1, -1), (0, -1)]     # the pixel ahead on the right, by heading
    left = [(0, -1), (0, 0), (-1, 0), (-1, -1)]
    x, y, d = sx, sy, 0
    pts = []
    while True:
        if not m[y + right[d][1], x + right[d][0]]:
            d = (d + 1) % 4          # turned: looked at again at the same corner
        elif m[y + left[d][1], x + left[d][0]]:
            d = (d + 3) % 4
        else:
            pts.append((x - 1.0, y - 1.0))
            x, y = x + step[d][0], y + step[d][1]
        if pts and (x, y, d) == (sx, sy, 0):
            break
        if len(pts) > 4 * mask.size:
            raise RuntimeError("contour does not close")
    return np.array(pts)


UP = 4   # outlines are followed on the coverage enlarged 4x, so they sit to a quarter pixel


def grow(mask, n=1):
    for _ in range(n):
        d = mask.copy()
        d[1:] |= mask[:-1]; d[:-1] |= mask[1:]; d[:, 1:] |= mask[:, :-1]; d[:, :-1] |= mask[:, 1:]
        mask = d
    return mask


def enlarge(cov):
    h, w = cov.shape
    xs = (np.arange(w * UP) + 0.5) / UP - 0.5
    ys = (np.arange(h * UP) + 0.5) / UP - 0.5
    rows = np.stack([np.interp(xs, np.arange(w), cov[y]) for y in range(h)])
    return np.stack([np.interp(ys, np.arange(h), rows[:, x]) for x in range(w * UP)], axis=1)


def outline(cov, sigma=2.5):
    """The closed outline of a coverage map (0..1) at one half, in pixels of the map, smoothed, a point per pixel."""
    ys, xs = np.nonzero(cov > 0.02)
    x0, x1, y0, y1 = max(xs.min() - 2, 0), xs.max() + 3, max(ys.min() - 2, 0), ys.max() + 3
    big = enlarge(cov[y0:y1, x0:x1]) > 0.5
    c = contour(big) / UP + np.array([x0, y0])
    c = smooth_closed(c, sigma * UP)
    return c[::UP]


def smooth_closed(p, sigma):
    n = len(p)
    r = int(3 * sigma) + 1
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2)
    k /= k.sum()
    ext = np.concatenate([p[-r:], p, p[:r]])
    return np.stack([np.convolve(ext[:, c], k, mode="valid") for c in range(2)], axis=1)[:n]


def smooth_open(p, sigma):
    """Smooth an open run, its ends kept."""
    n = len(p)
    r = int(3 * sigma) + 1
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2)
    k /= k.sum()
    ext = np.concatenate([2 * p[0] - p[1:r + 1][::-1], p, 2 * p[-1] - p[-r - 1:-1][::-1]])
    return np.stack([np.convolve(ext[:, c], k, mode="valid") for c in range(2)], axis=1)[:n]


# ---- Schneider's cubic fit (Graphics Gems I)
def bez(c, t):
    t = np.asarray(t)[:, None]
    return (1 - t) ** 3 * c[0] + 3 * (1 - t) ** 2 * t * c[1] + 3 * (1 - t) * t ** 2 * c[2] + t ** 3 * c[3]


def generate(pts, u, t1, t2):
    b0, b1, b2, b3 = (1 - u) ** 3, 3 * u * (1 - u) ** 2, 3 * u * u * (1 - u), u ** 3
    a1, a2 = t1[None, :] * b1[:, None], t2[None, :] * b2[:, None]
    c00, c01, c11 = (a1 * a1).sum(), (a1 * a2).sum(), (a2 * a2).sum()
    tmp = pts - (pts[0][None, :] * (b0 + b1)[:, None] + pts[-1][None, :] * (b2 + b3)[:, None])
    x0, x1 = (a1 * tmp).sum(), (a2 * tmp).sum()
    det = c00 * c11 - c01 * c01
    seg = np.linalg.norm(pts[-1] - pts[0])
    if abs(det) < 1e-12:
        al = ar = seg / 3
    else:
        al, ar = (x0 * c11 - x1 * c01) / det, (c00 * x1 - c01 * x0) / det
    if al < 1e-6 * seg or ar < 1e-6 * seg or al > seg or ar > seg:    # no loops, no handles past the chord
        al = ar = seg / 3
    return np.array([pts[0], pts[0] + t1 * al, pts[-1] + t2 * ar, pts[-1]])


def reparam(pts, u, c):
    d1 = 3 * (c[1:] - c[:-1])
    d2 = 2 * (d1[1:] - d1[:-1])
    t = u[:, None]
    q = bez(c, u)
    q1 = (1 - t) ** 2 * d1[0] + 2 * (1 - t) * t * d1[1] + t * t * d1[2]
    q2 = (1 - t) * d2[0] + t * d2[1]
    num = ((q - pts) * q1).sum(axis=1)
    den = (q1 * q1).sum(axis=1) + ((q - pts) * q2).sum(axis=1)
    den = np.where(np.abs(den) > 1e-12, den, np.inf)
    return np.clip(u - num / den, 0.0, 1.0)


def fit(pts, t1, t2, err, out):
    if len(pts) == 2:
        d = np.linalg.norm(pts[1] - pts[0]) / 3
        out.append(np.array([pts[0], pts[0] + t1 * d, pts[1] + t2 * d, pts[1]]))
        return
    seglen = np.linalg.norm(pts[1:] - pts[:-1], axis=1)
    u = np.concatenate([[0], np.cumsum(seglen)])
    u /= u[-1]
    c = generate(pts, u, t1, t2)
    for it in range(6):
        d = ((bez(c, u) - pts) ** 2).sum(axis=1)
        split = int(np.argmax(d))
        if d[split] < err:
            out.append(c)
            return
        if d[split] > err * 30:
            break
        u = reparam(pts, u, c)
        c = generate(pts, u, t1, t2)
    split = min(max(split, 1), len(pts) - 2)
    tc = pts[split - 1] - pts[split + 1]
    tc /= np.linalg.norm(tc)
    fit(pts[:split + 1], t1, tc, err, out)
    fit(pts[split:], -tc, t2, err, out)


def unit(v):
    return v / np.linalg.norm(v)


def corners(p, span=6, angle=40.0):
    """Indices of an open run where it turns sharply (a corner to keep)."""
    out = []
    best = None
    for i in range(span, len(p) - span):
        a, b = unit(p[i] - p[i - span]), unit(p[i + span] - p[i])
        t = math.degrees(math.acos(max(-1.0, min(1.0, float((a * b).sum())))))
        if t > angle:
            if best is None or t > best[1]:
                best = (i, t)
        elif best is not None:
            out.append(best[0])
            best = None
    if best is not None:
        out.append(best[0])
    return out


def fit_run(p, t_first=None, t_last=None, err=0.3 ** 2, keep_corners=True):
    """Cubic segments through an open run; tangents at its ends may be given (pointing into the run)."""
    cs = [i for i in (corners(p) if keep_corners else []) if 8 <= i <= len(p) - 9]   # none right at an end
    cuts = [0] + cs + [len(p) - 1]
    segs = []
    for a, b in zip(cuts[:-1], cuts[1:]):
        q = p[a:b + 1]
        k = min(4, len(q) - 1)
        t1 = t_first if (a == 0 and t_first is not None) else unit(q[k] - q[0])
        t2 = t_last if (b == len(p) - 1 and t_last is not None) else unit(q[-1 - k] - q[-1])
        fit(q, np.asarray(t1, float), np.asarray(t2, float), err, segs)
    return segs


# ---- symmetric outlines
def right_half(p, x0):
    """The clockwise closed outline's run on the right of x0, from its top crossing to its bottom crossing, each
    point averaged with the nearest point of the mirrored outline."""
    mirror = np.stack([2 * x0 - p[:, 0], p[:, 1]], axis=1)
    n = len(p)
    cross = [i for i in range(n) if (p[i - 1, 0] < x0) != (p[i, 0] < x0)]
    assert len(cross) == 2, ("outline crosses the centre line", len(cross))
    a, b = cross if p[cross[0], 0] >= x0 else cross[::-1]     # a: enters the right side
    idx = [(a + i) % n for i in range((b - a) % n)]
    run = p[idx]
    out = []
    for q in run:
        d = ((mirror - q) ** 2).sum(axis=1)
        out.append((q + mirror[int(np.argmin(d))]) / 2)
    out = np.array(out)
    first = np.array([x0, out[0, 1]])
    last = np.array([x0, out[-1, 1]])
    return np.concatenate([[first], out[out[:, 0] > x0 + 0.5], [last]])


class Frame:
    def __init__(self, x0, y0, k):
        self.x0, self.y0, self.k = x0, y0, k      # k: pixels per millimetre

    def mm(self, q, sx=1.0):
        return (sx * (q[0] - self.x0) / self.k, (q[1] - self.y0) / self.k)


def fmt(v):
    s = f"{v:.2f}".rstrip("0").rstrip(".")
    return "0" if s in ("-0", "") else s


def swift_symmetric(name, half, fr, comment):
    segs = fit_run(half, t_first=(1.0, 0.0), t_last=(1.0, 0.0))
    s = fr.mm(half[0])
    lines = [f"// {comment}", f"let {name} = symmetric(({fmt(s[0])}, {fmt(s[1])}), ["]
    for c in segs:
        nums = [fmt(v) for q in c[1:] for v in fr.mm(q)]
        lines.append("    [" + ", ".join(nums) + "],")
    lines.append("])")
    return "\n".join(lines), len(segs)


def swift_side(name, p, fr, comment, sx):
    """A closed one-sided outline as a Side path (sx mirrors the reference's left part onto the right)."""
    # start at the leftmost point so the cut is not at a corner of interest
    segs = []
    cs = corners(np.concatenate([p, p[:20]]))
    start = cs[0] % len(p) if cs else 0
    q = np.concatenate([p[start:], p[:start + 1]])
    segs = fit_run(q)
    s = fr.mm(q[0], sx)
    out = [f"// {comment}", f"func {name}(_ sx: Double) -> CGPath {{", f"    Side(sx).m({fmt(s[0])}, {fmt(s[1])})"]
    for c in segs:
        nums = [fmt(v) for pt in c[1:] for v in fr.mm(pt, sx)]
        out.append("        .c(" + ", ".join(nums) + ")")
    out.append("        .z().p")
    out.append("}")
    return "\n".join(out), len(segs)


def main(argv):
    if not argv or argv[0].startswith("-"):
        print(__doc__, file=sys.stderr)
        return 2
    ref = argv[0]
    dump = argv[argv.index("--dump") + 1] if "--dump" in argv else None
    img = read_png(f"{ref}/base-white.png")
    h, w, _ = img.shape
    assert (w, h) == (1200, 698), (w, h)
    r, g, b, a = (img[..., i] for i in range(4))
    solid = a > 128
    lightness = np.clip((np.minimum(np.minimum(r, g), b) - 40) / 185.0, 0, 1)
    soft_light, soft_dark = a / 255.0 * lightness, a / 255.0 * (1 - lightness)
    light = solid & (np.minimum(np.minimum(r, g), b) > 140) & (b - r < 25)
    touchpad = flood(light, [(597, 220)])
    wings = flood(light, [(300, 300), (900, 300)])
    assert not (touchpad & wings).any(), "touchpad and wings run together"
    centre = flood(solid & ~light, [(597, 420)])
    inner = close1(centre | touchpad)
    sil = close1(inner | wings)
    bumper = flood(solid & ~light, [(350, 145)])
    assert not (bumper & centre).any(), "bumper and centre run together"
    info = lambda name, m: print(f"// {name}: {int(m.sum())} px, x {np.nonzero(m.any(axis=0))[0][[0, -1]].tolist()}, "
                                 f"y {np.nonzero(m.any(axis=1))[0][[0, -1]].tolist()}", file=sys.stderr)
    for name, m in (("touchpad", touchpad), ("wings", wings), ("centre", centre), ("silhouette", sil), ("bumper", bumper)):
        info(name, m)
    if dump:
        for name, m in (("touchpad", touchpad), ("wings", wings), ("centre", centre), ("sil", sil), ("bumper", bumper)):
            with open(f"{dump}/{name}.pgm", "wb") as f:
                f.write(b"P5 %d %d 255\n" % (w, h) + (m.astype(np.uint8) * 255).tobytes())

    cov_wings, cov_touchpad = soft_light * grow(wings), soft_light * grow(touchpad)
    cov_inner = np.minimum(1.0, soft_dark * grow(centre) + cov_touchpad)
    cs = outline(np.minimum(1.0, cov_inner + cov_wings))
    x0 = (cs[:, 0].min() + cs[:, 0].max()) / 2
    k = (cs[:, 0].max() - cs[:, 0].min()) / 160.0
    half = right_half(cs, x0)
    fr = Frame(x0, half[0, 1], k)
    print(f"// centre line x {x0:.2f}, top y {half[0, 1]:.2f}, {k:.4f} px/mm, height {(cs[:, 1].max() - half[0, 1]) / k:.2f} mm",
          file=sys.stderr)
    out = []
    code, n = swift_symmetric("shell", half, fr, "The silhouette of the shell and the centre piece, right half, clockwise from the top centre.")
    out.append(code)
    code, n = swift_symmetric("seam", right_half(outline(cov_inner), x0), fr,
                              "Everything between the two light wings (the centre piece and the touchpad): its seam with the wings.")
    out.append(code)
    code, n = swift_symmetric("touchpad", right_half(outline(cov_touchpad), x0), fr, "The touchpad.")
    out.append(code)
    code, n = swift_side("bumper", outline(soft_dark * grow(bumper), 1.5), fr,
                         "L1 / R1 as they show above the shell (traced on the left, given for the right).", -1.0)
    out.append(code)

    # one d-pad key (the upper one), about the d-pad's centre, pointing up
    dp = read_png(f"{ref}/dpad.png")
    kc = outline(np.pad(dp[0:52, 37:74, 3] / 255.0, 2), 1.2) - 2
    kx0 = (kc[:, 0].min() + kc[:, 0].max()) / 2
    dpad_c = (286 + 125 / 2, 220 + 126 / 2)                      # template.css: .dpad
    kf = Frame(kx0, dpad_c[1] - 220, k)                           # the key's sprite sits at the d-pad box's top
    code, n = swift_symmetric("dpadKey", right_half(kc, kx0), kf, "One d-pad key about the d-pad's centre, pointing up (right half).")
    out.append(code.replace("let dpadKey = symmetric(", "let dpadKey: (start: (Double, Double), segs: [[Double]]) = (").replace("\n])", "\n])"))

    # places and sizes
    def mmx(x): return (x - x0) / k
    def mmy(y): return (y - fr.y0) / k
    lines = ["// Places and sizes (millimetres), from template.css and the sprites."]
    lines.append(f"let dpadC = ({fmt(mmx(dpad_c[0] + 0.5))}, {fmt(mmy(dpad_c[1]))})   // left/right keys reach {fmt(125 / 2 / k)} mm, up/down {fmt(126 / 2 / k)} mm")
    # face buttons: .buttons at left 762 top 200, 170x171; sprites 55x55
    bt = read_png(f"{ref}/buttons.png")
    rad = math.sqrt((bt[0:55, 0:55, 3] > 128).sum() / math.pi)
    centres = {"cross": (762 + 58 + 27.5, 200 + 171 - 27.5), "circle": (762 + 170 + 3 - 27.5, 200 + 57 + 27.5),
               "square": (762 + 27.5, 200 + 57 + 27.5), "triangle": (762 + 58 + 27.5, 200 + 171 - 119 - 27.5)}
    fx = (centres["circle"][0] + centres["square"][0]) / 2
    fy = (centres["cross"][1] + centres["triangle"][1]) / 2
    lines.append(f"let faceC = ({fmt(mmx(fx))}, {fmt(mmy(fy))})")
    lines.append(f"let faceOffset = {fmt((centres['circle'][0] - centres['square'][0]) / 2 / k)}, "
                 f"faceOffsetY = {fmt((centres['cross'][1] - centres['triangle'][1]) / 2 / k)}, faceR = {fmt(rad / k)}")
    # sticks: .sticks at left 422 top 348, 364 wide; a stick is 94x94, the right one 105 from the right edge
    sl, sr = (422 + 47, 348 + 47), (422 + 364 - 105 + 47, 348 + 47)
    prof = [int(v) for v in img[sl[1], sl[0] - 70:sl[0] + 1, 0][::-1]]         # greys leftwards from the centre
    dish = next(i for i, v in enumerate(prof) if v < 26)                       # dish | rim | outer ring | centre piece
    rim = next(i for i, v in enumerate(prof) if v < 17)
    cap = next(i for i, v in enumerate(prof) if i > rim and v > 21)
    lines.append(f"let stickC = ({fmt((sr[0] - sl[0]) / 2 / k)}, {fmt(mmy(sl[1] + 0.5))})")
    lines.append(f"let stickCapR = {fmt(cap / k)}, stickRimR = {fmt(rim / k)}, stickDishR = {fmt(dish / k)}")
    # Create / Options: the sprite's place and lean
    sel = read_png(f"{ref}/select.png")[..., 3] > 128
    ys, xs = np.nonzero(sel)
    pts = np.stack([xs - xs.mean(), ys - ys.mean()], axis=1)
    ev, evec = np.linalg.eigh(pts.T @ pts / len(pts))
    axis = evec[:, 1] * (1 if evec[1, 1] > 0 else -1)
    lean = math.degrees(math.atan2(axis[0], axis[1]))
    along, across = pts @ axis, pts @ np.array([axis[1], -axis[0]])
    scx, scy = 227 + 170 + xs.mean() + 0.5, 142 + 46 + 30 - 43 + ys.mean() + 0.5
    lines.append(f"let createC = ({fmt(-mmx(scx))}, {fmt(mmy(scy))}), createHalf = ({fmt((across.max() - across.min() + 1) / 2 / k)}, "
                 f"{fmt((along.max() - along.min() + 1) / 2 / k)}), createLean = {fmt(lean)}   // degrees, top outwards")

    # PS button (the logo's box in template.css: we draw a plain round button there), mute button, speaker holes
    lines.append(f"let psC = (0.0, {fmt(mmy(700 - 264 - 50))})")

    def blobs(y0, y1, xa, xb):
        """Dark marks (grey under 16) in a box of the base picture: rows of (y, [x centres], half width, half height)."""
        dark = img[y0:y1, xa:xb, 0] < 16
        rows, cur = [], None
        for y in range(dark.shape[0]):
            if dark[y].any():
                cur = [y, y] if cur is None else [cur[0], y]
            elif cur is not None:
                rows.append(cur); cur = None
        if cur is not None:
            rows.append(cur)
        res = []
        for a_, b_ in rows:
            line = dark[(a_ + b_) // 2]
            runs = []
            for x in range(len(line)):
                if line[x]:
                    if runs and runs[-1][1] == x - 1:
                        runs[-1][1] = x
                    else:
                        runs.append([x, x])
            res.append((mmy(y0 + (a_ + b_ + 1) / 2), [mmx(xa + (p_ + q_ + 1) / 2) for p_, q_ in runs],
                        float(np.mean([(q_ - p_ + 1) / 2 for p_, q_ in runs])) / k, (b_ - a_ + 1) / 2 / k))
        return res
    sp = blobs(325, 362, 540, 656)
    lines.append("let speakerRows: [(y: Double, xs: [Double])] = ["
                 + ", ".join(f"({fmt(y)}, [{', '.join(fmt(x) for x in xs_)}])" for y, xs_, _, _ in sp) + "]")
    lines.append(f"let speakerR = {fmt(float(np.mean([hw for _, _, hw, _ in sp])))}")
    mu = blobs(420, 452, 540, 656)
    assert len(mu) == 1 and len(mu[0][1]) == 1, mu
    lines.append(f"let muteC = ({fmt(mu[0][1][0])}, {fmt(mu[0][0])}), muteHalf = ({fmt(mu[0][2])}, {fmt(mu[0][3])})")
    # the light bar: the bluish strip beside the touchpad, bright down to where it turns the corner
    blue = solid & (b - r > 60)
    ysb = np.nonzero(blue.any(axis=1))[0]
    lines.append(f"let lightBarY = ({fmt(mmy(ysb[0]))}, {fmt(mmy(ysb[-1] + 1))})")
    def doubles(line):     # whole numbers as Swift Doubles
        code, sep, note = line.partition("//")
        return re.sub(r"(?<![\w.])(-?\d+)(?![\w.])", r"\1.0", code) + sep + note
    print("// TRACED PLACES BEGIN (tools/ps5/pad_trace.py)\n" + "\n".join(doubles(l) for l in lines) + "\n// TRACED PLACES END\n")
    print("// TRACED OUTLINES BEGIN (tools/ps5/pad_trace.py)\n" + "\n\n".join(out) + "\n// TRACED OUTLINES END")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
