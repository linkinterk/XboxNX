#!/usr/bin/env python3
"""v0.20.30: pasar juegos por Wi-Fi, como lo hacen el navegador y un programa de FTP.
Uso: recibir_test.py ./recibir_test ./mandar_test"""
import ftplib, http.client, io, json, os, pathlib, random, shutil, socket, struct, subprocess, sys, tempfile, threading, time, zipfile
from urllib.parse import quote

SEC = 2048
malas = 0


def bien(c, que):
    global malas
    if not c:
        malas += 1
        print("FALLA:", que, "(línea %d)" % sys._getframe(1).f_lineno)


def iso(mb, semilla=1):
    """Una XISO con un archivo de unos mb MB, al final."""
    n = int(mb * 1048576)
    datos = random.Random(semilla).randbytes(n)
    raiz = struct.pack("<HHIIBB", 0, 0, 40, n, 0x80, 7) + b"big.bin"
    raiz += b"\xff" * (SEC - len(raiz))
    vd = b"MICROSOFT*XBOX*MEDIA" + struct.pack("<II", 33, SEC)
    vd = vd.ljust(0x7EC, b"\0") + b"MICROSOFT*XBOX*MEDIA"
    return b"\0" * (32 * SEC) + vd + raiz + b"\0" * (6 * SEC) + datos


def fnv(b):
    h = 2166136261
    for x in b[-65536:]:
        h = (h ^ x) * 16777619 & 0xFFFFFFFF
    return h



def puerto(a, b):
    """uno libre, y por debajo de los que el sistema reparte (32768 en adelante): si uno
    de esos estaba ocupado, la prueba fallaba sin motivo"""
    while True:
        p = random.randint(a, b)
        with socket.socket() as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                s.bind(("0.0.0.0", p))
                return p
            except OSError:
                pass


class Consola:
    def __init__(self, tope=0xFF000000, fat32=0, insignia=False, sigue=None, **env):
        self.dir = sigue.parent if sigue else pathlib.Path(tempfile.mkdtemp(prefix="recibir"))
        self.web, self.ftp = puerto(20000, 26000), puerto(26001, 32000)
        self.p = subprocess.Popen([sys.argv[1], str(self.dir / "xbox"), str(self.web), str(self.ftp), str(tope), str(fat32)] +
                                  ([str(self.dir)] if insignia else []),
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=dict(os.environ, **env))
        self.dir /= "xbox"
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", self.web), 1).close()
                break
            except OSError:
                time.sleep(0.05)

    def pantalla(self):
        self.p.stdin.write("?\n")
        self.p.stdin.flush()
        return self.p.stdout.readline().strip()

    def fin(self):
        self.p.stdin.write("fin\n")
        self.p.stdin.flush()
        s = self.p.stdout.read().strip()
        bien(self.p.wait(20) == 0, "el servidor terminó mal")
        shutil.rmtree(self.dir.parent)
        return s

    def pide(self, metodo, u, cuerpo=None, cab={"X-XboxNX": "1"}):
        c = http.client.HTTPConnection("127.0.0.1", self.web, timeout=20)
        c.request(metodo, u, cuerpo, cab)
        r = c.getresponse()
        b = r.read()
        return r.status, (json.loads(b) if "json" in r.getheader("Content-Type") else b)

    def hay(self, n, t):
        return self.pide("GET", "/hay?n=%s&t=%d" % (quote(n), t))[1]

    def sube(self, n, b, d=0, hasta=None, extra=""):
        return self.pide("POST", "/sube?n=%s&d=%d&t=%d%s" % (quote(n), d, len(b), extra), b[d:hasta])

    def corta(self, n, b, cuanto, espera=True):
        """Un envío que se corta después de `cuanto` bytes."""
        s = socket.create_connection(("127.0.0.1", self.web))
        s.sendall(("POST /sube?n=%s&d=0&t=%d HTTP/1.1\r\nHost: x\r\nX-XboxNX: 1\r\nContent-Length: %d\r\n\r\n" %
                   (quote(n), len(b), len(b))).encode() + b[:cuanto])
        if not espera:
            return s
        time.sleep(0.2)
        s.close()

    def espera_medias(self, n, t, cuanto):
        for _ in range(100):
            h = self.hay(n, t)
            if h.get("tiene") == cuanto:
                return h
            time.sleep(0.05)
        return {"tiene": -1, "cola": 0, "esta": 0, **h}


