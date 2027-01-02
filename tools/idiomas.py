#!/usr/bin/env python3
"""idiomas/textos.txt -> source/idioma_textos.h. Revisa que los %... sean los mismos."""
import os
import re
import sys

raiz = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
ESPEC = re.compile(r"%%|%[-+#0]*\d*(?:\.\d+)?(?:hh|h|ll|l|z|j)?[a-zA-Z]")
filas, mal, vistos = [], 0, set()
for n, l in enumerate(open(os.path.join(raiz, "idiomas", "textos.txt"), encoding="utf-8"), 1):
    l = l.rstrip("\n")
    if not l or l.startswith("#"):
        continue
    p = l.split("|")
    if len(p) < 2 or len(p) > 6 or p[0] in vistos:
        print(f"textos.txt:{n}: repetido, o le sobran o faltan partes"); mal += 1
        continue
    vistos.add(p[0])
    for t in p[1:]:
        if t and ESPEC.findall(t) != ESPEC.findall(p[0]):
            print(f"textos.txt:{n}: los % no son los mismos: {t}"); mal += 1
    filas.append(p + [""] * (6 - len(p)))
if mal:
    sys.exit(1)
with open(os.path.join(raiz, "source", "idioma_textos.h"), "w", encoding="utf-8") as f:
    f.write("/* De idiomas/textos.txt, con tools/idiomas.py: no se edita a mano. */\n")
    f.write("static const char *const k_textos[][6] = {\n")
    for p in filas:
        f.write("    {" + ", ".join(f'"{t}"' if t else "0" for t in p) + "},\n")
    f.write("};\n")
print(len(filas), "textos")
