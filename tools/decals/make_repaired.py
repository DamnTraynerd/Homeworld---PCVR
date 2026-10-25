# PC VR 0.30: "repaired" version of every damage decal - improvised field repairs.
# Each hit's footprint is covered by overlapping scrap plates: odd shapes, odd
# angles, mismatched greys, uneven welds and rivets. Writes damage_repaired.png.
import numpy as np, cv2
from PIL import Image
from scipy import ndimage as ndi
N = 256
D = np.asarray(Image.open('damage_decals.png')).astype(float) / 255
yy, xx = np.mgrid[0:N, 0:N]
ss = lambda a, b, x: np.clip((x - a) / (b - a), 0, 1) ** 2 * (3 - 2 * np.clip((x - a) / (b - a), 0, 1))
GREYS = [0.70, 0.62, 0.56, 0.49, 0.42, 0.36]
TINTS = [np.array([1.0, 1.0, 1.0]), np.array([1.02, 1.0, 0.97]), np.array([0.98, 0.99, 1.03])]

def quad(rng, cx, cy, w, h, ang, jag=0.0):
    """A hand-cut plate: a rough rectangle with uneven corners, some cut off."""
    hw, hh = w / 2, h / 2
    corners = [(-hw, -hh), (hw, -hh), (hw, hh), (-hw, hh)]
    pts = []
    for (x, y) in corners:
        x += rng.uniform(-jag, jag) * w; y += rng.uniform(-jag, jag) * h
        if rng.random() < 0.12:                      # now and then a corner trimmed off
            c1 = c2 = rng.uniform(0.08, 0.16) * min(w, h)
            pts.append((x - np.sign(x) * c1, y)); pts.append((x, y - np.sign(y) * c2))
        else:
            pts.append((x, y))
    p = np.array(pts); t = np.deg2rad(ang)
    R = np.array([[np.cos(t), -np.sin(t)], [np.sin(t), np.cos(t)]])
    p = p @ R.T + [cx, cy]
    p = np.clip(p, 6, N - 7)
    return cv2.convexHull(p.astype(np.float32)).reshape(-1, 2).astype(np.int32)

def cover(rng, foot):
    pts = np.argwhere(foot)[:, ::-1].astype(np.float32)
    (cx, cy), (w, h), ang = cv2.minAreaRect(pts)
    if w < h: w, h, ang = h, w, ang + 90
    w += 10; h += 10
    polys = []
    if w / h > 2.6:
        # long damage: two or three strips of different lengths, overlapping, each a bit off-line
        k = rng.integers(2, 4); cuts = np.sort(rng.uniform(0.2, 0.8, k - 1)); edges = np.concatenate([[0], cuts, [1]])
        t = np.deg2rad(ang)
        for i in range(k):
            a0, a1 = edges[i] - 0.06, edges[i + 1] + 0.06
            mid = (a0 + a1) / 2 - 0.5; L = (a1 - a0) * w
            px = cx + np.cos(t) * mid * w + rng.normal(0, h * 0.1); py = cy + np.sin(t) * mid * w + rng.normal(0, h * 0.1)
            polys.append(quad(rng, px, py, L, h * rng.uniform(1.0, 1.35), ang + rng.uniform(-5, 5)))
    elif w > 70 and rng.random() < 0.75:
        # pieced from two or three rectangles of different sizes, overlapping
        t = np.deg2rad(ang); split = rng.uniform(0.35, 0.65)
        for lo, hi in [(0, split + 0.08), (split - 0.08, 1)]:
            mid = (lo + hi) / 2 - 0.5
            px = cx + np.cos(t) * mid * w; py = cy + np.sin(t) * mid * w
            polys.append(quad(rng, px + rng.normal(0, 2), py + rng.normal(0, 2), (hi - lo) * w, h * rng.uniform(0.92, 1.1), ang + rng.uniform(-6, 6)))
        if rng.random() < 0.5:
            polys.append(quad(rng, cx + rng.normal(0, w * 0.1), cy + rng.normal(0, h * 0.1), w * rng.uniform(0.3, 0.45), h * rng.uniform(0.35, 0.6), ang + 90 + rng.uniform(-8, 8)))
    else:
        # main plate, a little off-centre and skewed
        polys.append(quad(rng, cx + rng.normal(0, w * 0.04), cy + rng.normal(0, h * 0.04),
                          w * rng.uniform(1.0, 1.12), h * rng.uniform(1.0, 1.12), ang + rng.uniform(-8, 8)))
    # one or two smaller scraps tacked over an edge, at their own angle
    for j in range(rng.integers(0, 3) if w > 50 else rng.integers(0, 2)):
        e = rng.uniform(0, 2 * np.pi)
        ex = cx + np.cos(e) * w * 0.38; ey = cy + np.sin(e) * h * 0.38
        if w / h > 2.6:      # long gouge: small scraps on the strip, the size of its width
            sw = rng.uniform(1.0, 1.6) * h; sh = rng.uniform(0.7, 1.1) * h
            ex = cx + np.cos(np.deg2rad(ang)) * rng.uniform(-0.4, 0.4) * w; ey = cy + np.sin(np.deg2rad(ang)) * rng.uniform(-0.4, 0.4) * w
        else:
            sw = rng.uniform(0.3, 0.5) * w; sh = rng.uniform(0.25, 0.45) * max(h, 20)
        polys.append(quad(rng, ex, ey, sw, sh, ang + rng.choice([0, 90]) + rng.uniform(-12, 12)))
    return polys

