# Historial de desarrollo

Notas técnicas de cada paso, tal como se fueron escribiendo.

**Sobre los números:** después de la 0.19.0 hubo versiones de prueba que no se
publicaron, con numeración interna de la 0.20.0 a la 0.23.2. Todo eso junto es la
**0.20.0 pública**. Los comentarios del código y estas notas usan los números
internos. El resumen por versión publicada está en [CHANGELOG.md](../CHANGELOG.md).

---

## Etapas y notas

Port del emulador de Xbox original **hakuX** a Nintendo Switch, nativo (homebrew
.nro, sin Android). Se hace por etapas.

| Etapa | Qué hace | Estado |
|---|---|---|
| 1. Cargador | Biblioteca con la imagen de cada juego, lee la ISO, analiza `default.xbe` y prueba el hardware | Lista |
| 2a. Memoria | 64 MB del Xbox, secciones del XBE en sus direcciones (verificadas con SHA-1), llamadas al kernel conectadas | Lista |
| 2b. CPU (intérprete) | Intérprete x86 propio con x87, MMX y SSE del Pentium III, probado contra Unicorn | Lista |
| 2c. Arranque | Hilo de arranque como el kernel del Xbox; registro de cada llamada al kernel | Lista |
| 2d. CPU (FEX) | Traductor x86→ARM64 sobre el JIT de la Switch, para la velocidad | Pendiente |
| 3a. Kernel: memoria y objetos | Memoria contigua y virtual, pool, pilas, handles, eventos, semáforos, mutex (44 funciones reales) | Lista |
| 3b. Kernel: hilos y tiempo | Varios hilos con prioridades y turnos, esperas, secciones críticas, temporizadores, DPC, tiempo virtual (97 funciones reales) | Lista |
| 3c. Kernel: archivos | D: desde la ISO, disco duro del Xbox en `sd:/switch/XboxNX/hdd`, carpetas, enlaces, dispositivos (130 funciones reales) | Lista |
| 3d. Kernel: sistema | Rtl (cadenas, memoria, tiempo), configuración de la consola (EEPROM), cerrojos, secciones del XBE, HAL, AV, criptografía Xc (199 funciones reales) | Lista |
| 3e. Hardware simulado | Registros del GPU NV2A (temporizador, vblank, interrupción, cola de comandos sin dibujar), USB, audio y red como registros, puertos de E/S, interrupciones y su hilo | Lista |
| 3f. Audio | El APU de hakuX/xemu: procesador de voces y DSP56300 (GP y EP) a tiempo virtual, AC97 (el sonido aún no sale por la Switch) | Lista |
| 4a. Pantalla | La imagen que el Xbox muestra (botón X mientras corre), cuadros mostrados, borrado de superficies (CLEAR_SURFACE) por software y lo que cada cuadro pide dibujar | Lista |
| 4b. Dibujo por software | Triángulos con el vertex shader del juego (nv2a_vsh_cpu), profundidad, texturas (swizzle, lineales, DXT, YUV), register combiners y mezcla, en la CPU de la Switch | Lista |
| 3g. Controles | El USB del Xbox (OHCI con hub y control XID, de hakuX) a tiempo virtual; en la pantalla del Xbox los botones de la Switch son los del control (L3 + R3 vuelve al registro) | Lista |
| 5a. Optimización 1 | Intérprete ~40% más rápido (página de código guardada), dibujo por software en 3 núcleos, menos redibujos de la pantalla, reloj virtual ajustable (Y) y la tabla de etapas en la app (botón − en la biblioteca) | Lista |
| 5b. Optimización 2 | Flags perezosos (se calculan solo cuando una instrucción los lee), probados con 40.000 pares contra Unicorn: el intérprete pasó de 47 a ~80 millones de instrucciones por segundo en la PC | Lista |
| 5c. Optimización 3 | El chip de audio en su propio hilo (núcleo 1), en paralelo al intérprete como el DSP real; la medida del tiempo real en el registro | Lista |
| 2d.1. Bloques decodificados | Cada trozo de código x86 se decodifica una vez en un bloque de instrucciones ya entendidas y se ejecuta sin volver a leer los bytes (las que no tienen función propia las hace el intérprete); escribir en una página de código la vuelve a decodificar. ~1,8x en la PC. Además, los NaN de x87 y SSE como en x86 también en ARM64 (probado con qemu). v0.17.1: las MMX del video Bink con función propia (2,4x en ese código) y las x87/SSE/mul/div/rep ya no cortan el bloque. v0.17.2: arreglado el int3 en 0x80010F14 (un hilo que esperaba durante un DPC guardaba los registros del DPC). v0.17.3: las interrupciones se atienden aunque el hilo esté a DISPATCH_LEVEL (D3D esperaba al GPU así y el juego se quedaba en el logo). v0.17.5: tras un ISR se atiende la interrupción pendiente de más IRQL (el USB, cada 1 ms, dejaba sin turno al ISR del GPU y su trampa nunca se liberaba); Halo 2 ya pasa del logo al video | Lista |
| 2d.3. JIT ampliado | v0.18.37: lo que la pantalla marcaba como lento: alu de 8/16 bits, adc/sbb, test y cmp con memoria, imul (69/6B/0FAF), not/neg/mul/imul/div/idiv de 32 bits (F7), desplazamientos por CL y de 8 bits; mul/imul con flags perezosos (LF_MUL) en el intérprete y el JIT. v0.18.35: la app sube los relojes de la Switch al abrir (CPU 1785 MHz, memoria 1600 MHz, GPU 460.8 MHz en portátil / 768 MHz en la base; idea de Halo Content Evolved) y los deja como estaban al salir; caché de estado en gpu_draw (solo se manda a mesa lo que cambió); texturas DXT y de 16/32 bits decodificadas sin pasar por float. v0.18.33: los 8 registros x86 viven en registros de ARM64 mientras corre el código traducido (se guardan en c->r al salir y alrededor de cada llamada a C). v0.18.32: los bloques traducidos se encadenan: al terminar, uno busca el siguiente en una tabla y salta a su código sin volver a run_blocks (cada entrada comprueba presupuesto, interrupción, página y generación del código); las Insn van copiadas junto al código. ~2x en los bucles de prueba (entero 30 -> 61, MMX 91 -> 163, x87+SSE 54 -> 80 MIPS con qemu). FPS reales y velocidad del juego en pantalla. v0.18.31: alu/test/inc/dec de 32 bits con memoria, call/jmp/push indirectos (FF), jcc/setcc/cmov con flags de antes del bloque y una línea "Tiempo CPU" en la pantalla del Xbox que mide dónde se va el tiempo (código traducido, bloques sin traducir, intérprete, buscar bloque, llamadas a C). v0.18.30: x87 (cargar, guardar, aritmética, fxch, fchs, fabs, fild, fist/fistp con el redondeo del cw, fldcw/fnstcw, comparaciones y fnstsw) y SSE (movups/movaps/movss, add/sub/mul/div/min/max en ps y ss, and/andn/or/xor, unpck, shufps, comiss, cvttss2si, prefetch) en código nativo con NEON; inc/dec, shl/shr/sar con flags perezosos, jmp/call/ret y el jcc tras inc/dec en código nativo. Lo raro (un NaN, fuera del rango de float con 24 bits, otro modo de redondeo) lo hace la función de siempre. Bucle x87+SSE de prueba ~19x, bucle entero ~2x | **Esta versión** |
| 2d.2. JIT a ARM64 | Cada bloque que se repite se traduce a una función ARM64 (en la Switch con el JIT de libnx): mov, add/sub/cmp/and/or/xor, test, lea, push, pop y cargas/guardados de 32 bits con la tabla de páginas en línea van en código nativo; las demás llaman a su función. Probado con qemu contra el intérprete y Unicorn. ~1,8x en el bucle de prueba. v0.18.24: las escrituras a la SD (Halo 2 copia el mapa a su caché al cargar, ~10 ms cada una) se hacen en un hilo aparte: el juego ya no las espera. v0.18.23: tiempo real por función del kernel. v0.18.22 (2d.3): jcc tras cmp/sub/test/and/or/xor con los flags de ARM64, movzx/movsx y mov de 8 y 16 bits en código nativo. v0.18.21 (2d.3): MMX en el JIT con NEON (sumas, restas con saturación, multiplicaciones, comparaciones, lógicas, unpack/pack, desplazamientos, movd/movq): ~4.7x en el bucle MMX de prueba; el perfil ya no cuenta como lentas las que solo tienen camino de respaldo. v0.18.20: tabla de bloques 8 veces más grande y búfer del JIT de 128 MB (Halo 2 los vaciaba y retraducía todo), y un perfil del CPU en la pantalla del Xbox con las instrucciones que se quedan fuera del JIT. v0.18.19: más rápido: salta cuadros (dibuja 1 de cada 3 por defecto; ◀ ▶ en el registro lo cambia), los triángulos de un dibujo se pintan juntos en los 3 núcleos, los vértices se transforman en paralelo y el dibujo se compila con -O3. v0.18.18: los triángulos que cruzan la cámara se recortan contra el plano cercano (antes salían como franjas estiradas en los niveles); R3 apaga/prende el JIT y L3 los bloques, para probar si un error es del JIT. v0.18.17: mapas cúbicos y texturas con paleta (P8); − también captura el cuadro siguiente entero (volcado/cuadro.bin y cuadro_ram.bin) para repetirlo en la PC con tools/replay.c. v0.18.16: si PCRTC apunta a una imagen negra se muestra el último cuadro dibujado (el menú de Halo 2 ya se ve). v0.18.15: las texturas swizzle de cada etapa tienen su propia tabla (antes una textura de otro tamaño liberaba la de otra etapa y se leían direcciones basura: cierre al dibujar el menú de Halo 2); si XboxNX falla, se detiene el juego con el informe en pantalla y en sd:/switch/XboxNX/cierre.txt en vez de cerrarse. v0.18.13: el tamaño de un archivo abierto se lee del archivo mismo (en la Switch stat() de un archivo abierto para escribir falla y daba 0: Halo 2 no podía leer su caché y quedaba en negro tras la intro). v0.18.1: la trampa del GPU se atiende en cuanto ocurre (antes esperaba al final del turno, ~16 ms por trampa). v0.18.2: los bucles que solo esperan (leen y comparan con los mismos registros) saltan el tiempo al siguiente evento en vez de dar millones de vueltas. v0.18.7: escribir datos en una página con código ya no obliga a traducirlo otra vez (mapa de bytes de código por página), tabla de bloques 4x más grande y JIT a la cuarta vez | Hecha |
| 3h. Sonido | v0.18.36: lo que sale del EP del APU (256 muestras estéreo a 48 kHz por cuadro) va a un anillo y un hilo lo pasa a audout en búferes de ~21 ms; si el juego va más lento que un Xbox, lo que falta va en silencio. A lo apaga v0.18.74: la imagen con ruido de colores era la pantalla equivocada: al terminar un cuadro Halo 2 a veces deja puesto otro destino (una textura de la pantalla de carga) y se mostraba ese leído como 640x480; ahora se muestra la última pantalla dibujada. Las texturas que cambian a cada rato (el video del menú) ya no rehacen sus niveles reducidos en cada cambio (los menús iban a 4-7 FPS con el hilo de la GPU al 100%). El resumen.txt dice en qué se va la GPU y no da números enormes si el juego se reinicia. v0.18.75 (con el cuadro capturado en la Switch: el juego ya se ve bien adentro del nivel): saltar cuadros ahora es solo cuando hace falta. Con 1/2, antes se dibujaba siempre la mitad de los cuadros aunque la GPU estuviera libre (el juego está limitado por la CPU, así que se veían ~6 cuadros por segundo a saltos); ahora se salta un cuadro solo si el hilo de la GPU todavía no terminó el anterior, y el número es el máximo de seguidos. El resumen.txt dice cuántos cuadros no se dibujaron y cuánto tarda la GPU en compilar programas, armar vértices y leer cuadros. v0.18.76: el resumen de la v0.18.75 mostró que el hilo de la GPU pasaba 15-22 s de cada 30 esperando a que el chip terminara los cuadros (por eso se saltaba la mitad y la imagen iba con retardo). La causa probable: el fragment shader común interpreta los register combiners con un arreglo leído con índices variables, que la GPU de la Switch pone en memoria lenta. Ahora cada combinación de combiners que usa el juego tiene su fragment shader hecho a la medida (como xemu): se compila uno por cuadro mientras el común sigue dibujando, se guardan en la SD, y dan la misma imagen píxel a píxel (3 cuadros capturados y 1500 combinaciones al azar). El sonido, cuando el juego va lento, se estira sin cambiar el tono en vez de llenar con silencio (se oía cortado), y se apaga suave si el juego se para. El resumen.txt dice cuánto tarda el chip de la GPU con cada destino. v0.18.77: con la v0.18.76 el chip de la GPU quedó en 6-15 ms por cuadro (antes 70); lo que frena ahora es el hilo del juego, que además de correr el x86 arma cada dibujo (11-55% de su tiempo). Ese trabajo bajó: las tablas swizzle de las texturas se guardan por tamaño (antes se rehacían en cada dibujo cuando dos texturas de distinto tamaño compartían etapa: 11%), los vértices se convierten de a un atributo entero con el tipo mirado una vez (17%), y a la cola de la GPU van solo las constantes del vertex shader que cambiaron (antes las 192 en cada dibujo). En la PC: 29% menos instrucciones en el push buffer, misma imagen en las 3 capturas. v0.18.78: el cierre de la v0.18.77 (en vs_upload, en el hilo de la GPU, leyendo una dirección basura) venía de la cola entre el juego y la GPU: al dejar una orden, además de la escritura con RELEASE se hacía una escritura normal del final de la cola, y en el ARM de la Switch esa escritura podía verse en el otro núcleo antes que los datos de la orden; el hilo de la GPU leía una orden a medio escribir (también explica los "dibujos perdidos"). Ahora solo la escritura con RELEASE, y el hilo revisa que cada orden y sus datos estén enteros antes de usarlos (si no, la descarta en vez de cerrarse). El resumen.txt cuenta las órdenes rotas y los dibujos perdidos. v0.18.79: el push buffer en su propio hilo (núcleo 1), como el PFIFO del Xbox: antes, cuando el juego movía PUT, su propio hilo recorría el push buffer y armaba los dibujos (11-55% de su tiempo); ahora lo hace otro hilo mientras el juego sigue con el cuadro siguiente. GET avanza a medida que se hace (el juego espera a GET, REF o los semáforos antes de reusar memoria, como con el Xbox), las trampas para el ISR levantan la interrupción desde ese hilo, y cuando el juego espera a la GPU el tiempo corre como el de verdad. Los registros que usan los dos hilos son atómicos (el flip y la lectura del vblank, sin perder ninguno). Se puede volver a como antes con ZL + ZR en el registro (se recuerda). El resumen.txt dice cuánto trabaja ese hilo y cuánto lo esperó el juego. v0.18.80: con la v0.18.79 el juego en combate iba al 45-55% de velocidad con el hilo del juego al 100% en el x86 (el perfil es plano: ningún bloque pasa del 1.2% salvo una espera a la GPU), así que se mejoró el código que genera el JIT en general: los registros xmm viven en registros de NEON dentro de cada bloque (antes cada instrucción SSE los leía y escribía en memoria) y se guardan solo antes de C y al salir; un operando de memoria con la misma base que el anterior (struct, pila, arreglos) usa la página ya consultada (add + cmp en vez de leer la tabla de páginas); los flags que nadie lee ya no se guardan aunque haya SSE/x87 en medio ni tras desplazamientos e imul; comiss + jcc salta con los flags de ARM; shufps de un carril con dup. Pruebas nuevas: los xmm y mm se comparan en las secuencias de bloques, con salidas por jmp y con caminos lentos forzados (CPU_JIT_LENTO=1/2). Si algo falla, crear `sdmc:/switch/XboxNX/jit_simple.txt` vuelve al JIT de antes. v0.18.81: el error al salir con + volvió con la v0.18.79: el hilo del push buffer nunca terminaba, y con un hilo vivo el cargador no puede soltar el programa al volver al hbmenu (el mismo error 2001-0106 de la v0.18.56); ahora termina al salir. De serie: GPU 1/1 (sin saltar cuadros) y el push buffer en su núcleo; los ajustes guardados por versiones anteriores ya no los cambian (lo que se elija desde ahora sí se recuerda). lahf tras shl/shr/sar en código nativo (era la instrucción en C que más tiempo costaba, 2.4%). v0.18.82 (con el volcado de un juego trabado: la CPU dando vueltas en 003FA910 un minuto entero): el D3D de Halo 2 sabe hasta dónde llegó la GPU por el registro PGRAPH_PATT_COLOR0, que la GPU escribe al ejecutar NV044_SET_MONOCHROME_COLOR0 del objeto de patrón (el juego mete uno en el push buffer con la dirección y un contador); ese método se ignoraba y el registro quedaba en 0, así que esa espera solo terminaba de casualidad (las trabas en cinemáticas y la pantalla quieta) y el resto del tiempo el juego creía que la GPU iba atrasada. Ahora se escribe como en xemu (prueba nueva en kernel_test); resumen.txt cuenta esos avisos al salir. v0.18.83 (con el perfil de la v0.18.82: el juego en combate al 66-88%, el código x86 es el 80-90% del hilo del juego y el perfil sigue plano): x87 con la precisión de 24 bits (como corre Halo 2) redondea a float y mira el exponente del resultado en vez de comparar con FLT_MIN y FLT_MAX (unas 12 instrucciones menos en cada suma, resta, multiplicación o división del x87; prueba nueva tests/x87_edge.py en los bordes de float); la entrada de cada bloque es 2 instrucciones más corta. v0.18.84: en la biblioteca, R cambia el idioma de la consola (español de serie; también inglés, japonés, alemán, francés, italiano, coreano, chino y portugués), L la región (la del juego, Norteamérica, Japón o Europa con PAL a 60 Hz) y ZR la pantalla 4:3 o 16:9; se recuerdan y el juego los lee al arrancar desde la EEPROM (idioma en 0x90, región en 0x2C, pantalla ancha y PAL 60 Hz en las opciones de video 0x94). Con 16:9 la imagen se estira a toda la pantalla y la EEPROM dice pantalla ancha, así que los juegos que lo admiten (Halo 2) dibujan en anamórfico y no se ven deformados. v0.18.85 (con el cuadro capturado en la Switch con el radar a la vista): el rectángulo oscuro junto al radar era la barra del escudo: su textura trae la figura en la alfa y el control de la textura pide ALPHAKILLEN (bit 2: descartar el píxel si la alfa de la textura es 0), que no se hacía; el combiner deja la alfa en 0,5 en todo el cuadro de 128x32 y el fondo se oscurecía a la mitad. Ahora se descarta como en el NV2A (CPU, shader común y shaders a la medida); en las capturas solo cambia ese rectángulo, y la prueba de los shaders a la medida contra el común incluye ALPHAKILLEN al azar. v0.18.86 (con el perfil de la v0.18.85: en combate el juego al 64-96% con el hilo del juego al 99-100% en el código x86, y el perfil plano): el código que genera el JIT. Herramienta nueva tests/hot_jit.c: los bloques de perfil.txt con las páginas de un volcado (paginas.bin), y cuántas instrucciones de ARM por cada x86 tiene su camino rápido, pesado por el tiempo de cada bloque; bajó de 8,74 a 7,81 (11% menos). Flags: se sabe cuáles se leen después por grupos (CF y los demás) y mirando también el código que sigue al bloque (tras call, ret y saltos indirectos no se leen); inc/dec ya no buscan el CF de antes (a veces llamando a C) si nadie lo lee; si solo los lee el jcc, setcc o cmov que sigue, quedan en los flags de ARM sin guardarse en memoria (también test/cmp de 8 y 16 bits, alu con memoria y comiss); jcc tras inc/dec/add/desplazamientos con b.cond y setcc/cmov con cset/csel. El presupuesto y las interrupciones se miran al salir hacia atrás o a un EIP variable (todo ciclo pasa por ahí) en vez de al entrar a cada bloque. Dos páginas guardadas en vez de una, y la pila también (push, pop, call, ret), siguiendo a ESP cuando cambia una cantidad fija. Inmediatos lógicos de ARM (and/or/xor/test con una máscara en una instrucción) y la alu de registros directo al registro. SSE: las cargas van directo al registro de la caché y shufps de un carril con dup en el mismo; prefetch ya no carga xmm0. Pruebas nuevas en block_seq (test/cmp de 8 y 16 bits, alu con memoria, setcc y cmov antes y después de los flags). jit_simple.txt también apaga mirar el código que sigue. v0.18.87 (otros juegos y más JIT): el kernel pasa de 206 a 250 funciones reales con las que Halo 2 no usa y otros juegos sí (antes devolvían 0 sin hacer nada): listas con interlock (SList y dobles), enteros de 64 bits, cadenas Unicode, RtlSprintf / RtlSnprintf / RtlVsprintf / RtlVsnprintf, temporizadores con handle (NtCreateTimer, NtSetTimerEx, NtCancelTimer, NtQueryTimer), NtQueryEvent / Semaphore / Mutant, KeSuspendThread / KeResumeThread, las secciones críticas "AndRegion" y KeBugCheckEx (se detiene con su mensaje). Imágenes partidas para tarjetas FAT32 (juego.1.iso + juego.2.iso...; también .xiso). resumen.txt y caja_negra.txt dicen por qué terminó el juego, y resumen.txt qué funciones del kernel sin hacer llamó. JIT: los operandos de dirección fija (las variables globales) ya no calculan la página ni el offset al correr, y las operaciones con memoria tampoco guardan los flags si nadie los lee o solo los lee el salto que sigue (7,81 → 7,71 ARM por x86). v0.18.88 (la técnica de h2nx y melonDS): **memoria plana (fastmem)**: un bloque de 4 GB de direcciones de la Switch donde cada página del Xbox está en su lugar (svcMapProcessCodeMemory + svcMapProcessMemory sobre la RAM del Xbox, en tramos de páginas físicas seguidas, y el espejo de 0x80000000), así que el JIT lee y escribe la memoria del juego con una sola instrucción (base + dirección) en vez de buscar la página en la tabla; una tabla de un byte por página dice qué va por el camino lento (sin mapear, registros de hardware, páginas con código traducido al escribir). La pila no la mira. 7,71 → 5,91 instrucciones de ARM por x86 en el camino rápido (23% menos; en qemu 318 → ~400 MIPS en un bucle de enteros). Si el sistema no deja hacer el bloque, todo sigue como antes; si un tramo no se pudo mapear, el JIT se vacía y sigue sin ella. `sdmc:/switch/XboxNX/sin_fastmem.txt` (o jit_simple.txt) la apaga; resumen.txt dice si estuvo encendida y cierre.txt si un fallo fue dentro del bloque. Pruebas nuevas en kernel_test (alias, tramos que se parten, mapeos que fallan) y block_seq con y sin ella. v0.18.89 (lo de la 0.18.86.4 sobre la 0.18.88): niebla con SET_FOG_GEN_MODE en SPEC_ALPHA: el factor sale de la alfa del especular (shader común y a la medida; tools/fsx_test con los dos modos); la imagen del juego con brillo, contraste, saturación y gamma (en el registro: L + flechas contraste y brillo, R + ←/→ saturación, R + ↑/↓ gamma; se recuerdan), hecho en cada fila ya escalada con NEON; los volcados (−) van cada uno a `volcados/<juego>_<TitleID>_<n>` con identificador.txt (juego, Title ID, versión, región, imagen, entrada, EIP, instrucciones) y el cuadro capturado en la misma carpeta; estado.txt dice por qué paró la CPU (y la dirección si fue un acceso); las funciones del kernel se ven como listas, parciales (contestan sin hacer todo: drivers, SMBus, red, crypto), datos o faltan, y resumen.txt dice qué parciales llamó el juego. v0.18.90 (con el resumen de la v0.18.89: en combate el juego esperaba al push buffer ~10 s de cada 30 y el hilo de la GPU iba al 83% con ~1000 dibujos por cuadro): **dibujos juntados**: el juego marca cada dibujo que tiene el mismo estado que el anterior (destino, estado, texturas, programa, constantes y prueba de visibilidad) y, si el hilo de la GPU va atrasado, junta los marcados que ya están en la cola en una sola llamada a GL: los vértices uno detrás de otro y los triángulos como lista (tiras, abanicos y quads con el mismo orden y sentido que daría GL). En los cuadros capturados de Halo 2 entre la mitad y el 85% de los dibujos son iguales al anterior; la imagen y los píxeles de las pruebas de visibilidad dan lo mismo que sin juntar (4 cuadros, también con ASAN). Las pruebas de visibilidad ya no impiden juntar (Halo 2 las deja encendidas siempre). resumen.txt dice cuántos se juntaron; `sin_juntar.txt` lo apaga. v0.18.91 (la segunda vez que se jugaba, la intro iba a 4-5 FPS y la pantalla de inicio a 15-16): los vertex shaders guardados en la SD de otras veces se compilaban de a uno por cuadro desde el arranque; con cientos guardados y ~80 ms cada uno en la Switch, el hilo de la GPU no daba abasto y el juego lo esperaba. Ahora, con el hilo de la GPU, se compilan solo cuando lleva más de 40 ms sin órdenes (pantallas de carga, menús quietos) y a lo sumo uno cada 250 ms; los que el juego pide se siguen compilando primero. resumen.txt dice cuántos programas salieron de los guardados; `sin_precompilar.txt` lo apaga del todo. v0.18.92 (resumen de la v0.18.91: los dibujos ya se juntan, el hilo de la GPU va al 40-70%, pero el juego sigue esperando al hilo del push buffer 9-15 s de cada 30): en Halo 2 ~85% de las palabras del push buffer son índices (ARRAY_ELEMENT16: 118 000 de 138 000 en un cuadro) y cada una pasaba por todo el recorrido de un método (pb_method, las estadísticas, sw_method); ahora un tramo de índices o de vértices en línea (INLINE_ARRAY) va de una vez. Misma imagen en los cuadros capturados (tools/replay junta los tramos igual; SIN_TRAMOS=1 para comparar). v0.18.93: **primera etapa de Vulkan**: se enlaza el SDK de mesa-switch con NVK (el driver Vulkan que usa h2nx; mesa 26.2.4): Vulkan y un OpenGL de nouveau mucho más nuevo que el de devkitPro. Al arrancar se prueba Vulkan (instancia con la superficie de la ventana, dispositivo, cola y un envío esperado con una fence) y resumen.txt y gpu_log.txt dicen cómo salió; todavía no dibuja con Vulkan. `gl_zink.txt` hace que el OpenGL corra sobre Vulkan (zink) para comparar; `sin_vulkan.txt` salta la prueba. La versión también se publica sin el SDK (`XboxNX_sin_vulkan.nro`, el mesa de antes) por si la nueva falla. v0.18.94 (con la v0.18.93 en la Switch: Vulkan sí funciona, NVK en la Tegra X1 GM20B con Vulkan 1.4, pero el OpenGL del mesa nuevo se cerraba al salir de la intro, dentro de malloc al crear una textura): `XboxNX.nro` vuelve al mesa de devkitPro y la de mesa-switch queda como `XboxNX_vulkan.nro` (con su .elf) para probar zink. La intro iba a 5 FPS con el juego ~40% en el kernel (NtWaitForSingleObjectEx y NtReleaseMutant): una espera de plazo 0 que no se cumple ahora cede el turno a otro hilo listo, para que el hilo que pregunta en un bucle no se coma el turno del que tiene que soltar el objeto; resumen.txt dice cada 30 s las funciones del kernel más llamadas y cuántas esperas de plazo 0 hubo. v0.18.95 (resumen de la v0.18.94: en la intro NtWaitForSingleObjectEx y NtReleaseMutant ~280 000 veces por segundo cada una, y todas se cumplían al momento: el juego pregunta en un bucle): cada llamada al kernel cuenta como ~600 instrucciones del Xbox (el tiempo del juego y el turno del hilo); antes casi no contaba y, como cada vuelta del bucle costaba ~2 us en la Switch, el tiempo del juego avanzaba muy despacio. perfil.txt dice también en qué pasa el tiempo el hilo del push buffer (el juego lo espera ~8 s de cada 30), con "copiar a la cola" aparte. v0.18.96 (foto de la pantalla de inicio de Halo 2 toda verde, y una parte del vagón en Cairo que se desvanecía): la niebla vuelve a salir de oFog del vertex program, como en xemu; el cambio de la v0.18.89 (traído de la 0.18.86.4) tomaba la alfa del especular cuando FOG_GEN_MODE es 0, pero eso es solo para la función fija, y todo lo que dibuja Halo 2 usa vertex programs: el factor salía mal y las cosas se pintaban del color de la niebla. Las llamadas al kernel cuentan 1500 instrucciones (antes 600). | En curso |
| 4c. Gráficos | Lo mismo en el GPU de la Switch (OpenGL 3.3 con mesa/nouveau): un shader que hace los combiners, superficies como texturas y copia a la RAM al mostrar. L3 cambia entre GPU y CPU. v0.18.38: los vertex programs del juego se traducen a GLSL (vsh_glsl.c) y corren en el GPU (antes los hacía la CPU vértice por vértice); un programa por vertex program, con caché en la SD (sdmc:/switch/XboxNX/shaders) para no recompilar en el siguiente arranque. Probado con un cuadro de Halo 2: 13 programas, 331 dibujos, imagen igual que con la CPU salvo 2 píxeles de borde | En curso |
| 5. Optimizar | Velocidad en el CPU de la Switch. v0.18.39: flags muertos en el JIT (si la siguiente alu de registros pisa todos los flags, la anterior no los guarda), movlps/movhps/movhlps/movlhps en código nativo, los vértices se arman directo en su lugar (sin dos copias de 256 bytes cada uno). v0.18.40 (con los datos de rendimiento.txt de la Switch: la pantalla se llevaba ~45% del tiempo): el texto del recuadro medía cada línea letra por letra desde el principio (n²) y la imagen se escalaba con floats; ahora una pasada y enteros (~100 ms → ~12 ms por cuadro). JIT: una rutina común para las llamadas a C (5 instrucciones en vez de ~40), prólogo y epílogo comunes, superbloques (un jcc ya no termina el bloque; si salta, sale ahí) y los flags perezosos en menos escrituras: el código traducido de Halo 2 ocupa la mitad (866 → ~450 bytes por bloque). GPU: solo se suben las constantes del vertex shader que cambiaron. v0.18.41: mientras se juega, la pantalla de la Switch se dibuja en otro hilo (núcleo 1) y el juego no la espera (en la v0.18.40 todavía era ~25% del tiempo del núcleo 0). v0.18.42: sin cuadro nuevo del juego la pantalla se redibuja cada 250 ms (comparte la caché L2 con el juego); perfil por muestreo: el JIT escribe qué bloque corre (en vez de contar) y un hilo en el núcleo 2 lo mira cada 250 µs; cada 30 s, en `perfil.txt`, los bloques con más tiempo y su código x86. v0.18.43 (con el primer perfil.txt: el juego espera a la GPU tras cada envío del push buffer y el código de DirectSound toca los registros del APU sin parar): el cuadro terminado se lee a un PBO sin esperar a la GPU (antes glReadPixels paraba todo hasta que la GPU acababa) y pasa a la RAM cuando ya está; la pantalla de la Switch al núcleo 2 con prioridad baja (en el 1 desplazaba al hilo del APU mientras tenía el candado de sus registros); el perfil separa lo que una escritura a un registro dispara (GPU, audio) del código del juego. v0.18.44 (perfil: ~20% del código del juego es DirectSound tocando los registros del APU): los registros y el VP del APU se leen sin candado; el DSP del cuadro de audio corre sin el candado de los registros (con el suyo, que toman las ventanas GP/EP); el hilo del audio solo se despierta si duerme; texturas: el filtro y la repetición solo se ponen si cambiaron; tiempos de gpu_draw, texturas y lectura de cuadros en rendimiento.txt. v0.18.46 (la foto de la v0.18.45: ~125 µs por dibujo dentro de gpu_draw): los vértices van a un anillo de 16 MB que se escribe sin sincronizar (antes glBufferData con cada dibujo) y los índices de los quads son fijos (antes se subían con cada dibujo). v0.18.47 (rendimiento.txt de la v0.18.45: la GPU ~45% del núcleo 0, de eso solo ~15% dentro de gpu_draw; el resto era armar vértices en la CPU): los índices de ARRAY_ELEMENT/DRAW_ARRAYS se guardan y al dibujar se arman solo los atributos que usa el vertex shader, cada vértice una vez, con índices para la GPU (antes 16 atributos por índice, 256 bytes copiados dos veces). v0.18.48: pruebas de visibilidad (oclusión): CLEAR_REPORT_VALUE / SET_ZPASS_PIXEL_COUNT_ENABLE / GET_REPORT cuentan los píxeles que pasaron Z (en el GPU con consultas GL_SAMPLES_PASSED); antes el informe decía 0 y Halo 2 nunca mostraba las luces que dependen de eso (la calibración de la mirada en la estación). v0.18.49: perfil.txt dice también en qué paso del GPU se va el tiempo (push buffer, métodos, preparar dibujo, armar vértices, estado GL, subir vértices, la llamada de dibujo, texturas, visibilidad, leer cuadro). v0.18.51 (perfil de la v0.18.49: "estado GL" ~19% y el push buffer ~15%): el estado GL se parte en destino, programa, texturas y uniforms, y borrar/flip aparte; las texturas solo se vuelven a poner (glBindTexture/glActiveTexture) si cambian; contadores de pruebas de visibilidad e informes (GET_REPORT). v0.18.53 (rendimiento.txt de la v0.18.52: el driver de la Switch no da binarios de shaders, así que cada vertex shader nuevo congelaba el juego ~0,6 s, y al entrar a Cairo se juntaban decenas): programas por etapa (GL 4.1): el fragment shader de los combiners se compila una sola vez y cada vertex program solo compila lo suyo (en la PC: 13 programas en 81 ms en vez de 533 ms); los vertex shaders llevan solo las funciones que usan y la multiplicación protegida es un clamp (antes 13 operaciones); a lo sumo 40 ms de programas nuevos por cuadro (los demás dibujos de ese cuadro los transforma la CPU); el texto de cada vertex shader se guarda en la SD y la vez siguiente se compilan de a uno por cuadro desde el arranque, durante las pantallas de carga; el programa del Xbox solo se decodifica la primera vez que se ve (antes con cada cambio, cientos de veces por cuadro). Cierres: abort, assert y los errores fatales de libnx también dejan cierre.txt (antes solo las excepciones); al salir con + se cierra la GPU en orden y cierre.txt dice en qué paso de la salida falló (aunque la SD ya esté desmontada); la memoria de la app en rendimiento.txt y en cierre.txt; GET_REPORT por otro subcanal también se atiende. v0.18.54 (la app se cerró en Cairo sin dejar cierre.txt): caja negra: cada segundo, en `caja_negra.txt`, una línea con el estado (parte, eip, cuadros, dibujos, shaders, montón, JIT); si la vez siguiente esa caja no termina en "salida normal", se guarda como `caja_negra_anterior.txt`, se copia el informe de Atmosphère del cierre (`cierre_atmosphere.txt`) y se avisa en la pantalla; el montón en uso (malloc, donde también está la memoria de la GPU) en rendimiento.txt y cierre.txt; glReadPixels se llevaba ~14 ms por cuadro: se prueban BGRA y RGBA (cambiando R y B en la CPU) y se queda la más rápida. v0.18.55 (perfil.txt de la v0.18.54 en Cairo: "borrar" 13-20% del hilo principal, "GL destino" ~5%, y el `rep movsd` del juego ~8%; los 83 shaders guardados ya se compilaron todos al arrancar): los borrados de color y Z se hacen en el FBO puesto si ya tiene esa superficie, sin tirar la caché de estado GL (antes el dibujo siguiente volvía a mandar todo el estado), y si el rectángulo es más alto que la superficie ya no se rehace entera; `rep movs` / `rep stos` hacia adelante copian de a páginas con memcpy/memset (antes un elemento a la vez); contadores de borrados y de los métodos de visibilidad 0x17C0-0x17FC en rendimiento.txt (las luces: el juego hace miles de pruebas pero nunca pide GET_REPORT). v0.18.56 (el informe de Atmosphère del error al salir con +: 2001-0106 en hbl, con tres hilos de XboxNX todavía vivos): al salir terminan también los hilos de ayuda y el de escritura en la SD, y se suelta el búfer del JIT; si alguno quedaba vivo, el cargador no podía soltar la memoria del programa al volver al hbmenu. Las texturas para la GPU se decodifican con una copia de su estado y tablas swizzle propias (preparación para la GPU en su propio hilo). v0.18.57: **la GPU en su propio hilo** (núcleo 2): el juego ya no llama a OpenGL; deja cada dibujo, borrado y flip en una cola de 32 MB (con copia de vértices, índices y constantes; las constantes solo si cambiaron) y el hilo de la GPU los ejecuta con el contexto GL mientras el juego sigue. Lo que necesita respuesta (copiar superficies a la RAM, visibilidad) espera a que el hilo llegue ahí. Los vertex shaders nuevos los compila el hilo cuando no tiene órdenes (mientras, ese dibujo lo transforma la CPU). Para comparar sin el hilo: crear `sdmc:/switch/XboxNX/gpu_un_hilo.txt`. En la PC: `GPU_MT=1` en tools/replay (la misma imagen, también con una cola de 256 KB que da la vuelta y se llena). rendimiento.txt y perfil.txt dicen cuánto trabaja el hilo de la GPU y cuánto espera el juego v0.18.58: **el audio ya no cierra el emulador**: en Cairo Halo 2 rompía una suposición de xemu sobre el orden de las voces (assert en vp.c) y el assert cerraba todo; ahora ese cuadro de voces va entero a un solo trabajador. Los ayudantes de las voces (pthreads de libnx: prioridad 0x3B, preferencia por el núcleo 0 del intérprete) pasan al núcleo 2 con prioridad 0x2B. **El cuadro terminado se lee con un compute shader**: glReadPixels tardaba 34-38 ms por cuadro (el driver esperaba a la GPU y copiaba con la CPU, más de la mitad del hilo de la GPU); ahora la GPU copia la textura al búfer ya en BGRA y el hilo sigue sin esperar. La primera vez se compara con glReadPixels y, si no da lo mismo, se usa el camino de antes. **Lecturas de disco y disco duro directo a la RAM del Xbox**, en una sola llamada por tramo de páginas seguidas (antes trozos de 64 KB por stdio y una copia más: NtReadFile 20-37 ms por lectura al cargar). La pantalla se dibuja directo en el búfer de libnx (sin la copia de 3,7 MB) y sin el borrado doble. En rendimiento.txt, "buscar bloque" dice cuánto fue decodificar. v0.18.59: **los bloques ya no se echan unos a otros**: la tabla de bloques decodificados tenía una casilla por bloque, y el que llegaba echaba al que estaba; en Halo 2 eso era el 16% del tiempo decodificando otra vez (más volver a traducirlos al JIT y llenar el búfer cada ~30 s). Ahora los de la misma casilla van en una lista. La tabla de saltos del JIT pasa de 65 536 a 262 144 entradas. **La hora sin salir de la CPU**: el código de sonido del juego llama a KeQuerySystemTime hasta 250 000 veces por segundo; ahora se contesta sin salir de cpu_run (también KeQueryInterruptTime y KeQueryPerformanceCounter). **Cargar niveles**: leer un archivo del disco duro espera solo lo que falta escribir de ese archivo (antes, todas las escrituras de la caché), y el hilo que escribe tiene prioridad sobre el de la GPU. v0.18.60: con la v0.18.59 en Cairo, decodificar bajó del 16% al 5%, el JIT ya no se vació (antes 12 veces) y hubo tramos de 10-13 FPS. **Lecturas de superficies que no pueden esperar, también por compute shader** (cuando una textura usa lo dibujado o cambia una superficie: antes glReadPixels, ~35 ms con el hilo de la GPU parado; eso era buena parte de "GL texturas", hasta 45%). En el perfil del hilo de la GPU, "pedido del juego" y "RAM cambiada" separan lo que antes caía en "otro". **resumen.txt**: una línea cada 30 s con lo principal (FPS, juego, hilo del juego, decodificar, hilo de la GPU, lecturas, la hora rápida) y, al salir, las instrucciones x86 que se hacen en C. v0.18.61: con los datos de perfil.txt de la Switch pasados por el JIT en la PC (tests/slow_scan.c), las instrucciones que más tiempo costaban en C ya no pasan por step(): rep movs/stos y demás de cadena con su función propia; cvtsi2ss, cmpss/cmpps, movmskps, sqrt/rsqrt/rcp, bsf/bsr, fcomi/fcomip, cdq, cwde, xchg, leave, emms, setcc en memoria, desplazamientos de memoria y rol/ror en código nativo; las demás x87 (fxam, fnstsw, fsqrt, fyl2x, fld m80...) y lahf/sahf/pushad/xlat/clc... por una función directa. Las instrucciones lentas de los bloques más usados bajaron de 4.6% a 1.3% (y casi todo lo que queda son copias de memoria). Además el código traducido es más corto: las direcciones con el registro y el desplazamiento directo, la página sin restar 1, los caminos lentos al final del bloque (el rápido no salta), cargas y guardados directo a los registros del x86, alu de registros en 1 instrucción si nadie lee sus flags (ahora también con movs/push/pop en medio), cmp+jcc con los flags de ARM y los jcc de a mitad de bloque con un solo b.cond. El perfil de las lentas al salir ahora pesa por el tiempo (las muestras de cada bloque); resumen.txt dice por qué se leen superficies al momento y por qué hay dibujos sin destino. v0.18.62: bloques unidos: una salida a un EIP fijo (seguir de largo, jmp, call, los dos lados del jcc final y los jcc de en medio) salta por una casilla junto al código (ldr + br, 2 instrucciones en vez de ~13 con 3 lecturas de la tabla); la primera vez busca el bloque y escribe su entrada en la casilla por la vista escribible del búfer (solo con CodeMemory; XBOXNX_SIN_UNIR=1 lo apaga). La entrada del otro bloque sigue comprobando presupuesto, interrupciones, página y código. Prueba nueva de bucles (JIT contra el intérprete por bloques). v0.18.63: entrada rápida dentro de la misma página: el bloque que salta ya comprobó al entrar la página y el código (y si escribió en su página ya salió), así que una salida a otro bloque de la misma página, traducido con la misma página física y el mismo código, entra después de esas dos comprobaciones (~10 instrucciones menos por salto en bucles y funciones); si después alguien escribe en la página, el que salta no vuelve a correr. resumen.txt dice al salir quién pide la hora sin salir de la CPU (la dirección de vuelta). v0.18.64: las salidas a un EIP variable (ret, jmp/call indirectos) miran primero una caché de 16 bytes junto al bloque (el último EIP de ahí y su entrada: un ret casi siempre vuelve al mismo lugar); si no está, un resolvedor común busca en la tabla y la llena. Antes cada una leía la tabla de 4 MB (fallos de caché de la CPU). v0.18.65: superficies con swizzle: Halo 2 dibuja en superficies de 64x64 con swizzle que luego usa como textura (3824 dibujos que se saltaban, y cada uso de la textura leía la superficie a la RAM esperando); ahora la GPU las dibuja en una textura normal, la textura con swizzle toma esa misma textura directo, a la RAM se pasan con swizzle (y de la RAM se cargan sin él) y en la misma dirección pueden vivir una lineal y otra con swizzle. Condiciones de jcc/setcc/cmov sin llamar a C: si los flags ya están calculados (tras comiss, fcomi, sahf...) de sus bits, y ZF/PF/SF del resultado; lahf de los flags calculados; fsqrt nativo; inc/dec de 8 y 16 bits y not/neg de 8, 16 y 32 nativos. El tiempo de "decodificar" salía inflado (con los bloques unidos casi todas las vueltas largas terminan con una parada y no se contaban): corregido. v0.18.66: rep movs / rep stos (de 1 y 4 bytes, hacia adelante, dentro de una página y sin código) como un bucle en el bloque, sin llamar a C (las copias cortas de Halo 2); resumen.txt anota las pruebas de visibilidad (encendidas, informes, cuántos con 0 píxeles). v0.18.67: test/and/or/xor con flags vivos guardan solo el resultado (los flags de las lógicas salen solo de él): 2 escrituras menos en cada una. v0.18.68: **la pantalla del juego a toda la altura** (960x720 en 4:3) y sin los datos encima: los FPS quedan al costado y tocar la imagen muestra u oculta los datos (abajo a la derecha, o L3 + R3, sale). Escalar la imagen ahora va en dos pasadas con NEON (cada fila de origen una sola vez): ~4 veces menos trabajo que antes, que se llevaba 20-30 ms de cada dibujo. Las llamadas al kernel que se contestan sin salir de la CPU (la hora que el sonido pide hasta 90 000 veces por segundo) ya no terminan el bloque del JIT; la entrada de cada bloque es más corta (registros fijos para el aviso de interrupción y las versiones del código); los bloques decodificados salen de una reserva propia (sin malloc); las constantes x87, frndint y fnstsw a memoria en código nativo; la caché de superficies de la GPU es el doble de grande (Halo 2 echaba superficies y luego las leía a la RAM esperando). resumen.txt anota también cuánto tarda cada decodificación, el hilo del audio (cuadros por segundo, ocupado, atraso, cuadros saltados), quién llama a la hora rápida, los bloques más usados con su código y por qué se leen superficies al momento (tamaño cambiado o falta de lugar). v0.18.69: **caché de lecturas en la RAM de la Switch** (hasta 768 MB): Halo 2 lee sin parar sus archivos de caché del disco duro (texturas, sonido y geometría que entran y salen de sus 64 MB) y cada lectura de la SD tardaba 2-5 ms con todo el emulador esperando; ahora los bloques de 64 KB leídos, y los escritos enteros (la copia del mapa que después se lee), se sirven de la RAM; leyendo en orden se trae hasta 256 KB por adelantado. Escribir reemplaza o tira los bloques que toca; truncar, renombrar, borrar o formatear tiran los del archivo (prueba nueva: un archivo de 12 MB escrito, leído, truncado y alargado al azar contra un búfer de referencia). lahf con los flags perezosos de add/sub/lógicas/inc/dec en código nativo (era la instrucción en C que más tiempo costaba). resumen.txt dice cuánto se leyó de la RAM y cuánto de la SD. v0.18.70: **el sonido sin cortes**: los DSP del APU ya no corren cada cuadro hasta el final (en la Switch cada cuadro tardaba ~3 ms, el hilo iba al 100% y saltaba la mitad de los cuadros); las voces se mezclan directo a la salida como en xemu, y las voces mono suenan a la izquierda o a la derecha según su mezcla. La interrupción del APU se atiende al momento, y un bucle que solo pide la hora (DirectSound esperando una voz, hasta 114 000 veces por segundo) salta al próximo evento como las demás esperas. **Gráficos**: niebla (lineal, exp, exp2), mipmaps generados en la GPU con filtro anisotrópico (adiós a los suelos con granos y brillos que saltan), desplazamiento de profundidad (marcas de balas y calcomanías sobre paredes), esténcil, las constantes del combinador final, el especular apagado como en el NV2A, y **puntos y líneas** (antes no se dibujaban). Halo 2 alterna destinos de 128x128 y 160x120 en la misma memoria: ahora cada uno queda en la GPU (antes cada cambio leía a la RAM esperando ~45 ms, hasta 200 veces cada 30 s). v0.18.71: **lecturas de la SD en segundo plano**: si el juego lee un archivo abierto para E/S asíncrona y algo no está en la caché, un hilo aparte lo lee y NtReadFile devuelve STATUS_PENDING al momento; al terminar se copian los datos, se llena la caché (si nadie escribió ese archivo entretanto) y se señala el evento o se encola el APC. Antes todo el emulador esperaba a la SD (2-5 ms por lectura, hasta 6 s de cada 30 al cargar zonas: los tirones). Mientras ningún hilo puede correr y hay lecturas en curso, el tiempo del juego avanza como el real. **JIT**: los mov entre registros, mov de inmediato y lea no pierden los flags del ARM (un jcc tras ellos ya no los recarga), jz/jnz después de operaciones de 8 y 16 bits con un tst, mov entre registros en una instrucción, rachas de push/pop con una sola comprobación de página, y los accesos de un byte sin la comprobación de cruce de página. **Relojes**: en la Switch Mariko (OLED, Lite, V2) la CPU a 1963.5 MHz y la GPU a 921.6 MHz en la base (614.4 portátil), lo que sus tablas de serie permiten. v0.18.72: **arreglo de la parada de la v0.18.71** ("acceso a memoria sin mapear" a los pocos segundos): el hilo de las lecturas en segundo plano y el principal leían la imagen del disco con el mismo descriptor (lseek + read sin candado) y uno movía la posición del otro, así que el juego recibía datos de otro sitio del disco. Ahora la lectura de la imagen va con candado; prueba nueva que lee el disco desde los dos hilos a la vez (fallaba antes del arreglo). v0.18.73: **las dos causas que quedaban de esas paradas**: (1) en el JIT, la marca nueva de "jz/jnz con el resultado guardado" no se inicializaba al empezar cada bloque y en la Switch venía con basura, así que un jz/jnz al principio de un bloque con los flags ya calculados (tras popf, sahf, un cambio de hilo) podía saltar al revés; ahora el estado del traductor empieza en cero (prueba nueva que llena ese estado de basura a propósito: 362 de 500 casos fallaban, ahora 0). (2) Una lectura en segundo plano no apagaba el evento al empezar (NtReadFile del Xbox sí lo hace): si venía señalado de antes, el juego seguía sin esperar y leía el búfer vacío. | En curso |

