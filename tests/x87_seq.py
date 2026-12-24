#!/usr/bin/env python3
"""v0.22.14: el x87 en registros del JIT contra el intérprete: secuencias
largas de x87 (con mov, comparaciones, saltos y SSE en medio), con todos los
modos del cw y valores difíciles (ceros, infinitos, NaN, muy chicos y muy
grandes). Uso: x87_seq.py ruta/al/cpu_diff [casos] [semilla]"""
import os
import random
import struct
import subprocess
import sys

exe = sys.argv[1]
cases = int(sys.argv[2]) if len(sys.argv) > 2 else 3000
rnd = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 1)

HARD = [0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0xFFA00001, 1,
        0x00800000, 0x007FFFFF, 0x01000000, 0x7F7FFFFF, 0x7E800000, 0x3F000000, 0x4F000000, 0xCF000000, 0x4B800001]


def f32():
    if rnd.random() < hard:
        return rnd.choice(HARD)
    return struct.unpack("<I", struct.pack("<f", rnd.choice([1, -1]) * rnd.random() * 10 ** rnd.randrange(-3, 5)))[0]


def m(op, reg):  # [esi + d], [ebx + d] o [esp - 16 + d]
    d = 4 * rnd.randrange(30)
    k = rnd.randrange(10)
    if k < 5:
        return bytes([op, 0x46 | reg << 3, d])
    if k < 8:
        return bytes([op, 0x43 | reg << 3, (d - 0x40) & 0xFF])
    return bytes([op, 0x44 | reg << 3, 0x24, 0xF0 + 4 * rnd.randrange(3)])


depth = 0


def x87():
    global depth
    r = rnd.random()
    if depth < 1 or (r < 0.3 and depth < 7):
        depth += 1
        k = rnd.randrange(12)
        if k < 6:
            return m(0xD9, 0)
        if k == 6:
            return m(0xDD, 0)
        if k == 7:
            return rnd.choice([m(0xDB, 0), m(0xDF, 0), m(0xDF, 5)])
        if k == 8:
            return bytes([0xD9, rnd.choice([0xE8, 0xEB, 0xEE, 0xEE, 0xE8, 0xED])])
        if depth > 1:
            return bytes([0xD9, 0xC0 | rnd.randrange(depth - 1)])
        return m(0xD9, 0)
    st = rnd.randrange(depth)
    if r < 0.5:
        return bytes([rnd.choice([0xD8, 0xDC]), 0xC0 | rnd.choice([0, 1, 1, 4, 5, 6, 7]) << 3 | st])
    if r < 0.6:
        return m(rnd.choice([0xD8, 0xD8, 0xDC]), rnd.choice([0, 1, 1, 4, 5, 6, 7]))
    if r < 0.68 and depth > 1:
        depth -= 1
        return bytes([0xDE, 0xC0 | rnd.choice([0, 1, 4, 5, 6, 7]) << 3 | rnd.randrange(1, depth + 1)])
    if r < 0.74:
        return bytes([0xD9, 0xC8 | st])
    if r < 0.77:
        return bytes([0xD9, rnd.choice([0xE0, 0xE1, 0xFA, 0xFC, 0xE4, 0xD0, 0xE5])])
    if r < 0.79:
        return bytes([0xD9, rnd.choice([0xFE, 0xFF])])
    if r < 0.81:
        return bytes([0xDF, 0xE0])
    if r < 0.84:  # fcom / fucom / fcomi y a veces un salto
        code = bytes([rnd.choice([0xD8, 0xDB, 0xDB, 0xDD]), 0]) if False else rnd.choice(
            [bytes([0xD8, 0xD0 | st]), bytes([0xDB, 0xE8 | st]), bytes([0xDB, 0xF0 | st]), bytes([0xDD, 0xE0 | st])])
        if code[0] == 0xDB and rnd.random() < 0.8:
            code += bytes([0x70 | rnd.choice([2, 3, 4, 5, 6, 7, 10, 11]), 0x01, 0x42])
        return code
    if r < 0.87:
        depth -= 1
        code = rnd.choice([bytes([0xDF, 0xE8 | st]), bytes([0xD8, 0xD8 | st]), bytes([0xDD, 0xE8 | st])])
        if code[0] == 0xDF and rnd.random() < 0.8:
            code += bytes([0x70 | rnd.choice([2, 3, 4, 5, 6, 7]), 0x01, 0x42])
        return code
    if r < 0.89:
        return m(rnd.choice([0xD9, 0xDD, 0xDB, 0xDF]), 2)
    depth -= 1
    k = rnd.randrange(10)
    if k < 4:
        return m(0xD9, 3)
    if k == 4:
        return m(0xDD, 3)
    if k == 5:
        return m(0xDB, 3)
    if k == 6:
        return m(0xDF, rnd.choice([3, 7]))
    return bytes([0xDD, 0xD8 | st])


