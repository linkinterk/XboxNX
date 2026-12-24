#!/usr/bin/env python3
"""source/vk/shaders/xnx_vsh.vert a source/vk/vsh_spv_tpl.h (v0.21.0).
Uso: gen_vsh_spv.py  (hace falta glslangValidator)
Parte el SPIR-V donde vsh_spv.c pone lo suyo: las constantes, antes de la
primera función; las instrucciones, al principio de prog()."""
import os
import struct
import subprocess
import tempfile

base = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "source", "vk")
with tempfile.TemporaryDirectory() as t:
    out = os.path.join(t, "a.spv")
    subprocess.run(["glslangValidator", "-V", "--keep-uncalled", "--target-env", "vulkan1.1", "-S", "vert", "-o", out,
                    os.path.join(base, "shaders", "xnx_vsh.vert")], check=True)
    w = list(struct.unpack("<%dI" % (os.path.getsize(out) // 4), open(out, "rb").read()))
ins, i = [], 5
while i < len(w):
    n = w[i] >> 16
    ins.append((w[i] & 0xFFFF, w[i:i + n]))
    i += n
name = {}
for op, x in ins:
    if op == 5:
        name[struct.pack("<%dI" % (len(x) - 2), *x[2:]).split(b"\0")[0].decode().split("(")[0]] = x[1]
ty = {}
for op, x in ins:
    if op == 22: ty["float"] = x[1]
    if op == 21: ty["int" if x[3] else "uint"] = x[1]
for op, x in ins:
    if op == 23 and x[2] == ty["float"] and x[3] == 4: ty["v4"] = x[1]
for op, x in ins:
    if op == 32 and x[2] == 6 and x[3] == ty["v4"]: ty["ptr"] = x[1]    # Private
fns = "in c crel mul add mad dp3 dph dp4 dst min max slt sge arl rcp rcc rsq exp log lit".split()
for op, x in ins:       # los operandos llegan por valor, no por puntero
    if op == 33 and any(o == 54 and y[4] == x[1] and y[2] in [name["f_" + f] for f in fns] for o, y in ins):
        assert all(p in (ty["v4"], ty["uint"], ty["int"]) for p in x[3:]), x
part, cur, infn = [w[:5]], 0, None
part += [[], []]
for op, x in ins:
    if op in (3, 4, 5, 6, 7, 8):    # nombres y fuente
        continue
    if op == 54 and cur == 0:
        cur = 1
    if op == 54:
        infn = x[2]
    part[cur].extend(x)
    if op == 248 and infn == name["prog"]:
        assert cur == 1
        cur = 2
with open(os.path.join(base, "vsh_spv_tpl.h"), "w") as f:
    f.write("/* generado por tools/gen_vsh_spv.py desde shaders/xnx_vsh.vert */\n")
    for k, v in zip(("HEAD", "FN", "TAIL"), part):
        f.write("static const uint32_t k_tpl_%s[] = {\n" % k.lower())
        for j in range(0, len(v), 12):
            f.write("    " + " ".join("0x%X," % q for q in v[j:j + 12]) + "\n")
        f.write("};\n")
    for k in ("float", "uint", "int", "v4", "ptr"):
        f.write("#define T_%s %d\n" % (k.upper(), ty[k]))
    for k in ("R", "O", "A0"):
        f.write("#define V_%s %d\n" % (k, name[k]))
    for k in fns:
        f.write("#define F_%s %d\n" % (k.upper(), name["f_" + k]))
print("partes:", [len(p) for p in part], "ids:", w[3])