**Ajustes que se recuerdan:** el reloj (Y: 1, 2, 4 u 8 ns por instrucción; por defecto 8, con el que Halo 2 corre más rápido) y saltar cuadros (izquierda/derecha) se guardan en `sdmc:/switch/XboxNX/ajustes.txt` y se usan al abrir de nuevo.

**Diagnóstico:** mientras el juego corre con la pantalla del Xbox (X), cada ~5 s se escribe en
`sdmc:/switch/XboxNX/rendimiento.txt` lo mismo que muestra el recuadro (FPS, tiempo de CPU,
instrucciones lentas, GPU, sonido, relojes). Se empieza de nuevo en cada arranque; si algo falla,
ese archivo (y `cierre.txt` si se cerró) dice qué estaba pasando. `perfil.txt` (cada ~30 s) dice en qué bloques del juego se va el tiempo del núcleo 0.

## Cómo usar la etapa 1

1. Descarga `XboxNX.nro` de la pestaña **Actions** (el último build verde,
   sección *Artifacts*) o de **Releases**.
2. Cópialo a `sd:/switch/XboxNX.nro`.
3. Copia tu ISO de Xbox (de un disco tuyo, `.iso` o `.xiso`) a `sd:/xbox/`.
   Si pesa más de 4 GiB la SD tiene que estar en **exFAT**.
