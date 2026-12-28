G="gcc -std=gnu11 -O2 -ffp-contract=off -w -Isource"
$G -o jb tests/juego_bench.c source/cpu.c source/vm.c -lm
$G -o vu tests/vueltas_test.c source/cpu.c source/vm.c -lm
echo "MIDE $(CPU_CORTA=3 ./vu 400 11 | tail -2 | tr '\n' ' ')"
for i in 1 2 3; do for n in "280 64" "2800 256" "14000 512"; do
echo "MIDE base:   $(CPU_SIN_VUELTAS=1 ./jb $n 2)"
echo "MIDE corta3: $(CPU_CORTA=3 ./jb $n 2)"
done; done