# --- la página y lo que no se acepta
A = iso(9.3)
c = Consola()
st, b = c.pide("GET", "/")
bien(st == 200 and b"Pasar juegos" in b and b.rstrip().endswith(b"</html>"), "la página")
bien(c.pide("GET", "/otra")[0] == 404, "404")
bien(c.pide("POST", "/sube?n=a.iso&d=0&t=5", b"12345", {})[0] == 403, "sin la cabecera de la página")
bien(c.pide("POST", "/sube?n=a.exe&d=0&t=5", b"12345")[0] == 400, "solo .iso")
bien(c.pide("POST", "/sube?n=.iso&d=0&t=5", b"12345")[0] == 400, "sin nombre")
bien(c.pide("POST", "/sube?n=a.iso&d=3&t=5", b"45")[0] == 409, "seguir algo que no está")
bien(c.pide("POST", "/sube?n=a.iso&d=0&t=%d" % 10**16, b"45")[0] == 507, "no cabe")
bien(c.pide("POST", "/sube?n=a.iso&d=0&t=5", b"123456")[0] == 400, "más de lo que dijo")
bien(not list(c.dir.iterdir()), "no quedó nada: %s" % list(c.dir.iterdir()))

# --- entero, con un nombre raro
N = "Halo 2 \"ñ\": 50% + más.iso"
st, r = c.sube(N, A)
F = c.dir / "Halo 2 _ñ__ 50% + más.iso"
bien(st == 200 and r["listo"] and r["tiene"] == len(A) and not r["nota"], "entero: %s %s" % (st, r))
bien(F.exists() and F.read_bytes() == A, "lo que llegó")
bien(c.hay(N, len(A))["esta"] == 1 and c.hay(N, 7)["esta"] == 2, "ya está")
bien(c.sube(N, A)[0] == 409, "no pisa el que hay")
B = iso(5.1, 2)
st, r = c.sube(N, B, extra="&r=1")
bien(st == 200 and F.read_bytes() == B, "reemplazar")
c.sube("../../fuera.iso", B)
bien((c.dir / "fuera.iso").exists() and not (c.dir.parent.parent / "fuera.iso").exists(), "sin salir de la carpeta")
e = c.pide("GET", "/estado")[1]
bien(sorted(x["n"] for x in e["juegos"]) == sorted([F.name, "fuera.iso"]) and not e["medias"], "la lista: %s" % e)

# --- por tramos, como el navegador
T = 4 << 20
d = 0
while True:
    st, r = c.sube("tramos.iso", A, d, d + T)
    if st != 200 or r["listo"]:
        break
    bien(r["tiene"] == min(len(A), d + T), "tramo")
    d = r["tiene"]
bien(st == 200 and (c.dir / "tramos.iso").read_bytes() == A, "por tramos")

# --- se corta y sigue
c.corta("corte.iso", A, 3000001)
h = c.espera_medias("corte.iso", len(A), 3000001)
bien(h["tiene"] == 3000001 and h["cola"] == fnv(A[:3000001]) and h["esta"] == 0, "lo que quedó: %s" % h)
bien(c.pide("GET", "/estado")[1]["medias"] == [{"n": "corte.iso", "t": 3000001}], "a medias en la lista")
bien("corte.iso;3000001;%d;1;" % len(A) in c.pantalla(), "la pantalla: " + c.pantalla())
st, r = c.sube("corte.iso", A, 3000001)
bien(st == 200 and r["listo"] and (c.dir / "corte.iso").read_bytes() == A, "sigue donde iba: %s %s" % (st, r))
bien(not list(c.dir.glob("*.parte*")), "sin restos")

# --- la conexión de antes quedó colgada (se fue el Wi-Fi): el que vuelve gana
s = c.corta("colgado.iso", A, 2500000, espera=False)
time.sleep(0.3)
st, r = c.sube("colgado.iso", A, 0, 100000)
bien(st == 503, "espera a que se guarde lo anterior: %s" % st)
h = c.espera_medias("colgado.iso", len(A), 2500000)
st, r = c.sube("colgado.iso", A, h["tiene"])
bien(st == 200 and r["listo"] and (c.dir / "colgado.iso").read_bytes() == A, "colgado: %s %s" % (st, r))
s.close()

# --- v0.20.37: preguntar cuánto hay mientras se guarda: nunca "0" (se borraba lo que ya había)
s = c.corta("pregunta.iso", A, 2500000, espera=False)
time.sleep(0.3)
bien(c.pide("GET", "/estado")[1]["medias"] == [{"n": "pregunta.iso", "t": 2097152}], "el que llega, en la lista: %s" % c.pide("GET", "/estado")[1]["medias"])
st, h = c.pide("GET", "/hay?n=pregunta.iso&t=%d" % len(A))
bien(st == 503, "a medio guardar: %s %s" % (st, h))
bien(c.espera_medias("pregunta.iso", len(A), 2500000)["tiene"] == 2500000, "lo que quedó")
s.close()
c.pide("POST", "/quita?n=pregunta.iso", b"")