4. Abre el Homebrew Menu **manteniendo R sobre un juego** (modo aplicación,
   más RAM) y entra a XboxNX.

En el detalle de un juego, **Y** lo carga en la memoria del Xbox (etapa 2a); ahí, **A**
ejecuta su código en el intérprete y muestra cada llamada al kernel (etapa 2c).

Controles: **A** o tocar la tarjeta: abrir · **L/R** cambiar pestaña · **X**
pruebas de hardware · **Y** buscar juegos otra vez · **B** volver · **+** salir.

En la pantalla de pruebas (X), pulsa **A** para la prueba de excepciones y
manda una foto del resultado: decide cómo se hace la etapa 2.

## Vista previa en la PC

`tools/preview.c` dibuja todas las pantallas a PNG con juegos de ejemplo
inventados (ver el comentario del archivo).

## Compilar

Lo compila GitHub Actions en cada push (`.github/workflows/build.yml`). A mano,
con devkitPro instalado: `make`.

## Licencia

GPL-3.0-or-later (ver `COPYING`). Basado en
[hakuX](https://github.com/rfandango/hakuX) de rfandango (GPL-3.0-or-later), que
a su vez toma partes de xemu. Texto con stb_truetype (dominio público / MIT).
El ícono es original. No incluye software de Microsoft: necesitas tus
propias imágenes de disco.

## v0.19.0 — Vulkan (etapa 1)

`XboxNX_vulkan.nro` puede dibujar con Vulkan en vez de OpenGL: crear
`sdmc:/switch/XboxNX/vulkan_render.txt`. Usa el núcleo Vulkan de h2nx
(`source/vk/vkr.c`, de SSX3NX y h2nx, GPL-3.0; ver `../source/vk/PROVENANCE.md`)
con un adaptador propio (`source/gpu_vk.c`) que recibe los mismos dibujos que
el de OpenGL. En esta etapa los vértices los sigue transformando la CPU, el
cuadro que se muestra se lee a la RAM y la pantalla es el framebuffer de
siempre; las superficies que no se muestran (sombras, reflejos) quedan en la
GPU y se usan directo como textura. Sin el archivo, todo sigue como antes
(OpenGL). La caché de pipelines va en `sdmc:/switch/XboxNX/vk_pipeline.cache`.

## v0.20.0 — pantalla directa, menú y EEPROM propia

**Vulkan, etapa 2** (`XboxNX_vulkan.nro`). Con `vulkan_render.txt` y
`vulkan_directo.txt` en `sdmc:/switch/XboxNX/`, mientras se juega el cuadro va
directo a la pantalla con el swapchain de vkr y nadie espera a que se copie a
la RAM (la copia se hace un cuadro después). La resolución interna se elige en
el menú: 1x (de serie), 2x o 3x. Sin esos archivos todo queda como antes. Si el
swapchain falla, vuelve solo a la forma de la etapa 1. La saturación no se
aplica en la pantalla directa; brillo, contraste y gamma sí.

**Menú sobre el juego**: − y + juntos. Pone el juego en pausa y reúne los
ajustes en General, Controles, Pantalla, Audio, Red y Sistema. Lo que todavía
no existe (red, vibración, cambiar botones) dice "pendiente".

**EEPROM de la consola**: `sdmc:/switch/XboxNX/eeprom_consola.bin`, 256 bytes
tal como salen de la consola. Se descifra en memoria, se comprueba y nunca se
escribe; lo que guarda el juego va a `eeprom_usuario.bin`. Los volcados (−)
incluyen la RAM, y ahí el juego puede tener la clave del disco: con una EEPROM
propia, no los publiques.

**Compatibilidad**: al salir, `resumen.txt` dice el Title ID y hasta dónde
llegó el juego, además de las funciones del kernel que le faltaron.

Pruebas: `tests/mkeeprom.py` con `kernel_test`, y `tests/vk_direct_test.c` (a mano).

## v0.21.0 — los vértices en la gráfica con Vulkan

Hasta ahora, con Vulkan, la CPU transformaba cada vértice. Ahora cada vertex
program del juego se pasa a SPIR-V en la consola (`source/vsh_spv.c`) y lo corre
la gráfica. Mientras un programa nuevo se compila, ese dibujo lo hace la CPU: se
ve igual y el juego no se detiene. Los programas quedan en
`sdmc:/switch/XboxNX/vk_programas.bin` y sus pipelines se preparan al abrir, así
que la segunda vez que se juega hay menos espera.

Viene encendido con `vulkan_render.txt`. Si algo se ve mal: menú, Pantalla,
"Vértices en la gráfica" en "no" (o crear `sin_vertices_gpu.txt`) y reabrir.

Pruebas (a mano, con lavapipe): `tests/vk_vsh_test.c`, programas al azar contra
el emulador de la CPU, y `tests/vk_e2e_test.c`, de los métodos del NV2A a la
imagen.

v0.21.1: con OpenGL, mesa ya no usa su propio hilo además del de XboxNX (un
cierre en `glGenerateMipmap`). `gl_hilo_mesa.txt` lo vuelve a poner.

## v0.22.0 — los vértices una vez por cuadro, y capturar desde el menú

Halo 2 dibuja cada modelo en varias pasadas. Con Vulkan, los vértices se arman y
se suben en la primera y las demás los reutilizan (`pk_build` en `nv2a_sw.c`,
`vs_id` en `vkr.c`). Si el juego los cambia en medio del cuadro, se arman otra
vez.

Menú, Sistema, "Capturar un cuadro": al salir del menú guarda el cuadro
siguiente en `volcados/cuadro_NNN` para repetirlo en la PC (`tools/replay.c`),
sin el volcado entero. Es una copia de la RAM del juego: no publicarla.

v0.22.1: volver de la pantalla directa ya no cierra la app si la ventana no da
un búfer (la abre otra vez y anota el error en `pantalla.txt`). − y L3 mientras
se juega capturan el cuadro sin salir de la pantalla directa.

v0.22.2: con Vulkan faltaba todo lo que Halo 2 dibuja en dos pasadas (el tranvía
de Cairo Station, el cuerpo de los personajes): vkr arrancaba con MSAA 4x y la
profundidad no se compartía con el destino de la luz. Ahora sin MSAA, como h2nx.
`tools/replay.c` repite también con Vulkan (`XBOXNX_VULKAN_RENDER=1 GPU=1
REPETIR=3`).

v0.23.2: la cuenta de h2nx en la Switch está en `Partition0.img` (no en DiskConfig.bin, que es
la de Windows): ahora se halla. Los perfiles de Halo 2 de h2nx se copian una vez a hdd_live.

v0.23.1: lo de Insignia que se halla en h2nx se copia a /switch/XboxNX la primera vez
(`eeprom_live.bin`, `claves_4D530064.bin`, `cuenta_live.bin`): después h2nx no hace falta.

v0.23.0 (red): la tarjeta de red del Xbox (source/net.c, adaptada de h2nx: xboxrecomp-toolkit,
MIT, sp00nz). Menú > Red: System Link por Wi-Fi (mismo formato que h2nx, UDP 30740) e
Insignia. Para Insignia hace falta lo tuyo, que XboxNX solo lee: `eeprom_consola.bin`,
`claves_4D530064.bin` (288 bytes) y `cuenta_live.bin` (los sectores 8 a 23 del disco) en
/switch/XboxNX, o los que ya tenga h2nx en /switch/h2nx. Usa su propio disco (hdd_live):
las partidas de siempre no se tocan. Sin una EEPROM comprobada nada sale a Internet. Lo
que pasa queda en red.txt, sin contenidos ni datos de la consola.

v0.22.17 (velocidad, combate): las órdenes al sonido ya no esperan a que termine la
mezcla (solo a la voz que tocan), y las copias de efectos al GP van en una cola. Una
voz apagada ya no se queda sin su aviso cuando se apagan muchas a la vez.

v0.22.16 (velocidad, combate): los hilos del push buffer, del sonido y de la GPU usan
el núcleo 1 o el 2, el que esté libre (antes los dos primeros compartían el 1 y en
un combate no cabían).

v0.22.15 (velocidad, combate): las órdenes al procesador de voces van a una cola, como
en el Xbox (antes el juego esperaba a que el otro núcleo terminara de mezclar,
hasta el 10% del tiempo con muchos disparos); el límite de velocidad deja recuperar
hasta 0,15 s de atraso; y comparar floats (comiss, lahf, test, jp) sin memoria.

v0.22.14 (velocidad, combate): el traductor de x86 a ARM64 hace lo mismo con casi la
mitad de instrucciones (de 6,1 a 3,2 por cada una del Xbox, medido con el paso
real de Halo 2): los campos de un mismo objeto con una sola comprobación, las
comparaciones sin pasar por memoria, saltos directos entre bloques, el x87 en
registros y sin copias de más. Corregido: `acos(1)` daba NaN (los flags que
devuelve una función se perdían), lo que pudo causar el cierre de 0x3813C4.

v0.22.13: el aviso al push buffer ya no espera el candado del hilo que acaba de
despertar, y el juego no pasa del 100% de la velocidad de un Xbox.

v0.22.12 (velocidad): el hilo del push buffer se queda atento 0,2 ms antes de dormir
(despertarlo en cada dibujo costaba al juego del 14 al 19% de su tiempo) y los
registros del sonido ya no despiertan al hilo del audio.

v0.22.11: Halo 2 se paraba en 0x3813C4 (DirectSound) si un sonido traía la posición
rota (NaN). Una red le da ángulo 0 y sigue; `sonido.txt` anota de dónde venía.
Falta encontrar quién hace la cuenta mala.

v0.22.10 (velocidad): al terminar cada cuadro Halo 2 espera el vblank en un bucle, y
se le hacía esperar de verdad a que el hilo del push buffer acabara (~16 ms por
cuadro). Si el bucle solo mira variables del juego, el tiempo salta al vblank y
el cuadro siguiente se calcula mientras el otro núcleo dibuja este. `resumen.txt`
dice la media de los relojes y avisa si un gobernador (Horizon OC, sys-clk) los baja.

v0.22.9 (velocidad): los relojes de la Switch se vigilan cada segundo (antes se
pedían solo al abrir, y al suspender o cambiar de modo el sistema los bajaba) y
salen en resumen.txt; los paquetes de estado y de constantes del push buffer van
de una vez en lugar de palabra por palabra.

v0.22.8: el tranvía de Cairo Station no se borra nunca (antes, solo en marcha), y
una caja negra (`vagon.txt`) anota qué le pasa en cada paso del juego y los
últimos borrados si desaparece. Sigue siendo un parche.

v0.22.7 (Vulkan): los informes de visibilidad se escriben apenas la gráfica
termina el cuadro. Halo 2 lee cada uno dos cuadros después y descarta el que no
llegó: las luces de la prueba de la mirada y los destellos no brillaban.

v0.22.6 (Vulkan): profundidad por w (SET_CONTROL0 Z_PERSPECTIVE) como la pide
Halo 2 y como h2nx, con el arma en primera persona en su propia franja, y las
cuentas de los vertex programs sin que el compilador las reordene: contra los
puntos en paredes y suelos entre las pasadas con profundidad EQUAL.

v0.22.5 (Vulkan): el color de borde de las texturas (SET_TEXTURE_BORDER_COLOR).
La sombra de cada personaje de Halo 2 pide blanco fuera de su cuadro de 128x128;
leído como negro, el suelo se oscurecía alrededor y el cuadro se veía más claro.

v0.22.4 (Vulkan): la pantalla como textura. Cuando el juego usa lo que está
dibujando como textura (el menú de Halo 2, el resplandor), se le daba el primer
cuadro de esa dirección, congelado; ahora, lo dibujado hasta ese momento, como
h2nx. Las pruebas de visibilidad (destellos) se miden de verdad, y el juego
consigue los 4 KB de los primeros 16 MB donde se anotan.

v0.22.3: vigía de Halo 2 (`source/halo2_vigia.inc`). El tranvía de Cairo Station
se borraba al arrancar; todavía no se sabe quién lo pide. Se anota en
`borrados.txt` y, mientras, el tranvía en marcha no se borra (parche).

v0.20.66: rutinas hechas a mano (`source/cpu.c`, `k_vec`; `tools/rutinas.c`). En los
segundos lentos de Max Payne el perfil es plano, pero la mitad de lo que sale arriba
son funciones chicas de cuentas a las que se llama millones de veces. Al decodificar
se reconocen por la huella de sus bytes (sin las direcciones que cambian de un juego
a otro) y quedan como una sola instrucción; el JIT llama con `bl` a la rutina, que
está al principio del búfer. Las rutinas se escriben en C y se compilan aparte con
los registros del JIT prohibidos (`tools/rutinas.sh` deja el código máquina en
`source/cpu_rut.inc`), así que llamarlas no guarda nada. Dan lo mismo que el x87 a 53
bits, bit por bit: el producto de dos `float` cabe exacto en un `double`, y entonces
multiplicar y sumar de una vez (fma) redondea igual que por separado. Si una página no
tiene acceso directo o las zonas se enciman, devuelven "no" sin tocar nada y siguen
las instrucciones del juego. Para otro juego: buscar en su `perfil.txt` las funciones
que pesan, y una entrada más en la tabla. En el repo no hay código de ningún juego,
solo las huellas. `tests/rutinas_test.c` las compara con las mismas cuentas en C.

v0.20.67: el chip de sonido a su ritmo (`source/apu/apu.c`, `adelanta` y `ya_hecho`;
`source/sound.c`, `falta`). Los cuadros del chip tocaban con la hora del juego, que va
atrasada si el procesador no llega. Ahora la salida dice cuántas muestras le faltan
para no quedarse sin sonido, y si al juego todavía no le toca un cuadro, el chip lo
hace igual (`g_extra` cuenta los que lleva de más). Cuando el juego recupera un atraso
de golpe, los que ya se hicieron se dejan pasar si a la salida le sobra. Con la hora
del juego quieta 0,2 s el chip para también. El contador de muestras (XGSCNT) cuenta
los de más, y nunca va hacia atrás. `apu_calla` lo detiene antes de soltar la RAM al
cambiar de juego. `tests/ritmo_test.c`: un tono de 440 Hz con el juego al 100, 70 y
50 % y con parones de 120 ms sale sin un solo empalme; con lo de antes, al 70 %, todo
el tiempo torcido.

v0.20.68: chasquidos y picos (`source/apu/vp/vp.c`). 1) `voice_take`: una voz que el
juego tiene agarrada (VOICE_LOCK) se dejaba para el cuadro siguiente sin esperar nada,
porque aquí `apu_out_queued` siempre es 0; ahora se la espera hasta 0,4 ms. 2) `limita`:
la suma de las voces pasaba por un recorte a ±1; ahora un limitador que ve 2,7 ms hacia
adelante. 3) El volumen se acerca al nuevo (`VOL_PASO`) y cambia muestra por muestra. 4)
Una voz que se acaba a medio cuadro mezcla lo que alcanzó a sonar.
`tests/chasquidos_test.c` mide lo que no son los tonos que se tocan.

