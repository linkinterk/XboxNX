#!/usr/bin/env python3
"""mkxtf.py FUENTE.ttf salida.inc: la fuente de reserva de XboxNX, en malla.

Los programas del menú del Xbox (y el update.xbe de los juegos con Xbox Live)
sacan sus letras de archivos .xtf del disco duro: contornos ya partidos en
triángulos (formato: xboxdevwiki.net/Xtf). Quien no tiene ese menú instalado
usa esta, hecha de una fuente libre. Salida: un arreglo de C.
Necesita fonttools, numpy y mapbox_earcut.
"""
import struct
import sys

import mapbox_earcut as earcut
import numpy as np
from fontTools.pens.basePen import BasePen
from fontTools.ttLib import TTFont

RANGES = [(0x20, 0x5F), (0xA0, 0xE0), (0x2013, 0x14), (0x20AC, 1), (0x2122, 1)]
STEPS = 4  # trozos por curva


class Flat(BasePen):
    def __init__(self, gs):
        super().__init__(gs)
        self.c = []

    def _moveTo(self, p):
        self.c.append([p])

    def _lineTo(self, p):
        self.c[-1].append(p)

    def _qCurveToOne(self, a, b):
        p = self.c[-1][-1]
        for i in range(1, STEPS + 1):
            t = i / STEPS
            u = 1 - t
            self.c[-1].append((u * u * p[0] + 2 * u * t * a[0] + t * t * b[0], u * u * p[1] + 2 * u * t * a[1] + t * t * b[1]))

    def _closePath(self):
        pass


def area(c):
    return sum(c[i][0] * c[(i + 1) % len(c)][1] - c[(i + 1) % len(c)][0] * c[i][1] for i in range(len(c))) / 2


def inside(p, c):
    r = False
    for i in range(len(c)):
        a, b = c[i], c[i - 1]
        if (a[1] > p[1]) != (b[1] > p[1]) and p[0] < (b[0] - a[0]) * (p[1] - a[1]) / (b[1] - a[1]) + a[0]:
            r = not r
    return r


def mesh(cs):
    """Contornos -> (vértices, triángulos antihorarios). TrueType: por fuera horario, los huecos al revés."""
    cs = [[p for i, p in enumerate(c) if p != c[i - 1]] for c in cs]
    cs = [c for c in cs if len(c) >= 3 and abs(area(c)) > 1]
    outer = [c for c in cs if area(c) < 0]
    holes = [c for c in cs if area(c) > 0]
    vs, ts = [], []
    for o in outer:
        mine = [h for h in holes if inside(h[0], o) and not any(p is not o and inside(p[0], o) and inside(h[0], p) for p in outer)]
        rings = [o] + mine
        pts = np.array([p for r in rings for p in r], dtype=np.float32)
        ends = np.cumsum([len(r) for r in rings]).astype(np.uint32)
        idx = earcut.triangulate_float32(pts, ends)
        for a, b, c in np.array(idx).reshape(-1, 3):
            A, B, C = pts[a], pts[b], pts[c]
            if (B[0] - A[0]) * (C[1] - A[1]) - (C[0] - A[0]) * (B[1] - A[1]) < 0:
                b, c = c, b
            ts += [int(x) + len(vs) for x in (a, b, c)]
        vs += [tuple(map(float, p)) for p in pts]
    return vs, ts


def main():
    f = TTFont(sys.argv[1])
    em, cmap, gs = f["head"].unitsPerEm, f.getBestCmap(), f.getGlyphSet()
    metrics, data, off = b"", b"", []
    for lo, n in RANGES:
        for ch in range(lo, lo + n):
            g = cmap.get(ch, cmap[0x20])
            pen = Flat(gs)
            gs[g].draw(pen)
            vs, ts = mesh(pen.c)
            xs, ys = [v[0] for v in vs] or [0], [v[1] for v in vs] or [0]
            metrics += struct.pack("<6fI", (max(xs) - min(xs)) / em, (max(ys) - min(ys)) / em, min(xs) / em, max(ys) / em,
                                   gs[g].width / em, 0.0, len(data))
            ts += [ts[i + k] for i in range(0, len(ts), 3) for k in (0, 2, 1)]  # las dos caras
            data += struct.pack("<HH", len(ts), len(vs)) + struct.pack("<%dH" % len(ts), *ts)
            data += b"".join(struct.pack("<2f", x / em, y / em) for x, y in vs)
    n = sum(r[1] for r in RANGES)
    gset = struct.pack("<4I", 16 + 4 * len(RANGES), 0, n, len(RANGES)) + b"".join(struct.pack("<2H", *r) for r in RANGES)
    with open(sys.argv[2], "w") as o:
        o.write("/* Hecho con tools/mkxtf.py desde Liberation Sans (SIL OFL 1.1, docs/OFL-Liberation.txt). No editar. */\n")
        for nm, b in (("gset", gset), ("met", metrics), ("dat", data)):
            o.write("static const uint8_t k_xtf_%s[%d] = {\n" % (nm, len(b)))
            for i in range(0, len(b), 32):
                o.write(",".join(str(x) for x in b[i:i + 32]) + ",\n")
            o.write("};\n")
    print(n, "letras,", len(metrics), "de medidas,", len(data), "de dibujos")


main()