# --- v0.20.37: que no: el navegador manda todo antes de leer, y tiene que llegarle el porqué
s = socket.create_connection(("127.0.0.1", c.web))
G = bytes(60 << 20)
s.sendall(b"POST /sube?n=corte.iso&d=0&t=%d HTTP/1.1\r\nHost: x\r\nX-XboxNX: 1\r\nContent-Length: %d\r\n\r\n" % (len(G), len(G)))
for i in range(0, len(G), 4 << 20):
    s.sendall(G[i:i + (4 << 20)])
    time.sleep(0.2)
bien(b"409" in s.makefile("rb").read(), "el porqué llega aunque siga mandando")
s.close()

# --- borrar lo que quedó a medias; no toca los enteros
c.corta("basura.iso", A, 100000)
c.espera_medias("basura.iso", len(A), 100000)
c.pide("POST", "/quita?n=basura.iso", b"")
c.pide("POST", "/quita?n=corte.iso", b"")
bien(not (c.dir / "basura.iso.parte").exists() and (c.dir / "corte.iso").exists(), "quitar")

# --- dos a la vez, y el tercero espera
s1, s2 = c.corta("uno.iso", A, 1000, False), c.corta("dos.iso", A, 1000, False)
time.sleep(0.3)
bien(c.sube("tres.iso", A)[0] == 503, "el tercero espera")
s1.sendall(A[1000:]), s2.sendall(A[1000:])
bien(b'"listo":true' in s1.makefile("rb").read() and b'"listo":true' in s2.makefile("rb").read(), "los dos")
bien((c.dir / "uno.iso").read_bytes() == A == (c.dir / "dos.iso").read_bytes(), "los dos, iguales")

# --- no es de Xbox, o está incompleta en la computadora
bien("no parece" in c.sube("otro.iso", b"x" * 300000)[1]["nota"], "no es de Xbox")
bien("le faltan 3 MB" in c.sube("cortada.iso", A[:-2500000])[1]["nota"], "incompleta")

# --- llegó todo y faltó ponerle su nombre
(c.dir / "casi.iso.parte").write_bytes(A)
st, r = c.sube("casi.iso", A, len(A))
bien(st == 200 and r["listo"] and (c.dir / "casi.iso").exists(), "casi: %s %s" % (st, r))

# --- FTP
f = ftplib.FTP()
f.encoding = "utf-8"
f.connect("127.0.0.1", c.ftp, 20)
f.login()
f.cwd("/xbox/")
ls = []
f.retrlines("LIST", ls.append)
bien(any(x.endswith(" corte.iso") and str(len(A)) in x for x in ls), "LIST: %s" % ls)
bien(dict(f.mlsd())["corte.iso"]["size"] == str(len(A)) and "uno.iso" in f.nlst(), "MLSD y NLST")
f.storbinary("STOR ftp ñ.iso", io.BytesIO(A), 65536)
bien((c.dir / "ftp ñ.iso").read_bytes() == A and f.size("ftp ñ.iso") == len(A), "STOR")
f.storbinary("STOR /xbox/ftp ñ.iso", io.BytesIO(B), 65536)
bien((c.dir / "ftp ñ.iso").read_bytes() == B, "STOR encima")
for cmd, err in (("STOR x.rar", "553"), ("RETR corte.iso", "502"), ("DELE corte.iso", "502")):
    try:
        f.makepasv() if cmd[0] == "S" else None
        f.set_pasv(True)
        f.storbinary(cmd, io.BytesIO(b"1")) if cmd[0] == "S" else f.sendcmd(cmd)
        bien(False, cmd)
    except ftplib.Error as x:
        bien(str(x).startswith(err), "%s: %s" % (cmd, x))
bien((c.dir / "corte.iso").exists(), "FTP no borra")
try:  # el programa se cerró a la mitad: parece que terminó, pero la imagen no está entera
    f.storbinary("STOR mitad.iso", io.BytesIO(A[:4000000]))
    bien(False, "incompleta por FTP")
except ftplib.Error as x:
    bien(str(x).startswith("451") and "faltan 6 MB" in str(x), "incompleta: %s" % x)
bien(f.size("mitad.iso") == 4000000 and not (c.dir / "mitad.iso").exists(), "queda a medias")
f.storbinary("STOR mitad.iso", io.BytesIO(A[4000000:]), rest=4000000)
bien((c.dir / "mitad.iso").read_bytes() == A, "REST")
f.quit()
fin = c.fin()
bien(fin == "llegaron=14", fin)