v0.20.69: la capa de video del NV2A (PVIDEO 8700-8958; `source/hw.c`, `ovl_imagen`;
`source/nv2a_sw.c`, `sw_video`). XMVDecoder_Play (XDK) decodifica en dos superficies
YUY2 y las muestra con D3DDevice_UpdateOverlay, sin un solo Present. Cada escritura de
NV_PVIDEO_BUFFER toma la dirección, el tamaño y el lugar de los registros; si el juego
no terminó un cuadro en los últimos 100 ms, la imagen se dibuja en la pantalla que
muestra PCRTC y sale como un cuadro; si los está terminando, va encima de cada uno. Una
imagen que no cambia en 1 s ya no se pone. Falta la clave de color (FORMAT bit 20): se
pone encima siempre. El reloj automático: `reloj_auto` (`source/resauto.c`).

v0.20.70: movs y stos sin rep en el JIT (`emit_cad_run`, `source/cpu_jit.inc`): hasta
12 seguidas con una sola mirada a las páginas de origen y destino (`fslow`: esta o la
que sigue; si solo es la que sigue y no se llega a ella, también vale). DF, una página
que no está o una con código traducido van por `string_op`, una por una, así que una
falla deja los registros como en la consola. `tests/movs_test.c` las compara con el
intérprete. En GTA San Andreas eran el 24 % del tiempo de las partes lentas (25E264).

