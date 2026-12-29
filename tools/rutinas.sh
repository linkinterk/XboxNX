#!/bin/bash
# tools/rutinas.c -> source/cpu_rut.inc (el código máquina de las rutinas del JIT)
set -e
cd "$(dirname "$0")/.."
CC=${CC:-aarch64-linux-gnu-gcc}
T=$(mktemp -d)
fix=""
for r in 2 3 4 5 6 7 8 16 18 19 20 21 22 23 24 25 26 27 28 29; do fix="$fix -ffixed-x$r"; done
for r in 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31; do fix="$fix -ffixed-v$r"; done
$CC -std=gnu11 -O2 -mcpu=cortex-a57 -ffp-contract=off -fno-math-errno -fno-pic -fomit-frame-pointer -fno-stack-protector \
    -fno-asynchronous-unwind-tables -fno-trapping-math -fcf-protection=none -mbranch-protection=none $fix -c tools/rutinas.c -o "$T/r.o"
OBJ="$T/r.o" OUT=source/cpu_rut.inc PRE=${CC%gcc} python3 - <<'P'
import os, re, subprocess
o, pre = os.environ['OBJ'], os.environ['PRE']
sh = lambda *a: subprocess.run(a, check=True, capture_output=True, text=True).stdout
assert not re.search(r'R_AARCH64', sh(pre + 'objdump', '-dr', o)), 'una rutina no es independiente de su lugar'
names = {}
for l in sh(pre + 'nm', o).splitlines():
    p = l.split()
    if len(p) == 3 and p[1] == 'T':
        names[p[2]] = int(p[0], 16)
secs = {}
for l in sh(pre + 'objdump', '-t', o).splitlines():
    m = re.search(r'\sF\s+(\.text\.r(\d+))\s+([0-9a-f]+)\s+(\w+)', l)
    if m:
        secs[int(m.group(2))] = (m.group(1), m.group(4), int(m.group(3), 16))
words, off = [], []
for k in range(len(secs)):
    s, n, _ = secs[k]
    subprocess.run([pre + 'objcopy', '-O', 'binary', '--only-section=' + s, o, o + '.bin'], check=True)
    b = open(o + '.bin', 'rb').read()
    off.append((len(words), n))
    words += [int.from_bytes(b[i:i + 4], 'little') for i in range(0, len(b), 4)]
with open(os.environ['OUT'], 'w') as f:
    f.write('/* Generado por tools/rutinas.sh a partir de tools/rutinas.c: no tocar a mano. */\n')
    f.write('static const uint16_t k_rut_off[] = {%s};\n' % ', '.join('%d /* %s */' % x for x in off))
    f.write('static const uint32_t k_rut[] = {\n')
    for i in range(0, len(words), 8):
        f.write('    ' + ', '.join('0x%08X' % w for w in words[i:i + 8]) + ',\n')
    f.write('};\n')
print('%d rutinas, %d instrucciones' % (len(off), len(words)))
P
rm -r "$T"