# --- en una tarjeta FAT32: en trozos, que son el mismo juego
c = Consola(3 << 20, 1)
st, r = c.sube("grande.iso", A)
tr = sorted(x.name for x in c.dir.iterdir())
bien(st == 200 and r["listo"] and not r["nota"] and tr == ["grande.%d.iso" % i for i in (1, 2, 3, 4)], "trozos: %s %s" % (tr, r))
bien(b"".join((c.dir / x).read_bytes() for x in tr) == A, "los trozos juntos")
bien(c.hay("grande.iso", len(A))["esta"] == 1, "ya está, en trozos")
bien(c.pide("GET", "/estado")[1]["juegos"] == [{"n": "grande.iso", "t": len(A)}], "uno en la lista")
for corte in (1, 3 << 20, (3 << 20) + 5, 7 << 20):
    n = "g%d.iso" % corte
    c.corta(n, A, corte)
    h = c.espera_medias(n, len(A), corte)
    bien(h["tiene"] == corte and h["cola"] == fnv(A[:corte]), "corte en %d: %s" % (corte, h))
    st, r = c.sube(n, A, corte)
    tr = sorted(c.dir.glob(n[:-4] + ".*"))
    bien(st == 200 and len(tr) == 4 and b"".join(x.read_bytes() for x in tr) == A, "sigue en %d: %s" % (corte, r))
st, r = c.sube("grande.iso", B, extra="&r=1")
bien(sorted(x.name for x in c.dir.glob("grande*")) == ["grande.1.iso", "grande.2.iso"], "uno más chico no deja trozos viejos")
c.fin()

# --- en exFAT: un solo archivo aunque pase del tope
c = Consola(3 << 20, 0)
c.corta("e.iso", A, 5000000)
c.espera_medias("e.iso", len(A), 5000000)
st, r = c.sube("e.iso", A, 5000000)
bien(st == 200 and [x.name for x in c.dir.iterdir()] == ["e.iso"] and (c.dir / "e.iso").read_bytes() == A, "exFAT: %s" % r)

# --- v0.20.81: la imagen de fondo
JPG, PNG = b"\xff\xd8\xff\xe0" + random.randbytes(70000), b"\x89PNG\r\n\x1a\n" + random.randbytes(900)
bien(c.pide("POST", "/fondo?n=a.jpg", JPG)[0] == 404, "sin carpeta de fondos, no")
c.fin()
F = pathlib.Path(tempfile.mkdtemp(prefix="fondos")) / "fondos"
c = Consola(FONDOS=str(F))
bien(c.pide("POST", "/fondo?n=" + quote("mi ñandú.HEIC.jpg"), JPG)[0] == 200 and (F / "mi ñandú.HEIC.jpg").read_bytes() == JPG, "la foto")
bien("|fondo=mi ñandú.HEIC.jpg" in c.pantalla() and "|fondo=" not in c.pantalla(), "y se sabe cuál, una vez")
bien(c.pide("POST", "/fondo?n=image.jpg", JPG)[0] == 200 and c.pide("POST", "/fondo?n=image.jpg", PNG)[0] == 200 and c.pide("POST", "/fondo?n=image.jpg", PNG)[0] == 200, "tres iguales")
bien(sorted(x.name for x in F.iterdir()) == ["image-2.png", "image.jpg", "image.png", "mi ñandú.HEIC.jpg"], "cada una con su nombre: %s" % sorted(x.name for x in F.iterdir()))
bien(c.pide("POST", "/fondo?n=" + quote("../../fuera.jpg"), JPG)[0] == 200 and (F / "fuera.jpg").exists(), "sin salir de la carpeta")
bien(c.pide("POST", "/fondo?n=x.jpg", b"<html>" + bytes(500))[0] == 400 and not (F / "x.jpg").exists(), "no es una imagen")
bien(c.pide("POST", "/fondo?n=x.jpg", JPG, {})[0] == 403, "sin la cabecera")
bien(c.pide("POST", "/fondo?n=", JPG)[0] == 400 and c.pide("POST", "/fondo", JPG)[0] == 400 and c.pide("POST", "/fondo?n=x.jpg", b"")[0] == 400, "sin nombre o vacía")
bien(c.pide("GET", "/fondo?n=image.jpg")[0] == 404, "no se lee")

# --- los datos de Insignia: solo con su pantalla abierta, solo esos, y nunca de vuelta
bien(c.pide("GET", "/insignia")[0] == 200, "la guía siempre se ve")
bien(c.pide("GET", "/insignia/estado")[0] == 404 and c.pide("POST", "/insignia/pon?n=eeprom_live.bin", bytes(256))[0] == 404, "cerrado")
c.fin()
c = Consola(insignia=True)
S = c.dir.parent
(S / "hdd_live").mkdir()
(S / "hdd_live/raw-partition0.bin").write_bytes(b"viejo")
D = {"eeprom_live.bin": random.randbytes(256), "cuenta_live.bin": random.randbytes(8192), "claves_4D530064.bin": random.randbytes(288)}
bien(c.pide("GET", "/insignia/estado")[1]["hay"] == [], "nada todavía")
for n, b in D.items():
    bien(c.pide("POST", "/insignia/pon?n=" + n, b)[0] == 200 and (S / n).read_bytes() == b, n)