v0.20.71: el borde de las superficies (GTA: San Andreas, captura de la calle sacada del anillo del push buffer). (1) D3D suma
0.53125 a cada vértice y el NV2A, con 4 bits de fracción, lo toma como 0.5: `bind_draw_state` corre todo 10/256 de píxel
(viewport un píxel más grande, `XBOXNX_MEDIO_PX=0` lo quita); antes, 1119 puntos sin pintar en un rectángulo de 640x480.
(2) `puntas` (`source/gpu_vk.c`): las tiras y lazos de líneas opacos pintan también el punto donde empieza cada línea: el marco de
32x32 quedaba abierto en (0,0). (3) `tex_one` (`source/vk/vkr.c`): lo dibujado y leído como X8R8G8B8, R5G6B5 o X1R5G5B5 tiene alfa 1.
(4) `pk_build`: los volúmenes de sombra (esténcil que suma o resta, sin escribir profundidad) se miran enteros y no por muestras.
Prueba: `bordes` en `tests/vk_e2e_test.c`.

v0.20.72: los idiomas (`source/idioma.c`, `idiomas/textos.txt` -> `tools/idiomas.py` -> `source/idioma_textos.h`). El español del código
es la clave. `gfx_text` y las demás traducen lo que les llega entero; lo que se arma con snprintf lleva `TR("...")`. `g_traduce` es débil:
sin `idioma.c`, las pruebas quedan en español. Un texto traducido que no cabe baja hasta un 25 % de tamaño antes de cortarse. Los
registros siguen en español. `tests/idioma_test.c`; `PREVIEW_IDIOMA=1 PREVIEW_FALTA=1` en `tools/preview.c` lista lo que falta.

