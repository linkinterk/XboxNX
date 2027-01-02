"""XboxNX: PNG de ejemplo para hd_test, hechos con otro programa (Pillow). Uso: hd_test.py carpeta"""
import os, random, sys
from PIL import Image
d = sys.argv[1]
os.makedirs(d, exist_ok=True)
random.seed(5)
im = Image.new("RGBA", (97, 61))
im.putdata([((x * 3 + y) & 255, (y * 5) & 255, (x ^ y) & 255, 255 if x % 7 else random.randrange(256)) for y in range(61) for x in range(97)])
for n, m in (("rgb", "RGB"), ("rgba", "RGBA"), ("gris", "L"), ("paleta", "P")):
    q = im.convert("RGB").quantize(64) if m == "P" else im.convert(m)
    q.save(os.path.join(d, "ej_%s.png" % n), optimize=True)
    with open(os.path.join(d, "ej_%s.bin" % n), "wb") as f:
        f.write(b"".join(bytes((b, g, r, a)) for r, g, b, a in q.convert("RGBA").getdata()))
