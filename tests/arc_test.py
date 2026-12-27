#!/usr/bin/env python3
"""v0.20.45: los .zip y .7z que hace el 7-Zip de verdad (y el zip de Python), sacados
con source/descomprime.c y comparados con el original. Uso: arc_test.py ./arc_test [./otro] [--mucho]"""
import os, random, shutil, subprocess, sys, zipfile, hashlib, glob

prog = [a for a in sys.argv[1:] if not a.startswith('--')]
mucho = '--mucho' in sys.argv
Z = os.environ.get('SIETE') or shutil.which('7zz') or shutil.which('7z')
W = 'build-test/arc'
shutil.rmtree(W, ignore_errors=True)
os.makedirs(W + '/in/sub')
rnd = random.Random(5)
fallas = 0


def ve(si, que):
    global fallas
    if not si:
        fallas += 1
        print('  FALLO', que)


def datos(n):
    """De todo: código, texto, ceros, cosas al azar, repeticiones cerca y lejos."""
    fuentes = [open(f, 'rb').read() for f in sorted(glob.glob('source/*.c'))[:20]] + [open(sys.executable, 'rb').read()[:3 << 20]]
    b = bytearray()
    while len(b) < n:
        k = rnd.random()
        if k < .45:
            f = rnd.choice(fuentes)
            i = rnd.randrange(len(f))
            b += f[i:i + rnd.randrange(1, 200000)]
        elif k < .6:
            b += rnd.randbytes(rnd.randrange(1, 120000))
        elif k < .75:
            b += bytes([rnd.randrange(256)]) * rnd.randrange(1, 300000)
        elif k < .9 and b:
            d = rnd.choice([1, 2, 3, 7, 8, 9, 258, 32768, 49153, 65535, 65536, 65537, 1 << 20])
            d = min(d, len(b))
            for _ in range(rnd.randrange(1, 4)):
                b += b[-d:][:rnd.randrange(1, 70000)]
        else:
            b += b''.join(bytes([rnd.randrange(3)]) for _ in range(5000))
    return bytes(b[:n])


iso = datos(24 << 20 if mucho else 5 << 20)
open(W + '/in/Mi juego ñandú.iso', 'wb').write(iso)
otra = datos(300001)
open(W + '/in/sub/otro.ISO', 'wb').write(otra)
open(W + '/in/a.txt', 'wb').write(datos(70000))
open(W + '/in/z.bin', 'wb').write(datos(900000))
open(W + '/in/vacio.iso', 'wb').close()
queda = {'Mi juego ñandú.iso': iso, 'otro.ISO': otra}


def saca(arch, que, espera=0, **k):
    if not arch:
        return
    for p in prog:
        d = W + '/out'
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        r = subprocess.run((['qemu-aarch64'] if p.endswith('64') else []) + [p, arch, d] + k.get('mas', []), capture_output=True, text=True)
        hay = {f: open(d + '/' + f, 'rb').read() for f in os.listdir(d)}
        ve(r.returncode == espera, f'{que}: {r.returncode} {r.stdout[-200:]} {r.stderr[-1500:]}')
        quiere = k.get('queda', queda) if espera == 0 else {}
        ve({n: hashlib.md5(b).digest() for n, b in hay.items()} == {n: hashlib.md5(b).digest() for n, b in quiere.items()} or 'libre' in k, f'{que}: salió otra cosa ({sorted(hay)})')
        ve('completo %d' % k.get('completo', 1) in r.stdout, f'{que}: completo')
        if 'dice' in k:
            ve(k['dice'] in r.stdout, f'{que}: no dice "{k["dice"]}": {r.stdout[-200:]}')


def siete(nombre, *op, **k):
    a = os.path.abspath(f'{W}/{nombre}')
    r = subprocess.run([Z, 'a', '-bd', a, '-r', '.', *op], cwd=W + '/in', capture_output=True, text=True)
    if r.returncode:
        print(f'  (este 7z no sabe hacer {nombre} con {op})')
        return None
    return a


hechos = 0
for nombre, op in [(f'py{i}.zip', o) for i, o in enumerate([(zipfile.ZIP_STORED, None), (zipfile.ZIP_DEFLATED, 1), (zipfile.ZIP_DEFLATED, 9)])]:
    a = f'{W}/{nombre}'
    with zipfile.ZipFile(a, 'w', op[0], compresslevel=op[1]) as z:
        for d, _, fs in os.walk(W + '/in'):
            for f in sorted(fs):
                with open(os.path.join(d, f), 'rb') as s, z.open(zipfile.ZipInfo(os.path.relpath(os.path.join(d, f), W + '/in')) if 0 else os.path.relpath(os.path.join(d, f), W + '/in'), 'w', force_zip64=True) as t:
                    shutil.copyfileobj(s, t)
    saca(a, nombre)
    hechos += 1