v0.20.73: el JIT otra vez, con el perfil de la 0.20.72 (GTA, 1483 dibujos por cuadro: 60% del tiempo en código traducido). Rutinas 20-22 de
`tools/rutinas.c`: D3DXMatrixMultiply (x87, en double: (a0 b0 + a2 b2) + (a1 b1 + a3 b3)) y las dos XGMatrixMultiply de SSE, que solo cambian en lo que
dejan en eax; los tres argumentos salen de la pila, y con las zonas encimadas a medias va el código del juego. Flags: `fl_pasa` y `is_grp3` en `fl_info`
(movs/stos, leave, xchg, not, neg, mul, bt, shld... caían en "lo que no se conoce lee todo"; div e idiv siguen ahí, porque pueden detenerse con todo a la vista).
`pc_writes` dice qué registro cambia cada una de esas: los punteros guardados (hp) ya no se pierden en medio del bloque. `emit_cad_run`: lo lento va en
`emit_cads`, tras el bloque. Limpiador: push sin pasar por w9, `add x13, x27, w9, uxtw` + una carga en una sola, uxtb + tst. En el camino rápido de los
bloques calientes de GTA: de 3.54 a 3.18 ARM por cada x86, sin contar las matrices. Hilos: se avisa sin el candado puesto (`q_wake_consumer`, `pb_kick`).

