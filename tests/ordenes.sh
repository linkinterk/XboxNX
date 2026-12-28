G="gcc -std=gnu11 -O2 -ffp-contract=off -w -Isource"
$G -o jb tests/juego_bench.c source/cpu.c source/vm.c -lm
for i in 1 2; do for n in "280 64" "1400 128" "2800 256" "14000 512"; do
for k in 0 1; do echo "MIDE $k:  $(CPU_CORTA=$k ./jb $n 3)"; done; done; done