def sse():
    a, b, d = rnd.randrange(8), rnd.randrange(8), 4 * rnd.randrange(28)
    k = rnd.randrange(14)
    if k < 3:  # shufps
        c = a if rnd.random() < 0.6 else b
        return bytes([0x0F, 0xC6, 0xC0 | a << 3 | c, rnd.getrandbits(8)])
    if k == 3:
        return bytes([0x0F, 0x28, 0xC0 | a << 3 | b])
    if k == 4:
        return bytes([0xF3, 0x0F, rnd.choice([0x10, 0x11]), 0xC0 | a << 3 | b])
    if k == 5:
        return bytes([0x0F, rnd.choice([0x58, 0x59, 0x5C, 0x5D, 0x5F, 0x54, 0x55, 0x56, 0x57, 0x14, 0x15]), 0xC0 | a << 3 | b])
    if k == 6:
        return bytes([0x0F, rnd.choice([0x12, 0x16]), 0xC0 | a << 3 | b])
    if k == 7:
        return bytes([0x0F, rnd.choice([0x12, 0x13, 0x16, 0x17]), 0x46 | a << 3, d])
    if k == 8:
        return bytes([0x0F, rnd.choice([0x10, 0x11]), 0x46 | a << 3, d])
    if k == 9:
        return bytes([0xF3, 0x0F, rnd.choice([0x58, 0x59, 0x5C, 0x5E, 0x5D, 0x5F, 0x51, 0x53, 0x52]), 0x46 | a << 3, d])
    if k == 10:
        return bytes([0xF3, 0x0F, 0x2C, 0xC0 | rnd.randrange(3) << 3 | b])
    if k == 11:
        return bytes([0xF3, 0x0F, 0x2A, 0xC0 | a << 3 | rnd.randrange(3)])
    if k == 12 and rnd.random() < 0.5:  # comiss; lahf; test ah, imm; jp / jnp
        c = rnd.choice([bytes([0x0F, 0x2E, 0xC0 | a << 3 | b]), bytes([0x0F, 0x2F, 0x46 | a << 3, d])])
        c += b"\x9f" + bytes([0xF6, 0xC4, rnd.choice([0x44, 0x41, 5, 1, 0x40, 0x45, 0xD5, 0x81]),
                              rnd.choice([0x7A, 0x7B, 0x74, 0x75]), 1, 0x42])
        return c + (bytes([0x31, 0xC0]) if rnd.random() < 0.6 else b"")
    if k == 13 and rnd.random() < 0.4:
        return bytes([0xF6, 0x46, d + rnd.randrange(4), rnd.getrandbits(8), rnd.choice([0x7A, 0x7B]), 1, 0x42, 0x31, 0xC0])
    if k == 12:
        return bytes([0x0F, 0x2F, 0xC0 | a << 3 | b, 0x70 | rnd.choice([2, 3, 4, 5, 6, 7, 10, 11]), 1, 0x42])
    # push esi/edi/ecx; lea edi, [esi + d]; mov ecx, n; rep movs / stos; pop
    n = rnd.choice([0, 1, 3, 4, 5, 9, 17])
    if rnd.random() < 0.5:
        body = bytes([0x8D, 0x7E, rnd.choice([4, 8, 12, 16, 20, 64]), 0xB9, n, 0, 0, 0, 0xF3, rnd.choice([0xA5, 0xA4, 0xAB, 0xAA])])
    else:
        body = bytes([0x89, 0xF7, 0x83, 0xC6, 4 * rnd.randrange(12), 0xB9, n, 0, 0, 0, 0xF3, rnd.choice([0xA5, 0xA4])])
    return b"\x56\x57\x51" + body + b"\x59\x5f\x5e"