v0.20.74: texturas HD (`source/hd.c`, sin nada de la gráfica: entran y salen píxeles; `tests/hd_test.c`). La clave es la huella de `texture_for`
(contenido, paleta, formato y tamaño); la grande vive en la caché de vkr con esa clave ^ `HD_SAL`, así que la original deja de usarse y se suelta sola.
`hd_pide` espera 20 cuadros con la misma clave antes de pedirla (las que cambian seguido no se piden) y no toca las lineales, cubos, volúmenes ni las de
signo. En el hilo (prioridad 0x3B, núcleos 1 y 2): PNG del paquete, o agrandar al doble (al cuádruple hasta 128x128) con 12 puntos y un filtro que sigue
los bordes (la idea de EASU), realce sin pasarse de los vecinos (CAS) y un grano tan fuerte como lo rugoso que ya es; después BC7 en modo 6 con sus
niveles. Una textura de 256x256 agrandada ocupa lo mismo que antes sin comprimir. Filtro: `shaders/present_hd.frag`, otro pipeline del paso final
(`vkr_set_filter`); apagado, el de siempre. Replay: `HD="1,545400A4,carpeta"` y `XBOXNX_HD_YA=1`.

v0.20.75: GTA: San Andreas copia la pantalla (lineal, 0x1E) a una superficie con swizzle de 1024x512 y la mezcla con ella misma: el tinte
(sumando, dos pasadas; se queda), el suavizado (dos tiras de pantalla entera con alfa 60/255, corridas 1,6 y 3,2 puntos) y el aire caliente (180
cuadritos de 47x18). `s_copia`/`es_copia` en `source/gpu_vk.c`: esa superficie va a la escala de la pantalla (`vkr_offscreen_use` con escala -1).
`aire_caliente()` salta los dos últimos si `g_gpu_sin_aire` (títulos 5454xxxx y sin `aire_caliente=1`); cuántas veces, en resumen.txt. Replay:
`SIN_AIRE=1`. El filtro perdió el relieve (un halo que seguía a las siluetas). Reloj: si tras bajarlo por clkrst vuelve a estar alto, `oc_cpu`
(`source/clocks.c`) lo pide por `hoc:clk` o `sys:clk`, orden 8 (SetOverride: módulo 0, Hz; 0 lo quita); que el servicio existe se sabe como en su propio
cliente, con `smRegisterService`, y solo vale "ya registrado" (pedir uno que no está no vuelve). Con 4 segundos alto igual: `clocks_otro`. HD: `hd_reposo`,
un sexto del tiempo con hasta 3 s ahorrados, y cola de 12. Prueba: `tests/hd_test.c`.

