# PC VR 0.30 battle-damage decal sheet: 4 rows x 4 variants, 256 px cells.
# Rows: 0 gun scorch, 1 missile crater, 2 beam gouge, 3 heavy damage.
# Writes damage_decals.png (RGBA: colour + coverage) and damage_glow.png (L: hot parts).
import numpy as np
from PIL import Image
from scipy import ndimage as ndi
N = 256

def fbm(seed, oct=5, base=4, pers=0.55):
    r = np.random.default_rng(seed); out = np.zeros((N, N)); amp = 1; tot = 0
    for o in range(oct):
        g = base * 2 ** o
        grid = r.random((g + 3, g + 3))
        z = ndi.zoom(grid, (N + 3 * N / g) / (g + 3), order=3)[:N, :N]
        out += amp * z; tot += amp; amp *= pers
    out /= tot; return (out - out.min()) / (out.max() - out.min() + 1e-9)

yy, xx = np.mgrid[0:N, 0:N] / (N - 1) * 2 - 1
R = np.hypot(xx, yy); A = np.arctan2(yy, xx)
ss = lambda a, b, x: np.clip((x - a) / (b - a), 0, 1) ** 2 * (3 - 2 * np.clip((x - a) / (b - a), 0, 1))

def ang_noise(seed, k=24, sharp=1.0):
    r = np.random.default_rng(seed); v = r.random(k)
    t = (A + np.pi) / (2 * np.pi) * k; i = np.floor(t).astype(int) % k; f = t - np.floor(t)
    f = f ** sharp if sharp != 1 else f
    return v[i] * (1 - f) + v[(i + 1) % k] * f

SOOT = np.array([0.045, 0.038, 0.032]); CHAR = np.array([0.11, 0.085, 0.065])
METAL = np.array([0.42, 0.43, 0.45]); RAW = np.array([0.58, 0.57, 0.55])

def mix(a, b, t): return a * (1 - t[..., None]) + b * t[..., None]

def aniso(seed, gy, gx):
    r = np.random.default_rng(seed); grid = r.random((gy + 3, gx + 3))
    z = ndi.zoom(grid, ((N * (gy + 3) / gy) / (gy + 3), (N * (gx + 3) / gx) / (gx + 3)), order=3)[:N, :N]
    return (z - z.min()) / (z.max() - z.min() + 1e-9)

def rot(ang, cx=0.0, cy=0.0):
    u = (xx - cx) * np.cos(ang) + (yy - cy) * np.sin(ang); v = -(xx - cx) * np.sin(ang) + (yy - cy) * np.cos(ang)
    return u, v

def gun(seed, vi=0):
    r = np.random.default_rng(seed)
    nf = fbm(seed + 9, 5, 10); speck = fbm(seed + 31, 2, 48)
    hits = [[(0, 0, 1.0, 1.0)],
            [(-0.22, -0.1, 0.75, 1.0), (0.25, 0.15, 0.6, 1.0)],
            [(-0.25, 0.2, 0.55, 1.0), (0.05, -0.25, 0.6, 1.0), (0.3, 0.25, 0.5, 1.0)],
            [(0, 0, 1.0, 2.4)]][vi]             # last: glancing hit, stretched
    col = np.zeros((N, N, 3)) + CHAR; alpha = np.zeros((N, N)); glow = np.zeros((N, N))
    for k, (cx, cy, sc, stretch) in enumerate(hits):
        ang = r.uniform(0, np.pi)
        u, v = rot(ang, cx, cy); u = u / stretch
        rr = np.hypot(u, v) / sc; aa = np.arctan2(v, u)
        rad = 0.42 * (0.75 + 0.35 * ang_noise(seed + k, 11)) + 0.1 * (nf - 0.5)
        d = rr / rad
        sc_a = (1 - ss(0.3, 1.0, d))
        sc_a = sc_a * (0.55 + 0.45 * ss(0.25, 0.6, speck + 0.6 * (1 - d)))
        rays = ss(0.6, 0.95, ang_noise(seed + 50 + k, 36, 3.0)) * (1 - ss(0.3, 1.35, d)) * 0.6
        a = np.maximum(sc_a, rays)
        pitR = 0.085 * (0.8 + 0.4 * ang_noise(seed + 70 + k, 7))
        pit = 1 - ss(pitR * 0.75, pitR, rr)
        ring = ss(pitR, pitR * 1.15, rr) * (1 - ss(pitR * 1.15, pitR * 1.8, rr))
        light = 0.5 + 0.5 * np.cos(aa + 2.3)
        c = mix(CHAR * 1.2, SOOT, ss(0.9, 0.15, d))
        c = mix(c, mix(SOOT, RAW, light), ring * 0.85)
        c = mix(c, np.array([0.012, 0.01, 0.008]), pit)
        a = np.maximum(a, np.maximum(pit, ring))
        col = mix(col, c, a / (np.maximum(alpha, a) + 1e-6) * (a > alpha))
        alpha = np.maximum(alpha, a)
        glow = np.maximum(glow, pit * 0.95 + ring * 0.5 + (1 - ss(0.0, 0.35, d)) * 0.25)
    return col, np.clip(alpha, 0, 1), np.clip(glow, 0, 1)