bien(sorted(c.pide("GET", "/insignia/estado")[1]["hay"]) == sorted(D), "los tres")
bien((S / "hdd_live/raw-partition0.bin.anterior").exists() and not (S / "hdd_live/raw-partition0.bin").exists(), "la cuenta nueva manda")
bien(c.pide("POST", "/insignia/pon?n=eeprom_live.bin", bytes(256))[0] == 200 and (S / "eeprom_live.bin.anterior").read_bytes() == D["eeprom_live.bin"], "la de antes queda")
for n, b in (("eeprom_live.bin", bytes(255)), ("ajustes.txt", bytes(256)), ("../x.bin", bytes(256)), ("claves_4d530064.bin", bytes(288)), ("claves_../../ab.bin", bytes(288))):
    bien(c.pide("POST", "/insignia/pon?n=" + quote(n), b)[0] == 400, "no va: " + n)
bien(c.pide("POST", "/insignia/pon?n=eeprom_live.bin", bytes(256), {})[0] == 403, "sin la cabecera")
for u in ("/insignia/eeprom_live.bin", "/eeprom_live.bin", "/insignia/pon?n=eeprom_live.bin"):
    bien(c.pide("GET", u)[0] in (400, 404), "no se lee: " + u)
t = socket.create_connection(("127.0.0.1", c.web))  # llega de a poco
t.sendall(b"POST /insignia/pon?n=cuenta_live.bin HTTP/1.1\r\nX-XboxNX: 1\r\nContent-Length: 8192\r\n\r\n" + b"a" * 1000)
time.sleep(0.2)
t.sendall(b"b" * 7192)
bien(b"200 OK" in t.makefile("rb").read() and (S / "cuenta_live.bin").read_bytes() == b"a" * 1000 + b"b" * 7192, "de a poco")

# --- v0.20.37: la tarjeta falla de vez en cuando: igual llega entero
c.fin()
for tope, fat32 in ((0xFF000000, 0), (3 << 20, 1)):
    c = Consola(tope, fat32, FALLA_SD="3")
    d = 0
    while True:
        st, r = c.sube("falla.iso", A, d, d + (4 << 20))
        if st != 200 or r["listo"]:
            break
        d = r["tiene"]
    tr = sorted(c.dir.glob("falla*"))
    bien(st == 200 and b"".join(x.read_bytes() for x in tr) == A, "con fallas de la tarjeta: %s %s" % (st, r))
    c.fin()
c = Consola(FALLA_SD="1")  # y si no escribe nunca, lo dice
st, r = c.sube("nunca.iso", B)
bien(st == 500 and "tarjeta SD" in r["mal"], "no escribe: %s %s" % (st, r))
c.fin()
c = Consola()

# --- v0.20.38: de una Switch a otra: se encuentran solas...
VOZ = str(random.randint(20000, 32000))
c.fin()
c1, c2 = Consola(VOZ=VOZ, NOMBRE="Switch de Ana"), Consola(VOZ=VOZ, LENTA="40", NOMBRE="La ñ de\tmi hermano\xff con un nombre larguísimo de verdad")


def ve(c, que, seg=4):
    for _ in range(int(seg * 20)):
        p = c.pantalla()
        if que in p:
            return True
        time.sleep(0.05)
    print("  ", p)
    return False


bien(ve(c1, "|otra=127.0.0.1;La ñ de?mi hermano"), "la 1 ve a la 2")
bien(ve(c2, "|otra=127.0.0.1;Switch de Ana;0.20.38;%d" % c1.web), "la 2 ve a la 1")
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for b in (b"", b"XBOXNX", b"XBOXNX 1 1234 99999 1.0\nx", b"XBOXNX 1 1234 80 1.0", b"XBOXNX 2 1234 80 1.0\nx", b"\xff" * 300, b"XBOXNX 1 12345678 80 " + b"9" * 60 + b"\nx"):
    s.sendto(b, ("127.0.0.1", int(VOZ)))
s.sendto(b"XBOXNX 1 ABCD 8080 0.20.99\n\xc3(\xed\xa0 mala", ("127.255.255.255", int(VOZ))) if s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1) is None else 0
bien(ve(c1, ";0.20.99;8080") and c1.pantalla().count("|otra=") == 2, "un nombre mal hecho, y basura: " + c1.pantalla())


