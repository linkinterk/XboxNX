#!/usr/bin/env python3
"""XboxNX: las variantes propias de xbox.frag (VOL: texturas con volumen;
EYE: DOT_RFLCT_SPEC_CONST; las dos, con componentes con signo) a
source/vk/xbox_frag_{vol,vol_sbump,eye}_spv.h, zeta.frag a zeta_frag_spv.h y present_hd.frag a present_hd_frag_spv.h. Uso: gen_frag_spv.py (hacen falta glslangValidator y spirv-opt)"""
import os, subprocess, tempfile
d = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "source", "vk")
for name, src, defs in (("xbox_frag_vol", "xbox.frag", ["-DVOL"]), ("xbox_frag_eye", "xbox.frag", ["-DEYE"]),
                        ("xbox_frag_vol_sbump", "xbox.frag", ["-DVOL", "-DSBUMP"]), ("zeta_frag", "zeta.frag", []),
                        ("present_hd_frag", "present_hd.frag", [])):
    with tempfile.TemporaryDirectory() as t:
        out = os.path.join(t, "o.spv")
        subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.3", "-S", "frag", *defs, "-o", out,
                        os.path.join(d, "shaders", src)], check=True)
        subprocess.run(["spirv-opt", "--target-env=vulkan1.3", "-O", out, "-o", out], check=True) # como glslc -O
        b = open(out, "rb").read()
    with open(os.path.join(d, name + "_spv.h"), "w") as f:
        f.write("/* de tools/gen_frag_spv.py */\nstatic const unsigned char %s_spv[] __attribute__((aligned(4))) = {%s};\n"
                "static const unsigned long %s_spv_len = %d;\n" % (name, ",".join(map(str, b)), name, len(b)))
    print(name, len(b))
