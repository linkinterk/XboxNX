G="gcc -std=gnu11 -O2 -ffp-contract=off -w -Isource"
$G -o jb tests/juego_bench.c source/cpu.c source/vm.c -lm
$G -DJIT_SIZE_MAX=1048576u -o jbs tests/juego_bench.c source/cpu.c source/vm.c -lm
$G -o vu tests/vueltas_test.c source/cpu.c source/vm.c -lm
export CPU_NAN_X86=1
for s in 77 1234; do ./vu 3000 $s > v.txt; echo "MIDE $(tail -2 v.txt | tr '\n' ' ') $(grep DISTINTO v.txt | tr '\n' ' ')"; done
for s in $(seq 2000 2150); do COMPARA=$s ./jb 300 64; done > r.txt; echo "MIDE compara: $(grep -c 'todo bien' r.txt) bien, $(grep -c FALLO r.txt) mal; $(grep -m2 DISTINTO r.txt)"
for s in $(seq 2400 2440); do COMPARA=$s ./jbs 1400 64; done > r.txt; echo "MIDE compara, búfer de 1 MB: $(grep -c 'todo bien' r.txt) bien, $(grep -c FALLO r.txt) mal; $(grep -m2 DISTINTO r.txt)"