ejemplos = []
if Z:
    for i, op in enumerate([['-mm=Deflate'], ['-mm=Deflate', '-mx1'], ['-mm=Deflate64'], ['-mm=Deflate64', '-mx9'], ['-mm=Copy'], ['-mm=Deflate', '-mcu=on']]):
        ejemplos.append(siete(f's{i}.zip', *op))
        saca(ejemplos[-1], ' '.join(op) + ' zip')
        hechos += 1
    for i, op in enumerate([[], ['-mx1'], ['-m0=LZMA'], ['-m0=LZMA:d=64k:lc=0:lp=2:pb=0'], ['-m0=LZMA2:d=1m:c=2m'], ['-m0=Copy'], ['-m0=Deflate'], ['-m0=Deflate64'],
                            ['-ms=off'], ['-mhc=off'], ['-m0=LZMA2:d=96k', '-ms=off'], ['-mf=off']]):
        ejemplos.append(siete(f's{i}.7z', *op))
        saca(ejemplos[-1], ' '.join(op) + ' 7z')
        hechos += 1
    saca(siete('clave.7z', '-psecreto'), '7z con contraseña', 2, dice='contraseña')
    saca(siete('clave2.7z', '-psecreto', '-mhe=on'), '7z con la lista cifrada', 2, dice='contraseña')
    saca(siete('clave.zip', '-psecreto'), 'zip con contraseña', 2, dice='contraseña')
    saca(siete('ppmd.7z', '-m0=PPMd'), '7z PPMd', 2, dice='no conoce')
    saca(siete('bz.zip', '-mm=BZip2'), 'zip BZip2', 2, dice='no conoce')
    a = os.path.abspath(W + '/nada.7z')
    subprocess.run([Z, 'a', '-bd', a, 'a.txt', 'z.bin'], cwd=W + '/in', capture_output=True)
    saca(a, 'sin ninguna ISO', 1)
    saca(ejemplos[0], 'parado a medias', 3, mas=['3000000'])
    saca(ejemplos[6], 'parado a medias', 3, mas=['3000000'])
else:
    print('  (sin 7z: solo los zip de Python)')
    ejemplos = [W + '/py1.zip']

# cortados y dañados: que lo diga, que no quede nada a medias y que no se caiga
cortes = dano = 0
for a in filter(None, ejemplos):
    b = open(a, 'rb').read()
    m = W + '/roto' + a[a.rindex('.'):]
    for n in [0, 31, 100, len(b) // 2, len(b) - 1]:
        open(m, 'wb').write(b[:n])
        r = subprocess.run([prog[0], m, W + '/out'], capture_output=True, text=True)
        ve(r.returncode == 2 and 'completo 0' in r.stdout and 'ERROR' not in r.stderr, f'cortado en {n}: {a} {r.returncode} {r.stdout} {r.stderr[-800:]}')
        cortes += 1
    for _ in range(40 if mucho else 6):
        c = bytearray(b)
        for _ in range(rnd.choice([1, 1, 3, 20])):
            i = rnd.choice([rnd.randrange(len(c)), max(0, len(c) - 1 - rnd.randrange(400)), rnd.randrange(min(len(c), 200))])
            c[i] = rnd.choice([0, 255, c[i] ^ 1 << rnd.randrange(8), rnd.randrange(256)])
        open(m, 'wb').write(c)
        shutil.rmtree(W + '/out', ignore_errors=True)
        os.makedirs(W + '/out')
        r = subprocess.run([prog[0], m, W + '/out'], capture_output=True, text=True, timeout=120)
        ve(r.returncode in (0, 1, 2, 3) and 'ERROR' not in r.stderr and 'runtime' not in r.stderr, f'dañado {a}: {r.returncode} {r.stdout[-200:]} {r.stderr[-1500:]}')
        for f in os.listdir(W + '/out'):
            x = open(W + '/out/' + f, 'rb').read()
            ve(x in (iso, otra), f'dañado {a}: quedó una ISO mala como si fuera buena')
        dano += 1
shutil.rmtree(W)
print(f'zip y 7z: {hechos} formas de comprimir, {cortes} cortados, {dano} dañados:', 'todo bien' if not fallas else f'{fallas} fallas')
sys.exit(fallas != 0)
