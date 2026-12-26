#!/usr/bin/env python3
"""v0.20.33: archivos INVENTADOS para probar web/insignia.html: una EEPROM, un
disco de Xbox con una cuenta (entero y como los de xemu, con qemu-img) y la
memoria de xemu con un kernel de mentira. Uso: insignia_datos.py carpeta"""
import pathlib, random, struct, subprocess, sys

d = pathlib.Path(sys.argv[1])
d.mkdir(parents=True, exist_ok=True)
r = random.Random(7)
subprocess.run([sys.executable, pathlib.Path(__file__).parent / "mkeeprom.py", d / "eeprom.bin"], check=True)
e = bytearray((d / "eeprom.bin").read_bytes())
e[0x20] ^= 1
(d / "eeprom_mala.bin").write_bytes(e)

# el disco: "BRFR" en el sector 3, y una cuenta en el 13
hd = bytearray(300 << 20)
hd[0x600:0x604] = b"BRFR"
hd[0x1000:0x1200] = r.randbytes(512)
hd[13 * 512:13 * 512 + 108] = r.randbytes(108)
hd[0x80000:0x90000] = r.randbytes(0x10000)
(d / "disco.img").write_bytes(hd)
(d / "cuenta.bin").write_bytes(hd[0x1000:0x3000])
hd[13 * 512:13 * 512 + 108] = bytes(108)
(d / "sin_cuenta.img").write_bytes(hd)
for n, o in (("disco", []), ("viejo", ["-o", "compat=0.10"]), ("comprimido", ["-c"]), ("chico", ["-o", "cluster_size=4096"]),
             ("chico_c", ["-c", "-o", "cluster_size=4096"]), ("zstd", ["-c", "-o", "compression_type=zstd"])):
    subprocess.run(["qemu-img", "convert", "-O", "qcow2", *o, d / "disco.img", d / (n + ".qcow2")], check=n != "zstd")
subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "qcow2", "-b", "disco.qcow2", d / "encima.qcow2"], check=True)

# la memoria: el kernel en 0x10000, con su tabla de exportaciones, y la cabecera de un juego
ram = bytearray(64 << 20)
k, pe, ex, tabla = 0x10000, 0xE0, 0x3000, 0x3100
ram[k:k + 2] = b"MZ"
struct.pack_into("<I", ram, k + 0x3C, pe)
ram[k + pe:k + pe + 4] = b"PE\0\0"
struct.pack_into("<I", ram, k + pe + 24 + 96, ex)
struct.pack_into("<III", ram, k + ex + 16, 1, 378, 378)  # base, funciones, nombres
struct.pack_into("<I", ram, k + ex + 28, tabla)
clave = {353: r.randbytes(16), 325: r.randbytes(16), 354: r.randbytes(256)}
at = 0x24000
for o, b in clave.items():
    struct.pack_into("<I", ram, k + tabla + 4 * (o - 1), at)
    ram[k + at:k + at + len(b)] = b
    at += 0x200
(d / "claves.bin").write_bytes(clave[353] + clave[325] + clave[354])


def juego(p, titulo, nombre):
    ram[p:p + 4] = b"XBEH"
    struct.pack_into("<I", ram, p + 0x104, 0x10000)
    struct.pack_into("<I", ram, p + 0x118, 0x10178)
    struct.pack_into("<I", ram, p + 0x178 + 8, titulo)
    n = nombre.encode("utf-16-le")
    ram[p + 0x178 + 12:p + 0x178 + 12 + len(n)] = n


juego(0x1234000, 0x4D530064, "Halo 2")
juego(0x3A00000, 0xFFFE0000, "Xbox Dashboard")
(d / "halo2.ram").write_bytes(ram)
ram[k + 0x24200:k + 0x24210] = bytes(16)
(d / "sin_juego.ram").write_bytes(ram)