v0.20.76 (Doom 3, 41560020). (1) Una instrucción entre dos páginas de 4 KB no cabía en ningún bloque: `get_block` cortaba antes de ella, y ahí quedaba un
bloque vacío, de los que corre `step`: dos vueltas por `run_blocks` y una interpretada cada vez. En Doom 3, `mov eax, [ecx+1034h]` en 17FFD, dentro del
bucle del montón del juego: 84 % del tiempo al cargar fuera del código traducido. `parte_cruza` (`source/cpu.c`) la pone de última, con la otra página en
`pag[]` (como las funciones metidas). `CPU_SIN_PARTIR=1`, como antes. Pruebas: `CPU_CRUZA=k` en `tests/cpu_diff.c` (el código, a k bytes del final de la
página) y funciones partidas en `tests/vueltas_test.c`. (2) `uber_waits` (`source/vk/vkr.c`): tope por cuadro, en píxeles, a lo que se dibuja con el shader
que interpreta los combinadores mientras compila el suyo; las pasadas que solo suman luz, menos. Si se deja una que escribe la alfa, también la que suma por
esa alfa. `XBOXNX_UBER=0`. (3) `sin_color`: sin máscara de color (o mezcla 0/1) y sin nada que descarte, pipeline sin fragment shader (key[8] = 2).
`XBOXNX_SIN_COLOR=0`. (4) `dando_vueltas` (`source/kps.c`): con más de un KfLowerIrql por microsegundo y casi sin dibujar, el reloj del juego sigue al de verdad.

v0.20.77 (Doom 3 con la 0.20.76: 30.0 FPS fijos 8 minutos, cargar 11 s en vez de 43). (1) `rafaga` (`source/gpu_vk.c`): más de 2000 dibujos en un cuadro
cuando el anterior tenía menos de 300; los que siguen, a 640x480 hasta que bajen de 1000 o pasen 4 s, y no otra vez en 300 cuadros. Una muestra de esos
dibujos va a vulkan.txt («de golpe; algunos»). (2) `uber_waits`: el tope eran 3 millones de píxeles y en la consola 1.2 s; ahora 512K, pesados por etapas de
combinador y texturas (de 13). (3) `pregunta_ns` (`source/kps.c`): el tiempo entre dos `kps_idle_skip` seguidos (menos de 80 µs) cuenta como libre para
`reloj_auto`. resumen.txt: «Esperando a preguntas», y cómo terminan.

v0.20.78: `reloj_gpu` (`source/resauto.c`): el escalón más bajo con el que el cuadro ocupa menos del 60 % de lo que dura; con más del 75 %, al último de una
vez. Solo baja si la resolución ya está en su tope (`max_auto` en `source/main.c`: con el reloj automático, `RES_PANTALLA`, no más). Escalones en
`clocks_escalones_gpu`: 307, 384, 460 y 614 en la mano, 460, 614, 768 y 844 en la base, y el último es lo que haya al máximo (con un perfil de sys-clk más
alto, ese). Por encima de lo pedido: `oc_pide(1, Hz)`, como el procesador. El registro de Doom 3 con la 0.20.76 estaba en la mano, a 1080 líneas y 768 MHz.

v0.20.79: juegos desde USB. `source/usbms` es libusbhsfs (qué cambia: su LEEME.md); `source/memusb.c` busca las ISO (en anchura, hasta 3 carpetas, 400 como
mucho, las que suenan a juegos antes) y le pone un número a cada conexión (`memusb_sello`). En `source/disc.c`, una ISO de USB recuerda su ruta y ese número
(`XDisc.sello`): si cambió, lo abierto ni se toca (ni se cierra: el volumen ya se soltó) y `lee_usb` espera a que `memusb_busca` encuentre la misma ruta con el
mismo tamaño, la abre y repite la lectura. Dormir la consola es eso mismo. El aviso lo dibuja `usb_vuelta` (`source/main.c`), desde dentro de la lectura si leía
el hilo principal. Con FatFs, un salto dentro de un archivo recorría su cadena en la FAT desde el principio (4 GB en FAT32: 1024 lecturas de un sector); ahora,
la lista de tramos al abrir, leída de 32 KB en 32 KB. Probado en qemu con imágenes de mkfs.vfat y mkfs.exfat y el archivo en 480 tramos.

v0.20.80: apariencias. Los `C_*` de `source/ui.c` salen de `k_temas` (`ui_tema`); la retro cambia además el fondo (`paisaje`, se dibuja una vez y se copia) y
la biblioteca (`draw_rueda`; `rueda_d` es la distancia al frente, y con más de `UI_RUEDA` juegos da la vuelta). `rueda_gira` (`source/main.c`) mueve
`UiState.rueda` hacia el elegido con la mitad del camino cada 52 ms. Es un diseño propio: no se parece al menú del Xbox, que es de Microsoft.

v0.20.81: `source/fondo.c`: lo quieto de cada fondo se calcula una vez (con ruido de medio paso, para que no se vean franjas) y cada cuadro se copia y se le
suma lo que se mueve; las cintas (`cintas`) van a mitad de resolución, con una trama de 2x2 para el redondeo. La imagen del usuario: stb_image, el giro del Exif,
recorte a 1280x720 promediando, y una copia lista en `fondo_listo.bin`. Desde la página (`POST /fondo`) llega ya recortada por el navegador, y solo se guarda si
empieza como un JPG o PNG. Animaciones (`struct A` de `source/ui.c`): `UiState.ms` es el reloj y 0 es «todo en su sitio»; solo lo pone `presenta` (`source/main.c`), no
los dibujos de las cargas. Al cambiar de pantalla se copia el búfer, que todavía tiene la anterior, y se mezcla 190 ms. `anima_toca` pide otro cuadro si algo se
movió (`ui_mueve`) o, cada 33 ms, si el fondo está vivo (`ambiente`).
