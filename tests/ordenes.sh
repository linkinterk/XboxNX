G="gcc -std=gnu11 -O2 -ffp-contract=off -w -Isource"
$G -o jb tests/juego_bench.c source/cpu.c source/vm.c -lm
for i in 1 2; do for n in "280 64" "2800 256" "14000 512" "28000 2048"; do
echo "MIDE con:  $(./jb $n 3)"; echo "MIDE sin:  $(CPU_SIN_VUELTAS=1 ./jb $n 3)"; done; done
which perf; perf stat -e cycles,instructions ./jb 14000 512 3 2>&1 | tail -12 | sed 's/^/MIDE /'