def render_cell(cell, seed):
    rng = np.random.default_rng(seed)
    a = cell[..., 3]; lumc = cell[..., :3].mean(-1)
    dmg = ((a > 0.55) & (lumc < 0.2)) | (a > 0.85)
    foot = ndi.binary_closing(ndi.gaussian_filter(dmg.astype(float), 1.5) > 0.4, iterations=3)
    foot = ndi.binary_dilation(foot, iterations=2)
    lab, n = ndi.label(foot)
    polys = []
    for k in range(1, n + 1):
        f = lab == k
        if f.sum() < 60: continue
        polys += cover(rng, f)
    col = np.zeros((N, N, 3)); alpha = np.zeros((N, N))
    if not polys: return col, alpha
    # leftover soot around the repair
    stain = np.minimum(ndi.gaussian_filter(a, 6) * 0.6, 0.18)
    col[:] = [0.06, 0.05, 0.045]; alpha = stain.copy()
    union = np.zeros((N, N), bool)
    for i, p in enumerate(polys):
        m = np.zeros((N, N), np.uint8); cv2.fillPoly(m, [p], 1); M = m.astype(bool)
        inside = ndi.distance_transform_edt(M); outside = ndi.distance_transform_edt(~M)
        # weld seam/bead and heat tint around this plate, drawn over what is beneath
        bw = rng.uniform(1.8, 3.4)
        lump = ndi.gaussian_filter(rng.random((N, N)), rng.uniform(0.8, 1.6)); lump = (lump - lump.min()) / (np.ptp(lump) + 1e-9)
        bead = (outside > 0) & (outside < bw * (0.6 + 0.8 * lump))
        tint = ss(bw, bw + 7, outside)
        halo = (outside >= bw * 0.6) & (outside < bw + 7) & ~bead
        heat = np.stack([np.interp(tint, [0, .5, 1], c) for c in ([0.55, 0.42, 0.30], [0.45, 0.33, 0.32], [0.30, 0.28, 0.40])], -1)
        ha = 0.3 * (1 - tint) * (rng.uniform(0.4, 1.0))
        col = np.where(halo[..., None], heat * ha[..., None] + col * (1 - ha[..., None]), col)
        alpha = np.where(halo, np.maximum(alpha, ha), alpha)
        # shadow this plate casts on plates already laid (it sits on top of them)
        sh = ndi.shift(M.astype(float), (2.5, 2.5), order=1) * (~M) * union
        col = col * (1 - 0.35 * sh[..., None])
        # the plate itself
        g = GREYS[rng.integers(len(GREYS))] * TINTS[rng.integers(len(TINTS))]
        gang = rng.uniform(0, np.pi)
        u = xx * np.cos(gang) + yy * np.sin(gang)
        grain = ndi.gaussian_filter(rng.random((N, N)), 0.7)
        grain = ndi.rotate(ndi.gaussian_filter(rng.random((N, N)), (0.5, 7)), np.rad2deg(gang), reshape=False, mode='wrap') - 0.5
        grime = ndi.gaussian_filter(rng.random((N, N)), rng.uniform(5, 10)); grime = (grime - grime.min()) / (np.ptp(grime) + 1e-9)
        gy, gx = np.gradient(ndi.gaussian_filter(np.minimum(inside, 4.0), 1.0))
        bevel = (-gx - gy) * 0.10
        base = g * (0.9 + 0.12 * grime)[..., None] + (grain * 0.05 + bevel)[..., None]
        # scuffs and old markings on salvaged plate
        if rng.random() < 0.5:
            sc = (ndi.gaussian_filter(rng.random((N, N)), 2) > 0.62) & M
            base[sc] *= 0.85
        col = np.where(M[..., None], base, col)
        alpha = np.where(M, 1.0, alpha)
        # bead on top of the plate edge, lumpy and uneven
        edge = M & (inside < bw * (0.4 + 0.7 * lump))
        bc = (0.30 + 0.22 * lump)[..., None] * np.array([1.0, 0.97, 1.0])
        col = np.where((bead | edge)[..., None], bc, col)
        alpha = np.where(bead | edge, 1.0, alpha)
        # rivets: only some plates, uneven spacing, some missing
        if rng.random() < 0.7:
            inset = rng.uniform(4.5, 7.5)
            ring = M & (np.abs(inside - inset) < 0.7)
            pts = np.argwhere(ring)
            if len(pts):
                rng.shuffle(pts)
                spacing = rng.uniform(7, 13); chosen = []
                for q in pts:
                    if all(np.hypot(*(q - c)) > spacing for c in chosen): chosen.append(q)
                    if len(chosen) > 60: break
                for qy, qx in chosen:
                    if rng.random() < 0.15: continue
                    rr = np.hypot(xx - qx, yy - qy)
                    dot = rr < rng.uniform(1.2, 1.9)
                    col[dot] = col[dot] * 0.45 + 0.4
                    hl = (rr < 1.0) & dot
                    col[hl] = 0.8
        union |= M
    return np.clip(col, 0, 1), np.clip(alpha, 0, 1)

out = np.zeros((4 * N, 4 * N, 4))
for r in range(4):
    for v in range(4):
        c, a = render_cell(D[r*N:(r+1)*N, v*N:(v+1)*N], 300 + 7 * r + v)
        out[r*N:(r+1)*N, v*N:(v+1)*N, :3] = c; out[r*N:(r+1)*N, v*N:(v+1)*N, 3] = a
Image.fromarray((out * 255 + .5).astype(np.uint8), 'RGBA').save('damage_repaired.png')
print('ok')