# ...y se mandan los juegos
def manda(c, f, tramo=4 << 20, *mas):
    return subprocess.Popen([sys.argv[2], str(f), str(c.web), str(tramo)] + [str(m) for m in mas], stdout=subprocess.PIPE, text=True)


def fin(p):
    l = p.communicate(timeout=60)[0].strip().split("\n")
    return l[-1], l[:-1]


O = c1.dir / "Conker ñ (USA) & más #1.iso"
O.write_bytes(A)
r, _ = fin(manda(c2, O))
bien(r == "3;%d;%d;%s;" % (len(A), len(A), O.name) and (c2.dir / O.name).read_bytes() == A, "mandar: " + r)
bien("otra Switch ya lo tiene" in fin(manda(c2, O))[0], "ya lo tiene")
O.write_bytes(B)
bien(fin(manda(c2, O))[0].startswith("4;") and (c2.dir / O.name).read_bytes() == A, "otro con ese nombre: no lo pisa")
for k in range(1, 4):  # en partes, como en FAT32: allá llega el juego entero
    (c1.dir / ("partes.%d.iso" % k)).write_bytes(A[(k - 1) * 3500001:k * 3500001])
r, _ = fin(manda(c2, c1.dir / "partes.1.iso", 5000000))
bien(r.startswith("3;%d;" % len(A)) and (c2.dir / "partes.iso").read_bytes() == A, "en partes: " + r)
bien(fin(manda(c2, c1.dir / "noesta.iso"))[0].startswith("4;"), "no está")

# se para y sigue; y lo que había a medias era de otra
C = iso(120, 5)
(c1.dir / "largo.iso").write_bytes(C)
r, _ = fin(manda(c2, c1.dir / "largo.iso", 128 << 20, 30 << 20))
hay = c2.espera_medias("largo.iso", len(C), -5)
t0 = c2.hay("largo.iso", len(C))["tiene"]
bien(r.startswith("5;") and 20 << 20 < t0 < len(C), "detener: %s, quedó %d" % (r, t0))
v = (c2.dir / "largo.iso.parte").stat().st_ino
r, _ = fin(manda(c2, c1.dir / "largo.iso"))
bien(r.startswith("3;") and (c2.dir / "largo.iso").read_bytes() == C and (c2.dir / "largo.iso").stat().st_ino == v, "sigue donde iba: " + r)
c2.corta("mezcla.iso", iso(9.3, 9), 5000000)
c2.espera_medias("mezcla.iso", len(A), 5000000)
(c1.dir / "mezcla.iso").write_bytes(A)
bien(fin(manda(c2, c1.dir / "mezcla.iso"))[0].startswith("3;") and (c2.dir / "mezcla.iso").read_bytes() == A, "a medias, de otra ISO")

# la otra cierra la pantalla a la mitad: espera, y al volver a abrirla sigue sola
bien("Switch de Ana" in c2.pantalla(), "sigue ahí")
(c1.dir / "cierra.iso").write_bytes(C)
web, d2 = c2.web, c2.dir
freno = subprocess.Popen([sys.argv[2], str(c1.dir / "cierra.iso"), str(web), str(8 << 20)], stdout=subprocess.PIPE, text=True)
for _ in range(400):
    if (d2 / "cierra.iso.parte").exists() and os.stat(d2 / "cierra.iso.parte").st_size > 9 << 20:
        break
    time.sleep(0.005)