def crater(seed, vi=0):
    n = fbm(seed, 5, 4); nf = fbm(seed + 7, 4, 16)
    hs = [1.0, 0.7, 1.15, 0.85][vi]
    holeR = hs * (0.30 + 0.16 * ang_noise(seed, 11, 0.4)) + 0.05 * (nf - .5)
    tears = ang_noise(seed + 2, 7, 4.0)
    holeR = holeR + 0.14 * hs * ss(0.6, 1.0, tears)            # jagged tear-outs
    outR = 0.78 + 0.15 * ang_noise(seed + 4, 9) + 0.1 * (n - .5)
    rays = ang_noise(seed + 6, 56, 2.5)
    hole = 1 - ss(-0.02, 0.02, R - holeR)
    soot = 1 - ss(0.45, 1.0, R / outR)
    soot = np.maximum(soot, (1 - ss(0.5, 1.2, R / outR)) * ss(0.5, 0.95, rays) * 0.85)
    alpha = np.clip(np.maximum(soot * (0.75 + 0.25 * nf), hole), 0, 1)
    col = mix(CHAR, SOOT, ss(1.0, 0.45, R / outR))
    # bent lip: petals lit from upper-left
    lipw = 0.07 + 0.04 * n
    lip = ss(0.0, 0.015, R - holeR) * (1 - ss(lipw * 0.6, lipw, R - holeR))
    light = 0.5 + 0.5 * np.cos(A - (-2.3)); petal = 0.5 + 0.5 * np.sin(A * 9 + seed)
    col = mix(col, mix(METAL * 0.35, RAW, light * 0.8 + 0.2 * petal), lip * 0.9)
    # interior: deep dark with exposed frame ribs and a deck plate
    inside = np.full((N, N, 3), 0.02)
    r = np.random.default_rng(seed); ang = r.uniform(0, np.pi)
    u = xx * np.cos(ang) + yy * np.sin(ang); v = -xx * np.sin(ang) + yy * np.cos(ang)
    ribs = (np.abs(((u + r.uniform(0, .2)) / 0.16) % 1 - 0.5) < 0.09)
    beam = np.abs(v - r.uniform(-.1, .1)) < 0.035
    struct = (ribs | beam).astype(float) * ss(0.0, 0.25, holeR - R)
    shade = 0.10 + 0.12 * (0.5 + 0.5 * np.cos(A + 0.8))
    inside = mix(inside, METAL[None, None, :] * (shade * 2.2)[..., None], struct * 0.95)
    wall = ss(0.12, 0.0, holeR - R) * (0.5 + 0.5 * np.cos(A - 0.84))      # far inner wall catches the light
    inside = mix(inside, METAL * 0.45, wall * 0.7)
    depth = ss(0.0, 0.15, holeR - R)
    inside *= (1 - 0.5 * depth)[..., None]
    col = mix(col, inside, hole)
    embers = (fbm(seed + 13, 3, 40) > 0.86) * hole * 0.8
    glow = np.clip(lip * 1.0 * (0.4 + 0.6 * n) + embers + hole * 0.15 * nf, 0, 1)
    return col, alpha, glow

