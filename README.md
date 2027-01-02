# XboxNX

Emulador de **Xbox original** (la primera, de 2001) para **Nintendo Switch**. Es
nativo: un homebrew `.nro`, sin Android. Está escrito en C y es software libre
(GPL-3.0-or-later).

Está en desarrollo. **Halo 2** es el juego con el que más se prueba. También se han
jugado Max Payne, Conker, Shaolin Monks, Need for Speed: Underground, Burnout Revenge y
otros, que todavía pueden tener fallos; el resto puede no arrancar, verse mal o cerrarse. No incluye
juegos ni nada de Microsoft: necesitas tus propias imágenes de disco.

**[Descargar la última versión](../../releases/latest)** · [Cambios](CHANGELOG.md) · [Historial técnico](docs/HISTORIAL.md)


## Capturas

| | |
|---|---|
| ![Tus juegos](docs/capturas/biblioteca.png) Tus juegos | ![Menú: General](docs/capturas/menu_general.png) Menú: General |
| ![Apariencia retro](docs/capturas/retro.png) La otra apariencia: Retro | ![Menú: Red](docs/capturas/menu_red.png) Menú: Red |
| ![Menú: Pantalla](docs/capturas/menu_pantalla.png) Menú: Pantalla | ![Versiones](docs/capturas/versiones.png) Actualizar desde la consola |
| ![Pasar juegos por Wi-Fi](docs/capturas/pasar_juegos.png) Pasar juegos por Wi-Fi | |

Dibujadas en una PC con el mismo código del programa; los juegos son de ejemplo.

## Qué hace

