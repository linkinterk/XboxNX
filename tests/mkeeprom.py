#!/usr/bin/env python3
"""Una EEPROM de Xbox INVENTADA, cifrada como la de una consola 1.1 a 1.4.
Uso: mkeeprom.py salida.bin. SHA-1 y RC4 propios: así la prueba no usa el
mismo código que comprueba (source/xc_crypto.c)."""
import struct
import sys

ST = ((0x39B06E79, 0xC9BD25E8, 0xDBC6B498, 0x40B4389D, 0x86BBD7ED),
      (0x9B49BED3, 0x84B430FC, 0x6B8749CD, 0xEBFE5FE5, 0xD96E7393))
M = 0xFFFFFFFF


def rol(v, n):
    return ((v << n) | (v >> (32 - n))) & M


def sha1(state, data, before=64):
    msg = data + b"\x80"
    msg += b"\0" * ((56 - len(msg)) % 64) + struct.pack(">Q", (len(data) + before) * 8)
    h = list(state)
    for o in range(0, len(msg), 64):
        w = list(struct.unpack(">16I", msg[o:o + 64]))
        for i in range(16, 80):
            w.append(rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1))
        a, b, c, d, e = h
        for i in range(80):
            if i < 20:
                f, k = (b & c) | (~b & d), 0x5A827999
            elif i < 40:
                f, k = b ^ c ^ d, 0x6ED9EBA1
            elif i < 60:
                f, k = (b & c) | (b & d) | (c & d), 0x8F1BBCDC
            else:
                f, k = b ^ c ^ d, 0xCA62C1D6
            a, b, c, d, e = (rol(a, 5) + (f & M) + e + k + w[i]) & M, a, rol(b, 30), c, d
        h = [(x + y) & M for x, y in zip(h, (a, b, c, d, e))]
    return struct.pack(">5I", *h)


def hmac(data):
    return sha1(ST[1], sha1(ST[0], data))


def rc4(key, data):
    s, j = list(range(256)), 0
    for i in range(256):
        j = (j + s[i] + key[i % len(key)]) & 255
        s[i], s[j] = s[j], s[i]
    out, i, j = bytearray(), 0, 0
    for b in data:
        i = (i + 1) & 255
        j = (j + s[i]) & 255
        s[i], s[j] = s[j], s[i]
        out.append(b ^ s[(s[i] + s[j]) & 255])
    return bytes(out)


def suma(d):
    t = sum(struct.unpack("<%dI" % (len(d) // 4), d))
    return struct.pack("<I", ~((t >> 32) + (t & M)) & M)


sec = bytes(range(8)) + bytes(0xA0 + i for i in range(16)) + struct.pack("<I", 1)
hsh = hmac(sec)
fab = b"123456789012" + bytes((0, 0x50, 0xF2, 1, 2, 3)) + b"\0\0" + bytes(16) + struct.pack("<I", 0x00400100) + b"\0" * 4
usr = bytearray(0x5C)
usr[0x2C] = 1
e = hsh + rc4(hmac(hsh), sec) + suma(fab) + fab + suma(bytes(usr)) + bytes(usr)
open(sys.argv[1], "wb").write(e + b"\0" * (256 - len(e)))