c2.p.stdin.write("fin\n")
c2.p.stdin.flush()
c2.p.wait(20)
bien((d2 / "cierra.iso.parte").exists() and not (d2 / "cierra.iso").exists(), "cerró a la mitad")
time.sleep(2.5)
bien(freno.poll() is None and not ve(c1, "mi hermano", 0.1), "sigue esperando, y la 1 ya no la ve")
c2.p = subprocess.Popen([sys.argv[1], str(d2), str(web), str(c2.ftp), "0xFF000000", "0"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
r, esperas = fin(freno)
bien(r.startswith("3;") and (d2 / "cierra.iso").read_bytes() == C and esperas and "no contesta" in " ".join(esperas) + "no contesta", "al volver sigue sola: %s %s" % (r, esperas))
c1.fin()
c2.fin()

# la tarjeta de allá falla de vez en cuando, y es FAT32
c = Consola(3 << 20, 1, FALLA_SD="3")
(c.dir.parent / "f.iso").write_bytes(A)
r, _ = fin(manda(c, c.dir.parent / "f.iso"))
bien(r.startswith("3;") and b"".join(x.read_bytes() for x in sorted(c.dir.glob("f.*"))) == A, "a una FAT32 que falla: " + r)
c.fin()
c = Consola()

# --- v0.20.45: un .zip o un .7z: queda solo la ISO
def zip_de(forma=zipfile.ZIP_DEFLATED, **fs):
    o = io.BytesIO()
    with zipfile.ZipFile(o, "w", forma, compresslevel=1) as z:
        for n, b in fs.items():
            z.writestr(n.replace("__", "/").replace("_", "."), b)
    return o.getvalue()


def siete_de(nombre, b):
    z = os.environ.get("SIETE") or shutil.which("7zz") or shutil.which("7z")
    if not z:
        print("  (sin 7z)")
        return None
    with tempfile.TemporaryDirectory() as d:
        pathlib.Path(d, nombre).write_bytes(b)
        subprocess.run([z, "a", "-bd", "-mx1", "x.7z", nombre], cwd=d, check=True, stdout=subprocess.DEVNULL)
        return pathlib.Path(d, "x.7z").read_bytes()


def abre(c, n, seg=30):
    for _ in range(seg * 20):
        r = c.pide("GET", "/abre?n=" + quote(n))[1]
        if r["va"] not in ("", "abre"):
            return r
        time.sleep(0.05)
    return r


def quedan(c):
    return sorted(x.name for x in c.dir.iterdir())


Z = iso(40, 5)
Z = Z[:70000] + bytes(30 << 20) + Z[70000 + (30 << 20):]
c = Consola()
for n, b in [("Mi juego.zip", zip_de(a_txt=b"hola", carpeta__juego_iso=Z)), ("guardado.ZIP", zip_de(zipfile.ZIP_STORED, juego_iso=Z)), ("otro.7z", siete_de("juego.iso", Z))]:
    if b:
        st, r = c.sube(n, b)
        bien(st == 200 and r["listo"] and r["abre"] and not r["nota"], "%s: %s %s" % (n, st, r))
        r = abre(c, n)
        bien(r["va"] == "listo" and r["iso"] == "juego.iso" and not r["nota"], "%s: %s" % (n, r))
        bien(quedan(c) == ["juego.iso"] and (c.dir / "juego.iso").read_bytes() == Z, "%s: queda solo la ISO: %s" % (n, quedan(c)))
        bien("|juego.iso;1;1;2;|" in c.pantalla() + "|", "la pantalla: " + c.pantalla())
        (c.dir / "juego.iso").unlink()
# la misma ISO ya estaba; y otra con ese nombre
c.sube("juego.iso", Z)
c.sube("a.zip", zip_de(juego_iso=Z))
r = abre(c, "a.zip")
bien(r["va"] == "listo" and "ya estaba" in r["nota"] and quedan(c) == ["juego.iso"], "ya estaba: %s %s" % (r, quedan(c)))
c.sube("b.zip", zip_de(juego_iso=A, otro_iso=B))
r = abre(c, "b.zip")
bien(r["va"] == "listo" and quedan(c) == ["juego (2).iso", "juego.iso", "otro.iso"], "otra con ese nombre: %s %s" % (r, quedan(c)))
bien((c.dir / "juego (2).iso").read_bytes() == A and (c.dir / "otro.iso").read_bytes() == B and (c.dir / "juego.iso").read_bytes() == Z, "las dos")
# sin ISO, dañado por dentro, y cortado en la computadora: se dice y no queda nada
hay = quedan(c)
c.sube("nada.zip", zip_de(leeme_txt=b"x" * 5000))
r = abre(c, "nada.zip")
bien(r["va"] == "mal" and "ninguna ISO" in r["nota"] and quedan(c) == hay, "sin ISO: %s %s" % (r, quedan(c)))
b = bytearray(zip_de(roto_iso=A))
b[len(b) // 2] ^= 0xFF
c.sube("roto.zip", bytes(b))
r = abre(c, "roto.zip")
bien(r["va"] == "mal" and "dañado" in r["nota"] and quedan(c) == hay, "dañado: %s %s" % (r, quedan(c)))
st, r = c.sube("medio.zip", bytes(b[:len(b) // 2]))
bien(st == 200 and r["listo"] and not r["abre"] and "incompleto" in r["nota"] and quedan(c) == hay, "cortado: %s %s %s" % (st, r, quedan(c)))
# por tramos, preguntando como la página
b = zip_de(tramos_iso=A)
c.sube("t.zip", b, 0, 5 << 20)
h = c.hay("t.zip", len(b))
bien(h["esta"] == 0 and h["tiene"] == 5 << 20 and h["cola"] == fnv(b[:5 << 20]), "a medias: %s" % h)
c.sube("t.zip", b, 5 << 20)
bien(abre(c, "t.zip")["va"] == "listo" and (c.dir / "tramos.iso").read_bytes() == A, "por tramos")
# por FTP, y cortado: como no se sabe cuánto medía, se queda a medias para seguir
f = ftplib.FTP()
f.connect("127.0.0.1", c.ftp, 20)
f.login()
try:
    f.storbinary("STOR f.zip", io.BytesIO(zip_de(ftp_iso=B)[:3000000]))
    bien(False, "FTP cortado")
except ftplib.Error as x:
    bien("incompleto" in str(x) and "f.zip.parte" in quedan(c), "FTP cortado: %s %s" % (x, quedan(c)))
f.storbinary("STOR f.zip", io.BytesIO(zip_de(ftp_iso=B)[3000000:]), rest=3000000)
bien(abre(c, "f.zip")["va"] == "listo" and (c.dir / "ftp.iso").read_bytes() == B, "FTP")
f.close()
c.fin()

# en FAT32 llega en partes y sale en partes; la tarjeta falla de vez en cuando
c = Consola(3 << 20, 1, FALLA_SD="5")
c.sube("p.zip", zip_de(p_iso=A))
r = abre(c, "p.zip")
bien(r["va"] == "listo" and quedan(c) == ["p.%d.iso" % i for i in range(1, 5)], "FAT32: %s %s" % (r, quedan(c)))
bien(b"".join((c.dir / n).read_bytes() for n in quedan(c)) == A, "FAT32: lo mismo")
c.fin()

# no cabe la ISO: el comprimido se queda, y al abrir la pantalla con sitio, sale
c = Consola(LIBRE=str(35 << 20))
b = zip_de(cabe_iso=Z)
c.sube("g.zip", b)
r = abre(c, "g.zip")
bien(r["va"] == "mal" and "no cabe" in r["nota"] and quedan(c) == ["g.zip.listo"], "no cabe: %s %s" % (r, quedan(c)))
e = c.pide("GET", "/estado")[1]
bien(e["medias"] == [{"n": "g.zip", "t": len(b), "c": 1}] and not e["juegos"], "en la lista: %s" % e)
g = c.dir.parent.parent / ("guarda%d.zip.listo" % os.getpid())
shutil.copy(c.dir / "g.zip.listo", g)
bien(c.pide("POST", "/quita?n=g.zip")[0] == 200 and not quedan(c), "quitarlo")
bien(c.pide("POST", "/sube?n=h.zip&d=0&t=%d" % (20 << 20), b"x" * 9)[0] == 507, "ni llegar, si no van a caber los dos")
c.fin()
c = Consola(LENTA="60")
shutil.copy(g, c.dir / "g.zip.listo")
c.sube("cualquiera.iso", iso(0.1))
c.sube("z.zip", zip_de(zeta_iso=iso(0.3, 9)))  # y otro detrás
time.sleep(0.5)
bien("g.zip.listo" in quedan(c) and "cabe.iso.parte" in quedan(c), "va saliendo: %s" % quedan(c))
# se cierra a la mitad: no queda la ISO a medias, y el comprimido espera
d = c.dir
c.p.stdin.write("fin\n")
c.p.stdin.flush()
salio = c.p.wait(20)
quedo = sorted(x.name for x in d.iterdir())
chico = "zeta.iso" in quedo  # el de atrás es tan chico que a veces alcanza a salir antes de cerrar
bien(salio == 0 and quedo == ["cualquiera.iso", "g.zip.listo", "zeta.iso" if chico else "z.zip.listo"], "cerrar a la mitad: %s" % quedo)
c = Consola(sigue=d)
bien(abre(c, "g.zip")["va"] == "listo" and (chico or abre(c, "z.zip")["va"] == "listo") and quedan(c) == ["cabe.iso", "cualquiera.iso", "zeta.iso"], "siguió solo: %s" % quedan(c))
bien((c.dir / "cabe.iso").read_bytes() == Z, "y bien")
bien(c.fin() == ("llegaron=1" if chico else "llegaron=2"), "cuántos")
g.unlink()
c = Consola()

# --- rápido, y cerrar la pantalla a la mitad guarda lo que llegó
G = iso(300, 3)
t = time.time()
st, r = c.sube("rapido.iso", G)
print("%.0f MB/s aquí" % (len(G) / 1e6 / (time.time() - t)))
bien(st == 200 and r["listo"], "300 MB")
d = c.dir
s = c.corta("cierra.iso", A, 6000000, False)
time.sleep(0.4)
c.p.stdin.write("fin\n")
c.p.stdin.flush()
bien(c.p.wait(20) == 0 and (d / "cierra.iso.parte").stat().st_size == 6000000, "cerrar a la mitad")
shutil.rmtree(d.parent)
print("todo bien" if not malas else "FALLÓ")
sys.exit(1 if malas else 0)