- **Procesador:** traduce el código x86 del Xbox a ARM64 mientras se juega (JIT propio, con x87, MMX y SSE).
- **Gráficos:** Vulkan (NVK) u OpenGL, con los vertex programs y los register combiners del juego en la gráfica de la Switch. Texturas HD (agrandadas por XboxNX o de [un paquete tuyo](docs/TEXTURAS_HD.md)), nítidas a lo lejos, y un filtro para la imagen. Resolución automática: 720p en la mano y 1080p en la base, y por encima (bordes suaves) cuando sobra, según lo que aguante la gráfica.
- **Sonido:** el chip de audio del Xbox, con sus voces y efectos, en otro núcleo.
- **Disco duro del Xbox:** carpetas normales en la SD, con tus partidas.
- **Juegos en la SD o en una memoria USB**, sin copiarlos.
- **Red:** System Link por Wi-Fi e Insignia (Xbox Live). Probado con Halo 2 entre dos consolas.
- **En tu idioma:** español, inglés, portugués, francés, italiano y alemán, según el de la Switch. *(Available in English: it follows your console's language.)*
- **Menú sobre el juego**, idioma, región, 16:9, brillo, contraste, gamma y contador de FPS.

### Velocidad

Halo 2 en una Switch OLED con CPU a 1963 MHz, memoria a 1600 MHz y GPU a 768 MHz:
**entre 26 y 30 FPS en combate**, con bajadas a unos 19–24 en los momentos más
cargados. Son relojes por encima de los de fábrica; con los normales irá más lento.

El procesador y la gráfica suben solos cuando hace falta: si al juego le sobra, XboxNX
baja la velocidad de los dos poco a poco (menos calor, menos ventilador y más batería),
también si usas sys-clk u Horizon OC. En la mano se dibuja a 720 líneas, las de la
pantalla, y en la base a 1080. Se ve y se apaga en Menú → Sistema → Procesador y gráfica.

## Instalar

Hace falta una Switch con Atmosphère y el Homebrew Menu.

1. Descarga **`XboxNX_vulkan.nro`** de [Releases](../../releases/latest) y cópialo a `sd:/switch/`.
2. Copia la ISO de tu juego (`.iso` o `.xiso`) a `sd:/xbox/`. Si la SD es FAT32, pártela en `juego.1.iso`, `juego.2.iso`... También puedes dejarla en [una memoria USB](#jugar-desde-una-memoria-usb) o pasarla [por Wi-Fi](#pasar-juegos-por-wi-fi).
3. Abre el Homebrew Menu **manteniendo R al abrir un juego** (no desde el Álbum: ahí no alcanza la memoria) y entra a XboxNX.
4. Elige el juego y pulsa **A**.

**No hace falta ningún otro archivo**: el `.nro` trae todo, y Vulkan viene encendido. La carpeta `sd:/switch/XboxNX/` la
crea XboxNX. Las primeras partidas dan más tirones, mientras se preparan los efectos de cada escena; después quedan guardados.

`XboxNX.nro` es la versión solo con OpenGL, por si la de Vulkan falla.

### Jugar desde una memoria USB

Conecta la memoria o el disco a la base, o al puerto USB-C de la consola con un adaptador OTG.
Las ISO que tenga salen en la biblioteca con la marca **USB**, y se juegan sin copiarlas.

- FAT32, exFAT o NTFS. Las ISO, en cualquier carpeta (hasta tres adentro). En FAT32, las de más de 4 GB van partidas, como en la SD.
- XboxNX solo la lee. Tus partidas se guardan en la SD.
- Si se desconecta o la consola se duerme, el juego espera a que vuelva y sigue donde iba.
- Un disco duro grande puede pedir más corriente de la que da la consola sola: en ese caso, por la base o con un hub con su propio cargador.

### Pasar juegos por Wi-Fi

1. En la biblioteca: **+ y −** → **General** → **Pasar juegos por Wi-Fi** (si no hay ningún juego, basta **A**).
2. Con el teléfono, en el mismo Wi-Fi, escanea el código QR de la pantalla y se abre la página. En la computadora, abre el navegador y escribe la dirección que sale al lado, por ejemplo `192.168.1.7:8080`.
3. Elige tus ISO. Al terminar, **B** en la consola, y ya están en la biblioteca.

**De una Switch a otra**, sin computadora: abre esa misma pantalla en las dos (con XboxNX 0.20.38 o más nueva). En la que tiene
el juego pulsa **A**, elige la otra consola y el juego, y **A** otra vez. Se encuentran solas; si tu Wi-Fi no deja que se vean, con **X**
escribes la dirección que sale en la otra. Es para tus propias copias de tus discos.

**Un `.zip` o `.7z` también sirve:** la consola le saca la ISO y lo borra. Hace falta espacio para los dos mientras tanto, y un
`.7z` tarda bastante más que un `.zip`. Con contraseña, en partes o en `.rar`, no.

Si se corta, vuelve a elegir el mismo archivo y sigue donde iba (con la página abierta, sigue sola). En una tarjeta FAT32
los juegos de más de 4 GB se guardan solos en partes. También hay **FTP** en el puerto 5000, sin usuario ni clave.
La consola solo atiende la red con esa pantalla abierta, solo acepta `.iso`, `.xiso`, `.zip` y `.7z`, y solo escribe en `sd:/xbox`;
quien esté en tu Wi-Fi puede entrar a esa página, así que úsala en una red de confianza.

### Actualizar o volver a otra versión

En la biblioteca pulsa **−** (o toca **Versiones**, abajo): salen las versiones publicadas aquí, y si hay una nueva el botón se pone verde. Elige una, **A** y otra vez **A** para confirmar; al terminar, XboxNX **se vuelve a abrir solo** con la versión nueva. Hace falta Internet en la consola. La versión que tenías queda al lado, con `.anterior` al final del nombre. Las de antes de la 0.20.16 no traen esta pantalla: para volver desde una de esas, copia el `.nro` a mano.

## Controles

| Xbox | Switch |
|---|---|
| A / B / X / Y | B / A / Y / X (la misma posición) |
| Negro / Blanco | R / L |
| Gatillos | ZL / ZR |
| Start / Back | + / − |
| Sticks y cruceta | iguales |

**Hasta cuatro jugadores.** Cada control es el jugador que marca su luz: Joy-Con (el par), Pro, o los de otras consolas que tu Switch acepte (por ejemplo con Mission Control). Se conectan y se quitan con el juego abierto. Los Joy-Con puestos en la consola y el control 1 son el mismo jugador. Para cambiar el orden: botón HOME, Controles. **Menú → Controles** dice quién tiene cuál.

| Mientras se juega | |
|---|---|
| **− y + juntos** | menú (pausa el juego) |

Todos los demás botones son del juego. Si quieres los atajos de antes (**L3 y R3 juntos** para ver el registro del emulador y **− y L3** para capturar un cuadro), se activan en **Menú → General → Datos al apretar L3 y R3**; vienen apagados.

En la biblioteca: **A** (o tocar el juego elegido) lo arranca de una vez, **Y** buscar juegos, **−** versiones, **+ y − juntos** configuración, **+** salir. En todas las
pantallas, los botones de la barra de abajo también se tocan.

## El menú

Es el mismo dentro del juego y en la biblioteca, con **+ y −** juntos. También se toca.

- **General:** en la biblioteca, pasar juegos por Wi-Fi, **apariencia** (Moderna, o Retro: los juegos en una rueda), **fondo** (cuatro, o [tu imagen](#tu-imagen-de-fondo)), idioma de XboxNX, idioma y región del Xbox, actualizar, datos del juego elegido, pruebas de la consola e invitar un cafecito; en el juego, seguir, **mandar captura de lo que se ve** (si configuraste tu GitHub), **datos al tocar la pantalla** y **al apretar los dos sticks** (vienen en No: al jugar no hacen nada), **límite de FPS de ese juego** (según el juego, no, o 30), ver el registro y detener. Con un archivo `avanzado.txt` vacío en `switch/XboxNX` aparecen además la velocidad del reloj, el traductor y el núcleo de los gráficos; no hacen falta y mal puestos vuelven lento cualquier juego.
- **Controles:** qué control tiene cada jugador, qué botón es cuál, y la **vibración**: No, Suave, Normal o Fuerte (al cambiarla, el control da un toque). Si no vibra nada, mira que esté encendida en la configuración de la consola. También **Halo 2: agacharse caminando** (viene en Sí): el juego ignora el joystick apretado si vas a más de media velocidad, y con esto lo toma igual. Mantenlo apretado para seguir agachado. Cambiar los botones está pendiente.
- **Pantalla:** resolución, **texturas** (como en el Xbox, nítidas a lo lejos, HD, o HD guardando las del juego para [hacer un paquete](docs/TEXTURAS_HD.md)), **filtro de imagen** (no, natural o fuerte), Vulkan, formato, saltar cuadros, FPS, brillo, contraste, saturación y gamma.
- **Sistema:** la velocidad del procesador y de la gráfica: automática (sube al máximo solo si el juego lo necesita) o siempre al máximo.
- **Audio:** encender o apagar el sonido, y qué hace si el juego va lento: seguir normal (como en un Xbox) o ir lento con la imagen.
- **Red:** apagada, System Link o Insignia, cómo va la conexión, y **Preparar Insignia, paso a paso**.
- **Sistema:** idioma, región, EEPROM, vértices en la gráfica, versión, enviar los registros a tu GitHub, capturar un cuadro y guardar un volcado para depurar.

### Tu imagen de fondo

- **Desde el teléfono o la computadora:** Menú → General → **Pasar juegos por Wi-Fi**, abre la página y toca **Mandar una imagen**. Se recorta ahí mismo y queda puesta.
- **En la SD:** copia un JPG o PNG a `sd:/switch/XboxNX/fondos/` y elígelo en Menú → General → **Fondo**.

Se oscurece un poco para que se lean las letras.

## Red

En el menú, pestaña **Red**. Vale al volver a abrir el juego.

### System Link

Para jugar entre consolas cercanas. **No pide cuenta, EEPROM ni Insignia**, y no hay que
preparar nada:

1. En cada consola: **− y +** → **Red** → **Red del Xbox: System Link (Wi-Fi)**.
2. Vuelve a abrir el juego.
3. Dentro del juego, entra a su opción de System Link.

Todas en el mismo Wi-Fi, con el mismo juego y la misma opción en **Red**: con Insignia, Halo 2 va
en la versión 1.5, y en System Link, en la del disco, y así no se ven entre ellas.

Usa el mismo formato que [h2nx](https://github.com/dukeflywalker/h2nx) (tramas en UDP, puerto 30740).

### Insignia (Xbox Live)

[Insignia](https://insignia.live) es el reemplazo gratis de Xbox Live para la Xbox
original. Cada persona usa **su propia consola y su propia cuenta**: XboxNX no trae
ninguna. Se crean una vez en una computadora, con xemu, y se pasan a la Switch.

**[Guía paso a paso](docs/INSIGNIA.md)**, y la misma dentro de XboxNX: en la biblioteca,
**+ y −** → **Red** → **Preparar Insignia, paso a paso**.

- **Halo 2 tiene que ser la versión 1.5.** Insignia la exige y la reparte: al entrar a Xbox Live, acepta la actualización. Tu ISO queda igual.
- **Tus partidas son las mismas con Insignia encendido o apagado.** La cuenta y lo que baja Xbox Live van aparte (`hdd_live`).
- **No compartas la carpeta `sd:/switch/XboxNX/`** ni sus archivos de Insignia: son tu consola y tu cuenta. Para pasarle XboxNX a alguien, basta el `.nro`.

## Archivos en la SD

Todo queda en `sd:/switch/XboxNX/`:

| Archivo | Para qué |
|---|---|
| `ajustes.txt` | tus ajustes |
| `hdd/` | el disco duro del Xbox, con **tus partidas guardadas** |
| `hdd_live/` | lo de Insignia: la cuenta y las actualizaciones |
| `hdd_otras/` | si un juego tenía dos avances distintos, el que no se está usando (se cambia en el menú, General → Avance guardado) |
| `resumen.txt` | cada 30 s: FPS, en qué se va el tiempo y cada tirón con lo que se hacía en ese momento; al salir, por qué terminó |
| `perfil.txt` | qué partes del juego gastan más |
| `perfil_gpu.txt` | en qué se va el tiempo del hilo que dibuja |
| `fondos/` | tus imágenes de fondo (`fondo_listo.bin` es la elegida, ya a la medida) |
| `red.txt` | qué pasó con la red |
| `usb.txt` | el último juego desde una memoria USB: qué tan rápido se leyó |
| `cierre.txt`, `caja_negra.txt` | qué hacía si se cerró |
| `salida.txt` | al salir con +: si la memoria quedó limpia para volver al menú homebrew |
| `vulkan.txt`, `vulkan_anterior.txt` | lo que dijo la gráfica, ahora y la vez anterior: si se cayó, por qué, y cuánta memoria usa |
| `github_token.txt` | lo pones tú: para mandar los registros solos (abajo) |
| `por_enviar.txt`, `enviados.txt` | lo que falta mandar, y qué se mandó ya |
| `diagnostico.txt` | con cualquier juego menos Halo 2: qué pide que falte, y en qué estaba si se detiene o no muestra imagen |

Para probar sin alguna parte, crea un archivo vacío con ese nombre: `jit_simple.txt`,
`sin_fastmem.txt`, `sin_vertices_gpu.txt`, `sin_precompilar.txt`, `sin_perfil_gpu.txt`,
`sin_guardar_modelos.txt`, `sin_parches.txt`, `sin_usb.txt`.

### Mandar los registros solos a tu GitHub

Opcional. Sin `github_token.txt` no se manda nada a ningún lado.

1. Crea un repositorio **privado** llamado `XboxNX-registros`: [página ya llenada](https://github.com/new?name=XboxNX-registros&visibility=private).
2. Crea un token limitado: [página ya llenada](https://github.com/settings/personal-access-tokens/new?name=XboxNX&description=Registros+de+XboxNX&contents=write&expires_in=365). En *Repository access*, elige *Only select repositories* y marca solo `XboxNX-registros`. El permiso es *Contents: Read and write*.
3. Guárdalo solo, en una línea, en `sd:/switch/XboxNX/github_token.txt`.

XboxNX manda lo que haya cambiado al abrirse (lo que dejó la vez anterior, también si se
cerró por un error), cuando un juego se detiene, y al pedirlo en el menú, pestaña
**Sistema**. Si no hay red, sale la próxima vez.

En el repositorio queda **solo lo último**: cada envío reemplaza al anterior, sin historia.

Van los registros de texto de la tabla de arriba, en `registros.txt`, y la última captura de
un cuadro si haces una (**Menú → General → Mandar captura de lo que se ve**). Son unos 20 MB: va en
pedazos, y si se corta sigue la próxima vez que abras XboxNX. La captura lleva la RAM del
juego: en los que usan Xbox Live, **con Insignia encendido no se manda**, y en los demás se
borran antes las claves, el número de serie y la dirección de red de la consola. **Nunca** van la EEPROM, las claves, la
cuenta, los volcados enteros, las partidas ni la ISO; en `red.txt` se tapa la mitad de cada
dirección IP. Si el repositorio es público no se manda nada, y los tokens clásicos
(`ghp_...`), que abren toda la cuenta, no se aceptan. No le pases el token a nadie.

## Si algo falla

Abre un [issue](../../issues) con el juego, qué estabas haciendo, una foto y
`resumen.txt` (y `cierre.txt` o `red.txt` si toca). Mándalos antes de abrir otro
juego, porque se empiezan de nuevo. **No subas** la EEPROM, las claves, la cuenta ni volcados.

## Cómo funciona

El programa del juego corre tal cual. XboxNX hace de consola a su alrededor:

```
ISO ─► cargador ─► RAM del Xbox (64 MB) ◄─► JIT x86 → ARM64        núcleo 0
                          ▲                      │
                          │              kernel del Xbox (propio)
                          │                      │ registros del hardware
             ┌────────────┼──────────┬───────────┼────────────┐
          NV2A (GPU)   APU (audio)  USB (mandos)  NIC (red)   disco
        push buffer        │                       │
        núcleo 1 o 2    núcleo 1 o 2            Wi-Fi / Insignia
             │
        Vulkan / OpenGL ─► pantalla
```

| Parte | Código | Qué hace |
|---|---|---|
| Juego | `disc.c`, `xbe.c`, `game.c`, `loader.c` | lee la ISO y el XBE, y lo pone en memoria |
| Memoria | `vm.c`, `vm_flat.inc` | páginas del Xbox, y un bloque de 4 GB para que el JIT llegue con una sola instrucción |
| CPU | `cpu.c`, `cpu_fp.inc` | intérprete, para lo raro y como referencia de las pruebas |
| JIT | `cpu_jit*.inc` | bloques a ARM64 con registros, flags y x87 en los de la Switch |
| Kernel | `k*.c`, `kextra.inc` | hilos, memoria, archivos, tiempo, EEPROM y criptografía: 296 de 337 funciones, escritas de cero |
| Hardware | `hw.c`, `aci.c`, `usb/` | registros, interrupciones, vblank, mandos |
| Gráficos | `nv2a_sw.c`, `gpu.c`, `gpu_vk.c`, `vk/`, `vsh*` | del push buffer a la gráfica; los vertex programs pasan a SPIR-V o GLSL |
| Sonido | `apu/`, `sound.c` | voces, DSP y salida |
| Red | `net.c` | tarjeta de red, enlace por Wi-Fi y enrutador a Internet |
| Pasar juegos | `recibir.c`, `web/pasar.html`, `mandar.c`, `descomprime.c` | la página y el FTP que reciben las ISO por Wi-Fi (o les sacan la ISO a un .zip o .7z), y mandarlas a otra Switch |
| Pantallas | `main.c`, `ui.c`, `gfx.c` | biblioteca, menú y diagnóstico |

El tiempo del juego es virtual y no pasa del ritmo de un Xbox: si una escena pesa,
recupera hasta 0,15 s en las siguientes.

## Compilar

GitHub Actions compila y prueba cada cambio, y publica la versión cuando llega a
`main` y pasan todas las pruebas. A mano, con devkitPro (`switch-dev`, `switch-mesa`,
`switch-libdrm_nouveau`, `switch-curl`, y `switch-ntfs-3g` para leer memorias USB en NTFS):

```
make                                      # OpenGL
make NVK_SDK=/ruta/portlibs/switch        # Vulkan, con el SDK de mesa-switch
```

Las pruebas corren en una PC: el intérprete contra Unicorn, el JIT contra el
intérprete con qemu, el kernel, la red y los gráficos (`tests/`,
`.github/workflows/build.yml`). `tools/replay.c` repite en la PC un cuadro capturado.

## Pendiente

- 30 FPS fijos en todos los juegos.
- Más juegos: cada uno nuevo pide sus arreglos.
- Las sombras de un foco sobre el escenario (Shaolin Monks).
- Probar la red con más juegos y con más de dos consolas.
- La causa real de que el tranvía de Cairo Station se borre (hoy hay un parche).
- Cambiar botones y chat de voz.

## Invitar un cafecito

XboxNX es gratis y así se queda. Si te sirve y quieres ayudar a que siga mejorando:

**PayPal:** [paypal.me/linkinterk1](https://paypal.me/linkinterk1)

| Moneda | Red | Dirección |
|---|---|---|
| Bitcoin | Bitcoin | `1JaV1n6UZYsdRowqVLY2mrVENBzve69izt` |
| USDT | Solana | `7rEtGdDffHimQ8BM6ZGbniDWTenNDZJ347sqebpXGaZs` |
| USDC | Solana | `7rEtGdDffHimQ8BM6ZGbniDWTenNDZJ347sqebpXGaZs` |

Manda cada moneda solo por su red: por otra se pierde. En la consola están los códigos
para escanear, en Menú → General → Invitar un cafecito. XboxNX lo recuerda una sola vez,
y nunca mientras juegas.

## Créditos y licencia

GPL-3.0-or-later (ver [COPYING](COPYING)). XboxNX se apoya en el trabajo de:

- [hakuX](https://github.com/rfandango/hakuX) de rfandango (GPL-3.0-or-later), base del port; audio y USB.
- [xemu](https://xemu.app), de donde vienen partes de hakuX, y su DSP56300, de Hatari.
- [Liberation Sans](https://github.com/liberationfonts) (SIL OFL 1.1, ver [licencia](docs/OFL-Liberation.txt)): la letra de reserva para los programas de Xbox Live; formato según [xboxdevwiki](https://xboxdevwiki.net/Xtf).
- [h2nx](https://github.com/dukeflywalker/h2nx) (GPL-3.0) y SSX3NX: el núcleo de Vulkan (`source/vk`, ver [PROVENANCE](source/vk/PROVENANCE.md)).
- xboxrecomp-toolkit, de sp00nz (MIT): la tarjeta de red, el enlace y el enrutador.
- [libusbhsfs](https://github.com/DarkMatterCore/libusbhsfs) de DarkMatterCore (ISC), con [FatFs](http://elm-chan.org/fsw/ff/) de ChaN y [NTFS-3G](https://github.com/tuxera/ntfs-3g) (GPLv2+): las memorias USB (`source/usbms`, ver [qué cambia](source/usbms/LEEME.md)).
- [LZMA SDK](https://github.com/ip7z/7zip) de Igor Pavlov (dominio público, en `source/7z`): leer los .7z.
- `nv2a_vsh_cpu` (dominio público), stb_truetype y stb_image (dominio público o MIT).
- mesa-switch con NVK, devkitPro y libnx.

El ícono es original. Este proyecto no está afiliado con Microsoft, Nintendo ni Insignia.
