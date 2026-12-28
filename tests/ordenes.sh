G="gcc -std=gnu11 -O2 -ffp-contract=off -w -Isource"
$G -o jb tests/juego_bench.c source/cpu.c source/vm.c -lm
for i in 1 2; do for n in "280 64" "2800 256" "14000 512"; do
echo "MIDE base:   $(CPU_SIN_VUELTAS=1 ./jb $n 2)"
echo "MIDE vuelta: $(./jb $n 2)"
echo "MIDE corta:  $(CPU_CORTA=1 ./jb $n 2)"
echo "MIDE retlar: $(CPU_RET_LARGO=1 CPU_CORTA=1 ./jb $n 2)"
echo "MIDE sinper: $(CPU_SIN_PERFIL=1 CPU_CORTA=1 ./jb $n 2)"
echo "MIDE corta3: $(CPU_CORTA=3 ./jb $n 2)"
done; done