def other():
    if rnd.random() < 0.5:
        return sse()
    k = rnd.randrange(9)
    if k == 0:
        return bytes([0x8B, 0x46 | rnd.randrange(3) << 3, 4 * rnd.randrange(30)])
    if k == 1:
        return bytes([0x89, 0x46 | rnd.randrange(3) << 3, 4 * rnd.randrange(30)])
    if k == 2:
        return bytes([0x83, 0x7E, 4 * rnd.randrange(30), 0]) + bytes([0x74 | rnd.randrange(2), 1, 0x42])
    if k == 3:
        return bytes([0xF3, 0x0F, 0x10, 0x46 | rnd.randrange(8) << 3, 4 * rnd.randrange(30)])
    if k == 4:
        return bytes([0xF3, 0x0F, 0x58, 0xC0 | rnd.randrange(64)])
    if k == 5:
        return bytes([0x01, 0xC0 | rnd.randrange(3) << 3 | rnd.randrange(3)])
    if k == 6:
        return bytes([0xF3, 0x0F, 0x11, 0x46 | rnd.randrange(8) << 3, 4 * rnd.randrange(30)])
    if k == 7 and rnd.random() < 0.3:
        return bytes([0xD9, 0x6D, 0x02])  # fldcw [ebp + 2]
    return bytes([0x42])


env_b = dict(os.environ, CPU_BLOQUES="1", CPU_BLOQUES_N="100000", CPU_DIFF_XMM="1")
env_i = {k: v for k, v in os.environ.items() if not k.startswith("CPU_BLOQUES")}
env_i["CPU_DIFF_XMM"] = "1"
pb = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env_b)
pi = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env_i)
fails = 0
for _ in range(cases):
    hard = rnd.choice([0, 0.05, 0.3])
    code = b"\xdb\xe3\xd9\x6d\x00"  # fninit; fldcw [ebp]
    depth = 0
    for _ in range(rnd.choice([0, 0, 1, 2])):
        code += b"\xd9\x06"
        depth += 1
    code += b"\xeb\x00"
    while len(code) < 170:
        code += x87() if rnd.random() < 0.75 else other()
    while depth:
        code += bytes([0xDD, 0x5E, 8 * rnd.randrange(15)])  # fstp m64
        depth -= 1
    code += b"\xf4"
    regs = [rnd.getrandbits(32) for _ in range(8)]
    regs[3], regs[4], regs[5], regs[6], regs[7] = 0x100040, 0x200000, 0x1000FC, 0x100000, 0x100080
    mem = b"".join(struct.pack("<I", f32()) for _ in range(63))
    mem += struct.pack("<HH", *[rnd.choice([0x7F, 0x7F, 0x7F, 0x27F, 0x37F, 0xC7F, 0x47F, 0x87F]) for _ in range(2)])
    mem = mem[:256]
    line = "%s %s %x %s %s m\n" % (code.hex(), " ".join("%x" % r for r in regs), 2, mem.hex(), "00" * 32)
    outs = []
    for p in (pb, pi):
        p.stdin.write(line)
        p.stdin.flush()
        outs.append(p.stdout.readline().split())
    if outs[0] != outs[1]:
        fails += 1
        if fails <= 20:
            print("FALLO %s\n  bloques   %s\n  intérprete %s" % (code.hex(), " ".join(outs[0]), " ".join(outs[1])))
print("x87 %d, distintas %d" % (cases, fails))
sys.exit(1 if fails else 0)
