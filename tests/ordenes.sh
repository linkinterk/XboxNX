G="gcc -std=gnu11 -O2 -ffp-contract=off -w -Isource"
$G -o jb tests/juego_bench.c source/cpu.c source/vm.c -lm
$G -DJIT_SIZE_MAX=1048576u -o jbs tests/juego_bench.c source/cpu.c source/vm.c -lm
$G -o vu tests/vueltas_test.c source/cpu.c source/vm.c -lm
export CPU_NAN_X86=1
echo "MIDE $(./vu 3000 77 | tail -2 | tr '\n' ' ')"
for s in $(seq 1000 1299); do COMPARA=$s ./jb 300 64; done > r.txt; echo "MIDE compara: $(grep -c 'todo bien' r.txt) bien, $(grep -c FALLO r.txt) mal; $(grep -m2 DISTINTO r.txt)"
for s in $(seq 1400 1500); do COMPARA=$s ./jbs 1400 64; done > r.txt; echo "MIDE compara, búfer de 1 MB: $(grep -c 'todo bien' r.txt) bien, $(grep -c FALLO r.txt) mal; $(grep -m2 DISTINTO r.txt)"
unset CPU_NAN_X86
for i in 1 2; do for n in "280 64" "2800 256" "14000 512"; do
echo "MIDE con todo:  $(./jb $n 2)"
done; done
