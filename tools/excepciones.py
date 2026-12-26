#!/usr/bin/env python3
"""tools/excepciones.s -> source/excepciones.h, y el de la prueba (necesita as y objcopy de x86)"""
import pathlib, subprocess, tempfile
raiz = pathlib.Path(__file__).resolve().parent.parent


def pasa(s, h, nombre, entradas):
    with tempfile.TemporaryDirectory() as t:
        subprocess.run(["as", "--32", "-o", t + "/e.o", str(raiz / s)], check=True)
        subprocess.run(["objcopy", "-O", "binary", "-j", ".text", t + "/e.o", t + "/e.bin"], check=True)
        b = pathlib.Path(t, "e.bin").read_bytes()
        r = subprocess.run(["nm", t + "/e.o"], check=True, capture_output=True, text=True).stdout
    nm = {l.split()[2]: int(l.split()[0], 16) for l in r.splitlines()}
    o = "/* De %s, con tools/excepciones.py: no se edita a mano. */\n" % s
    for define, etiqueta, que in entradas:
        o += "#define %s 0x%Xu /* %s */\n" % (define, nm[etiqueta], que)
    o += "#ifndef EXC_SOLO_ENTRADAS\n" if entradas else ""
    o += "static const uint8_t %s[] = {\n" % nombre
    for i in range(0, len(b), 16):
        o += "    " + " ".join("0x%02X," % x for x in b[i:i + 16]) + "\n"
    (raiz / h).write_text(o + "};\n" + ("#endif\n" if entradas else ""), "utf-8")
    print(h, len(b), "bytes")


pasa("tools/excepciones.s", "source/excepciones.h", "k_excepciones",
     [("EXC_LANZA", "lanza", "RtlRaiseException"), ("EXC_DESHACE", "deshace", "RtlUnwind")])
pasa("tests/excepciones_prueba.s", "tests/excepciones_prueba.h", "k_exc_prueba", [])
