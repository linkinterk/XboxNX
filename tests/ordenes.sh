G="gcc -std=gnu11 -O2 -ffp-contract=off -w -Isource"
$G -o vu tests/vueltas_test.c source/cpu.c source/vm.c -lm
export CPU_NAN_X86=1
./vu 3000 77 > v.txt; grep DISTINTO v.txt | sed 's/^/MIDE /'
p=$(sed -n 's/^DISTINTO: programa \([0-9]*\),.*/\1/p' v.txt | head -1)
t=$(sed -n 's/^DISTINTO: programa [0-9]*, turno \([0-9]*\) .*/\1/p' v.txt | head -1)
echo "MIDE programa $p turno $t"
for i in 1 2 3; do echo "MIDE solo: $(./vu 3000 77 $p 100000 | grep -c DISTINTO)"; done
echo "MIDE sin cortar: $(CPU_SIN_CORTAR=1 ./vu 3000 77 $p 100000 | grep -c DISTINTO)"
echo "MIDE sin vueltas: $(CPU_SIN_VUELTAS=1 ./vu 3000 77 $p 100000 | grep -c DISTINTO)"
./vu 3000 77 $p $((t>2?t-2:0)) | grep "turno" | head -40 | sed 's/^/MIDE /'
