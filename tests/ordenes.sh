G="gcc -std=gnu11 -O2 -ffp-contract=off -w"
$G -Isource -o jb tests/juego_bench.c source/cpu.c source/vm.c -lm
$G -Iviejo -o jbv tests/juego_bench.c viejo/cpu.c viejo/vm.c -lm
$G -Isource -o ho tests/hojas_test.c source/cpu.c source/vm.c -lm
$G -Iviejo -o hov tests/hojas_test.c viejo/cpu.c viejo/vm.c -lm
$G -Isource -o vu tests/vueltas_test.c source/cpu.c source/vm.c -lm
for k in 1 2 3; do
for s in 6 9 14; do echo "MIDE juego $s vieja: $(./jbv 12000 2048 $s | tail -1)"; echo "MIDE juego $s nueva: $(./jb 12000 2048 $s | tail -1)"; done
echo "MIDE hojas vieja: $(MIDE=20000 ./hov 300 1)"; echo "MIDE hojas nueva: $(MIDE=20000 ./ho 300 1)"
done
export CPU_NAN_X86=1
echo "MIDE $(./ho 40000 5 | tail -1)"
echo "MIDE sin plana $(VM_SIN_PLANA=1 ./ho 20000 150000 | tail -1)"
for s in 78 1235; do ./vu 3000 $s > v.txt; echo "MIDE $(tail -2 v.txt | tr '\n' ' ') $(grep DISTINTO v.txt | tr '\n' ' ')"; done
for s in $(seq 4000 4150); do COMPARA=$s ./jb 300 64; done > r.txt; echo "MIDE compara: $(grep -c 'todo bien' r.txt) bien, $(grep -c FALLO r.txt) mal; $(grep -m2 DISTINTO r.txt)"