def gouge(seed, vi=0):
    r = np.random.default_rng(seed); n = fbm(seed, 5, 6); nf = fbm(seed + 3, 4, 20)
    ang = r.uniform(-0.35, 0.35)
    u = xx * np.cos(ang) + yy * np.sin(ang); v = -xx * np.sin(ang) + yy * np.cos(ang)
    if vi == 3:
        v = v - 0.28 * u ** 2 + 0.1
    wob = 0.06 * (fbm(seed + 8, 3, 3)[N // 2] - 0.5)
    vv = v - np.interp(u, np.linspace(-1, 1, N), wob * 2)
    L = [0.75, 0.9, 0.85, 0.7][vi]
    taper = np.clip(1 - (np.abs(u) / L) ** 3, 0, 1)
    w = [0.09, 0.055, 0.075, 0.1][vi] * taper * (0.8 + 0.4 * n)
    if vi == 2:                                   # strafing run: a line of burns
        pulse = 0.5 + 0.5 * np.cos(u * 16 + seed)
        taper = taper * (0.15 + 0.85 * pulse ** 1.5)
        w = w * (0.35 + 0.65 * pulse)

    trench = 1 - ss(0.6, 1.0, np.abs(vv) / (w + 1e-4))
    melt = 1 - ss(1.0, 2.6, np.abs(vv) / (w + 1e-4))
    heat = 1 - ss(1.4, 3.6, np.abs(vv) / (w + 1e-4))
    alpha = np.clip(np.maximum(heat * taper * (0.55 + 0.3 * nf), trench), 0, 1)
    # temper colours from cool to hot: straw -> bronze -> purple -> blue
    t = np.clip(np.abs(vv) / (w * 3.6 + 1e-4), 0, 1)
    temper = np.stack([np.interp(t, [0, .25, .45, .7, 1], c) for c in
                       ([0.10, 0.30, 0.38, 0.30, 0.55], [0.06, 0.20, 0.16, 0.36, 0.52], [0.05, 0.30, 0.10, 0.10, 0.48])], -1)
    col = temper
    col = mix(col, np.array([0.30, 0.29, 0.28]), melt * (1 - trench) * (0.5 + 0.5 * nf))   # resolidified slag rim
    col = mix(col, mix(np.array([0.02, 0.017, 0.015]), np.array([0.12, 0.1, 0.09]), ss(0.6, 0.9, nf)), trench)
    drips = ss(0.75, 0.9, fbm(seed + 11, 3, 24)) * melt * (1 - trench)
    col = mix(col, np.array([0.5, 0.48, 0.45]), drips * 0.7)
    glow = np.clip(trench * (0.7 + 0.3 * nf) + melt * 0.35, 0, 1) * taper
    return col, alpha, glow

def heavy(seed, vi=0):
    r = np.random.default_rng(seed); n = fbm(seed, 5, 3); nf = fbm(seed + 5, 5, 14); speck = fbm(seed + 41, 2, 56)
    outR = 0.78 + 0.12 * ang_noise(seed + 1, 7)
    region = 1 - ss(0.6, 1.0, R / outR + 0.3 * (n - 0.5))
    # buckled plating: voronoi cells, each tilted so it catches the light differently
    pts = r.uniform(-0.8, 0.8, (11, 2))
    d = np.stack([np.hypot(xx - p[0], yy - p[1]) for p in pts], -1)
    ds = np.sort(d, -1); idx = np.argmin(d, -1)
    gap = ds[..., 1] - ds[..., 0]
    tiltx = r.uniform(-1, 1, len(pts))[idx]; tilty = r.uniform(-1, 1, len(pts))[idx]
    bulge = 1 - ss(0.0, 0.25, gap)                   # plates bend up toward the seams
    shade = 0.62 + 0.25 * (tiltx * -0.7 + tilty * -0.7) * (0.4 + bulge) + 0.15 * (nf - 0.5)
    plate = METAL[None, None, :] * np.clip(shade, 0.15, 1.3)[..., None]
    seam = 1 - ss(0.0, 0.022, gap)
    hl = (1 - ss(0.02, 0.05, gap)) * ss(0.0, 0.02, gap) * 0.8
    burnt = ss(0.25, 0.75, nf * 0.6 + (1 - R / outR) * 0.6)
    col = mix(plate, CHAR, burnt * 0.6)
    col = mix(col, RAW, hl * (1 - burnt))
    torn = seam * (nf > 0.45)
    col = mix(col, np.array([0.012, 0.01, 0.008]), torn)
    # soot streaks blown one way, with gaps
    sang = r.uniform(0, 2 * np.pi); su, sv = rot(sang)
    st = aniso(seed + 9, 3, 22)
    st = np.stack([np.interp(su[i], np.linspace(-1, 1, N), st[i % N]) for i in range(N)]) if False else st
    su2 = su; svn = sv
    streak = ss(0.55, 0.85, aniso(seed + 9, 2, 28)[(np.clip((svn + 1) / 2, 0, 1) * (N - 1)).astype(int), (np.clip((su2 + 1) / 2, 0, 1) * (N - 1)).astype(int)])
    streak = streak * ss(-0.1, 0.5, su) * (1 - ss(0.3, 0.8, np.abs(sv))) * (1 - ss(0.55, 0.85, R))
    holes = np.zeros((N, N))
    for k in range(r.integers(2, 5)):
        c = r.uniform(-0.4, 0.4, 2); rr = r.uniform(0.04, 0.085)
        hx, hy = xx - c[0], yy - c[1]; ha = np.arctan2(hy, hx)
        r2 = np.random.default_rng(seed + 90 + k).random(9)
        t9 = (ha + np.pi) / (2 * np.pi) * 9; i9 = np.floor(t9).astype(int) % 9; f9 = t9 - np.floor(t9)
        jag = r2[i9] * (1 - f9) + r2[(i9 + 1) % 9] * f9
        rr = rr * (0.55 + 0.9 * jag ** 2)
        holes = np.maximum(holes, 1 - ss(rr * 0.85, rr, np.hypot(hx, hy)))
    col = mix(col, np.array([0.012, 0.01, 0.008]), holes)
    a_reg = region * (0.6 + 0.4 * ss(0.2, 0.7, speck + region * 0.5))
    alpha = np.clip(np.maximum(np.maximum(a_reg, streak * 0.7), holes), 0, 1)
    col = mix(col, SOOT, streak * (1 - region) * 0.95 + streak * region * 0.4)
    glow = np.clip(torn * ss(0.5, 0.75, fbm(seed + 17, 3, 8)) * 0.9 + holes * 0.6, 0, 1)
    return col, alpha, glow

rows = [gun, crater, gouge, heavy]
rgba = np.zeros((4 * N, 4 * N, 4)); gl = np.zeros((4 * N, 4 * N))
edge = 1 - ss(0.82, 0.98, np.maximum(np.abs(xx), np.abs(yy)))   # keep cells clean at borders
for ri, f in enumerate(rows):
    for vi in range(4):
        c, a, g = f(1000 * ri + 37 * vi + 5, vi)
        a = a * edge; g = g * a
        sl = (slice(ri * N, ri * N + N), slice(vi * N, vi * N + N))
        rgba[sl + (slice(0, 3),)] = np.clip(c, 0, 1); rgba[sl + (3,)] = a; gl[sl] = g
Image.fromarray((rgba * 255 + .5).astype(np.uint8), 'RGBA').save('damage_decals.png')
Image.fromarray((gl * 255 + .5).astype(np.uint8), 'L').save('damage_glow.png')
print('ok')
