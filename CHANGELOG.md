# Cambios

Las versiones publicadas. El detalle técnico está en [docs/HISTORIAL.md](docs/HISTORIAL.md).

## 0.20.81

- **Fondos, y puedes poner el tuyo.** En Menú → General → Fondo: Ondas, Neón, Aurora, Liso o una imagen tuya. Hay dos formas de ponerla:
  - **Desde el teléfono:** en Pasar juegos por Wi-Fi, la página tiene ahora «Mandar una imagen». Llega ya recortada a la pantalla y queda puesta.
  - **En la SD:** un JPG o PNG en `switch/XboxNX/fondos`. Se ajusta sola, también las fotos de teléfono en vertical.
- **Animaciones en las dos apariencias.** Las pantallas pasan de una a otra con un fundido, el menú sube hasta su sitio, lo elegido se desliza, y al pulsar A la portada del juego va al centro y se queda ahí mientras carga.
  - **Moderna:** las tarjetas entran una tras otra, el marco va de una a otra y un destello cruza la elegida.
  - **Retro:** el piso de neón avanza, las estrellas parpadean y de vez en cuando pasa una fugaz. Los juegos entran desde los lados y el elegido flota.
- **Para no gastar de más,** el fondo se queda quieto al medio minuto de no tocar nada, y en la biblioteca el procesador va más lento. Jugando, nada de esto se dibuja. Con `animaciones=0` en `ajustes.txt`, nada se mueve.

*Backgrounds, including your own picture (send it from your phone on the Transfer games page, or put it in `switch/XboxNX/fondos`), and animations for both looks.*

## 0.20.80

- **Dos apariencias para elegir: Moderna y Retro.** En Menú → General → Apariencia. Moderna es la de siempre. Retro es nueva y propia de XboxNX: una noche de neón, con tus juegos en una rueda y el elegido al frente. Con ← y → gira, y con ↑ y ↓ salta de cinco en cinco. También se toca. Los colores cambian en todas las pantallas y en el menú dentro del juego.

*Two looks to choose from in Settings → General → Look: Modern (the usual one) and the new Retro, a neon night with your games on a carousel.*

## 0.20.79

- **Juegos desde una memoria USB.** Conecta una memoria, un disco o un lector de tarjetas al puerto USB-C (con un adaptador OTG) o a los de la base, y las ISO que tenga salen en la biblioteca con la marca **USB**, junto a las de la SD. Se juegan desde ahí, sin copiarlas.
  - Pueden estar en cualquier carpeta, hasta tres adentro. Lo que no sea un juego de Xbox no sale.
  - Sirve con FAT32, exFAT y NTFS. En FAT32, una ISO de más de 4 GB va partida, igual que en la SD.
  - **Se abre solo para leer:** XboxNX no escribe nada en ella. Las partidas guardadas siguen en la SD.
  - Si se desconecta, o si la consola se duerme, el juego espera a que vuelva y sigue donde iba.
- Falta probarlo con más memorias. Si la tuya no aparece, `switch/XboxNX/sin_usb.txt` (vacío) lo apaga todo.

*Play straight from a USB drive: plug a stick, disk or card reader into the USB-C port (OTG adapter) or the dock, and the games on it show up in the library. FAT32, exFAT and NTFS, read only; saves stay on the SD card.*

## 0.20.78

- **La gráfica también baja sola.** El procesador ya lo hacía; la gráfica se quedaba siempre al máximo, aunque un cuadro le ocupara un tercio del tiempo. Ahora usa la velocidad más baja con la que le sobra, y si algo la apura, sube al máximo en un segundo. Menos calor, menos ventilador y más batería. También con sys-clk u Horizon OC, igual que el procesador: un valor temporal que se quita al salir.
- **En modo portátil se dibuja a 720 líneas, las de la pantalla.** Cuando le sobraba, subía a 1080 para suavizar los bordes: más del doble de trabajo para algo que en una pantalla de 720 casi no se nota (y de eso ya se encarga el filtro). En la base, hasta 1080. Si prefieres más, se elige en Menú → Pantalla → Resolución.
- **Menú → Sistema → Procesador y gráfica:** automático o siempre al máximo, y a cuánto van en ese momento.

*The GPU clock is now automatic too, like the CPU: less heat, less fan noise and more battery. In handheld mode games are drawn at the screen's own 720 lines.*

## 0.20.77

- **El menú de Doom 3 sale antes al pulsar Start.** En ese momento, y al entrar a cada nivel, el juego prepara sus materiales dibujándolos todos de golpe: 11000 dibujos en cuatro cuadros, unos encima de otros. A 1080p eran unos 3 segundos de gráfica. Ahora, mientras dura esa ráfaga, se dibuja a la resolución del Xbox, y después vuelve sola a la tuya. Vale para cualquier juego que haga lo mismo.
- **Luces y efectos nuevos:** el tope de la 0.20.76 todavía dejaba cuadros de más de un segundo. Ahora es seis veces más bajo, y cuenta también qué tan complicado es cada efecto.
- **Menos ventilador en juegos como Doom 3.** El juego espera a cada cuadro preguntando miles de veces por segundo si ya toca, y XboxNX contaba eso como trabajo: dejaba el procesador al máximo con un tercio del tiempo libre. Ahora lo cuenta como tiempo libre y baja la velocidad.

*Doom 3's main menu comes up sooner after pressing Start, less stutter the first time a light appears, and lower CPU clocks when a game is only waiting for the next frame.*

## 0.20.76

- **Cargar partidas, mucho más rápido en algunos juegos.** Si una instrucción del juego empezaba en una página de memoria y terminaba en la siguiente, XboxNX la hacía con el método lento, y costaba como cien. Casi nunca importa, pero en Doom 3 caía justo en medio del bucle que más se usa al cargar: la pantalla de carga iba a 3 cuadros por segundo. Ahora va con el resto del código rápido. En la prueba, ese bucle corre 30 veces más rápido. **Vale para todos los juegos.**
- **La primera vez que aparece una luz o un efecto, sin congelarse.** Mientras la gráfica prepara uno nuevo, se dibuja con otro que sirve para todo pero es muy lento. Doom 3 pone una luz encima de otra por toda la pantalla: los primeros cuadros tardaban de 2 a 4 segundos, y una vez la gráfica no volvió en un minuto y cerró el juego. Ahora eso tiene un límite por cuadro: lo que no cabe aparece un momento después.
- **Sombras más livianas para la gráfica.** Los volúmenes que marcan dónde hay sombra no pintan nada, pero se calculaba su color punto por punto. Ya no.
- **Doom 3 abre antes.** Al empezar pregunta por el control millones de veces por segundo y su reloj se atrasaba: unos 13 segundos de pantalla negra que eran menos de dos.

*Much faster level loading in some games (Doom 3's loading screen ran at 3 FPS), no more multi-second freezes the first time a light or effect appears, and lighter shadow volumes.*

## 0.20.75

- **GTA San Andreas, sin el "vapor" alrededor de la gente y de los árboles.** Son dos efectos del propio juego, hechos con copias de la pantalla: el aire caliente (pedacitos de la imagen que se mueven encima de todo) y un suavizado que la dibuja dos veces más, un poco corrida. En una tele de antes casi no se notaban; a 1080p se veían como un reflejo. Ya no se dibujan. Si los quieres de vuelta: `aire_caliente=1` en `switch/XboxNX/ajustes.txt`.
- **GTA San Andreas, más nítido.** Esas copias de la pantalla se guardaban a 640x480 aunque el juego se dibujara a 1080p. Ahora van con la misma resolución, en cualquier juego que haga lo mismo.
- **El filtro de imagen, sin relieve.** Dejaba una orilla más clara o más oscura alrededor de la gente. Quedan los bordes suaves, la nitidez y el color.
- **Menos ventilador: el reloj automático baja también con sys-clk u Horizon OC.** Si tenían el procesador fijo en lo más alto, lo volvían a subir cada vez, y se quedaba al máximo aunque al juego le sobrara. Ahora XboxNX les pide a ellos un valor temporal, el mismo que se elige a mano en su menú, y lo quita al salir. Si no lo aceptan, sigue mandando el tuyo.
- **Las texturas HD gastan mucho menos.** En GTA, que carga texturas nuevas todo el tiempo, ocupaban dos tercios de un núcleo sin parar. Ahora, un sexto como mucho, con una reserva para cuando llegas a un lugar nuevo. Algunas tardan más en aparecer.

*GTA San Andreas: no more "heat haze" ghosting around people and trees, and a sharper picture. The automatic CPU clock now also works alongside sys-clk and Horizon OC (less heat and fan noise), and HD textures use far less CPU.*

## 0.20.74

- **Texturas HD.** XboxNX agranda solo las texturas del juego mientras juegas, en un hilo aparte: bordes lisos, y más detalle en paredes, calles, caras y ropa. En la gráfica ocupan casi lo mismo que antes, porque van comprimidas. Cada una aparece unos segundos después de verla por primera vez. Viene encendido: Menú → Pantalla → Texturas.
- **Paquetes de texturas.** Con **Texturas → HD, y guardar las del juego**, las originales quedan en la SD. Las mejoras en tu computadora con un programa de inteligencia artificial, las copias de vuelta y XboxNX las usa. Paso a paso en [docs/TEXTURAS_HD.md](docs/TEXTURAS_HD.md).
- **Filtro de imagen:** bordes en escalera más suaves, nitidez, relieve y color. No, Natural (como viene) o Fuerte, en Menú → Pantalla. Si la gráfica no alcanza, se apaga solo.
- **Menú → Pantalla:** «Dibujar con Vulkan» y «Pantalla directa» ahora son una sola fila, «Dibujar con».
- Hace falta Vulkan, y abrir XboxNX manteniendo R sobre un juego (desde el Álbum no alcanza la memoria).

*HD textures: XboxNX enlarges the game's textures by itself while you play, and can load your own improved pack ([guide](docs/TEXTURAS_HD.md)). New picture filter: sharper edges, more depth and colour.*

## 0.20.73

- **Menos trabajo para el procesador, en todos los juegos.** En las partes cargadas de GTA San Andreas lo que limita es el procesador, no la gráfica. Cuatro cambios en lo que traduce el código del juego:
  - **Multiplicar matrices**, lo que más hace un juego 3D. En GTA se iba ahí del 8 al 12 % de todo el tiempo. Ahora XboxNX reconoce esas tres funciones de la biblioteca de Microsoft (están en casi todos los juegos) y las hace de una vez, con el mismo resultado bit por bit.
  - **Datos que nadie leía:** antes de una copia, un `neg` o un `leave` se guardaban resultados de la cuenta anterior que no hacían falta.
  - **La misma página de memoria revisada varias veces:** el bloque que manda los dibujos, igual en todos los juegos, pasó de 150 instrucciones a 101.
  - **Copias de más** al llamar a una función, y los caminos que casi nunca se usan, fuera del código rápido.
- **En total,** el código que corre en las partes cargadas de GTA es un 10 % más corto, además de las matrices.
- **El hilo de los dibujos** despertaba al de la gráfica con dos llamadas al sistema. Ahora es una.

*Less CPU work in every game: matrix functions from the Xbox library run natively, and the translated code is about 10% shorter in busy GTA San Andreas scenes.*

## 0.20.72

- **XboxNX en seis idiomas:** español, inglés, portugués, francés, italiano y alemán. Toma solo el de la Switch; con la consola en otro idioma, sale en inglés. Para elegir otro: Menú → General → Idioma de XboxNX. Las pantallas técnicas, fuera del español, salen en inglés.
- **La página para pasar juegos** sale en el idioma del teléfono o de la computadora, y la guía de Insignia también está en inglés.
- **¿Falta tu idioma, o hay algo mal traducido?** Los textos están en [idiomas/textos.txt](idiomas/textos.txt), una línea por texto.

*XboxNX now speaks Spanish, English, Portuguese, French, Italian and German, and follows your Switch's language.*

## 0.20.71

- **GTA San Andreas, los triángulos claros y oscuros del suelo.** La sombra del jugador se dibuja primero en una textura chica, con un marco negro alrededor, y después se pega sobre los triángulos del suelo. El marco quedaba abierto en una esquina, y el color de ese único punto se estiraba por un pedazo entero del suelo. Ahora cierra.
- **La sombra del jugador salía hueca:** solo el contorno. XboxNX leía una transparencia que ese formato de textura no tiene. Arreglado para todo lo que un juego dibuja y después usa como textura.
- **La primera fila y la primera columna de la imagen** se quedaban sin pintar en los efectos de pantalla completa: una línea oscura o con basura arriba y a la izquierda. Ya no. Vale para todos los juegos.
- **Las sombras de los objetos** (postes, palmeras) se dibujan en dos pasadas que tienen que coincidir. Ahora las dos usan siempre los puntos del mismo cuadro.

## 0.20.70

- **GTA San Andreas, las partes cargadas.** El registro mostró que bajaba a 20–25 FPS por el procesador, y que una cuarta parte se iba en un solo bucle: el que copia los puntos de las sombras. Los copia con una instrucción del Xbox (`movsd`) que XboxNX no traducía: cada una salía del código rápido y volvía. Ahora es código directo: ese bucle, en la prueba, va unas 40 veces más rápido.
- **Vale para todos los juegos** que usan esa instrucción para copiar datos chicos o ponerlos en cero, que son muchos.

## 0.20.69

- **Los videos que se oían con la pantalla en negro.** El Xbox puede poner un video encima de la pantalla sin dibujarlo, en una capa aparte de la gráfica, y XboxNX no la tenía. Así pone sus videos el reproductor que Microsoft daba a los juegos: la intro de GTA San Andreas, por ejemplo. Ahora se ven. **Vale para todos los juegos que lo usan.**
- **La intro ya no se detiene a la mitad.** Como durante esos videos no salía ninguna imagen, XboxNX creía que el juego se había trabado y se paraba unos 15 segundos a escribir el informe.
- **Velocidad del procesador automática.** XboxNX ponía el procesador al máximo todo el tiempo. Ahora, si al juego le sobra, la baja de a poco (menos calor y más batería), y en cuanto no alcanza la sube al máximo de una vez. Se elige en Menú → Sistema. Si usas sys-clk u otro programa que la pone más alta, manda él.

## 0.20.68

- **Sin chasquidos.** Cada vez que el juego le cambiaba el volumen a un sonido, si el chip pasaba justo en ese momento se lo saltaba: un huequito de 0,7 ms. GTA San Andreas lo hace miles de veces por segundo, y se oía como un parlante gargajoso. Ahora el chip espera esos microsegundos. En la prueba, el ruido de más bajó de -17 dB a -81 dB.
- **Los picos ya no se rompen.** Con muchos sonidos fuertes a la vez, la suma se pasaba del máximo y se recortaba. Ahora, si viene un pico, el volumen de todo baja un poco antes de que llegue y vuelve a subir despacio.
- **Los cambios de volumen son suaves,** como en el chip del Xbox, y no de golpe.
- Vale para todos los juegos. `resumen.txt` dice cuántos picos y huecos hubo.

## 0.20.67

- **El sonido ya no se corta ni suena a robot cuando el juego se atrasa.** En todos los juegos, el sonido iba atado a la velocidad del juego: si bajaba al 70 %, faltaba un 30 % del sonido y se rellenaba repitiendo pedacitos, hasta 24 por segundo en GTA San Andreas. Ahora el chip de sonido va a su propio ritmo, como en un Xbox de verdad, y el sonido sale entero y en su tono.
- **Los parones cortos tampoco cortan el sonido:** si el juego se queda quieto menos de dos décimas de segundo, el chip sigue tocando.
- **Menú → Audio → Si el juego va lento:** el sonido sigue normal (así viene), o va lento también, como antes. Lo segundo sirve si en una escena lenta las voces se adelantan a la imagen.

## 0.20.66

- **Max Payne, los tirones en las partes cargadas.** El registro mostró en qué se iba el tiempo cuando bajaba de 30: el juego mueve los huesos y la piel de los personajes con el procesador, y casi la mitad eran unas veinte funciones de cuentas (vector por matriz, matriz por matriz, copiar una matriz tres veces seguidas...). Ahora cada una es una rutina hecha a mano para la Switch, y da **el mismo resultado, bit por bit**. El código que mueve los huesos quedó en menos de la mitad.
- **Dos de esas sirven a cualquier juego que traiga la misma biblioteca de C++:** preguntar de qué clase es un objeto (de unas 220 instrucciones a 11) y redondear hacia abajo.
- **Cuentas con decimales, en todos los juegos:** una suma o un producto que solo se va a guardar ya no pasa por tres conversiones de más.
- **Guardar y cargar partida para menos el juego:** cada archivo que se abría volvía a leer de tres a cinco carpetas de la tarjeta SD, y Max Payne abre unos 250 de golpe. Los nombres de las carpetas quedan guardados. Ponerle a un archivo el tamaño que ya tiene tampoco espera.

## 0.20.65

- **Max Payne se ponía lento al moverse.** La gráfica estaba descansada: el que no llegaba era el procesador. El juego llama millones de veces por segundo a funciones muy chicas (sumar dos vectores, girar uno), y más de la mitad de cada una se iba en llegar y volver. Ahora van metidas dentro de quien las llama. **Vale para todos los juegos**, sobre todo los hechos en C++. En un procesador ARM de escritorio, un programa lleno de esas funciones corre un 22 % más rápido.
- **Pasar un número con decimales a entero** es ahora una sola operación. Es una función de la biblioteca del compilador del Xbox, y está igual en los diez juegos que se miraron: en Max Payne era casi la mitad de unos parones de un cuarto de segundo.
- **Guardar ya no detiene el juego:** cerrar cada archivo esperaba a la tarjeta SD unos 40 ms. Lo cierra otro hilo, y quien lo vuelva a abrir enseguida espera solo por ese.
- `perfil.txt` dice qué corre en los segundos lentos, aparte.

## 0.20.64

- Arriba ya no dice "Etapa 5": solo la versión. La lista de etapas (Menú → General → Pruebas de la consola, y **−**) está al día, con lo que falta.

## 0.20.63

- **Invitar un cafecito.** En Menú → General, con códigos para escanear desde el teléfono. Un aviso lo cuenta **una sola vez**, en la biblioteca, nunca al jugar: se cierra con B y no vuelve a salir. XboxNX sigue siendo gratis y completo para todos.

## 0.20.62

- **Apretar los dos sticks a la vez ya no saca del juego.** L3 y R3 juntos abrían la pantalla de datos, y en Halo 2 (agacharse y acercar la mira) pasaba sin querer. Ahora son del juego. Quien los quiera los activa en **Menú → General → Datos al apretar L3 y R3**; vienen apagados. Lo mismo con − y L3.
- **Menú → General → Mandar captura de lo que se ve:** hace lo que hacía L3 + R3, y sigue el juego. Aparece si configuraste tu GitHub para los registros.

## 0.20.61

- **Max Payne: los cuartos que faltaban, el carro que parpadeaba y la mitad de la imagen en blanco.** Era un solo error. El juego dibuja con suavizado de bordes: su pantalla interna tiene el doble de puntos a lo ancho, y la gráfica del Xbox multiplica sola todas las posiciones. XboxNX multiplicaba el tamaño, los recortes y lo que se borra, pero **no lo que se dibuja**. La imagen buena salía apretada en la mitad izquierda, y en la derecha se veía lo que en un Xbox queda fuera de la pantalla: por eso faltaban cosas ahí, o aparecían y desaparecían. Ahora se ve completa, con sus proporciones, y Max en el centro. Vale para cualquier juego que use suavizado de bordes.

## 0.20.60

- **Hasta cuatro controles.** XboxNX le decía a la Switch que solo usaba uno, y la consola **desconectaba los demás** al abrirlo: con los Joy-Con de jugador 1, dos controles de PS3 (con Mission Control) se apagaban, y en Halo 2 no se podía jugar a pantalla dividida. Ahora cada control es un control del Xbox, con el número que marca su luz: los Joy-Con, el Pro, y los de otras consolas que la Switch acepte. Se pueden conectar y quitar con el juego abierto. Los Joy-Con puestos en la consola y el control 1 son el mismo jugador.
- Cada control vibra con lo suyo, y los menús de XboxNX se manejan con cualquiera.
- **Los botones responden antes.** Se leían unas 16 veces por segundo; ahora 250. Un toque muy corto podía perderse.
- El botón con que se elige algo en el menú ya no le llega al juego al cerrarlo.
- **Menú → Controles** dice qué control tiene cada jugador, y va en los registros.

## 0.20.59

- **Los juegos se ponían más lentos después de unos diez minutos, y no se recuperaban hasta cerrar XboxNX.** Lo que no cambia de un cuadro al siguiente (el escenario, los objetos quietos) se prepara una sola vez y queda guardado. La lista de lo guardado tiene 8191 lugares, y al llenarse no se soltaba lo viejo: desde ahí no se guardaba nada más, y todo se preparaba y se mandaba a la gráfica de nuevo en cada cuadro. En Halo 2 pasaba a los doce minutos de jugar: de 400 objetos guardados a ninguno, y los combates de 28 a 25 cuadros. **Le pasaba a todos los juegos desde la 0.20.26**, y si cambiabas de juego sin cerrar, el siguiente ya empezaba así. Ahora se suelta lo más viejo.
- **Menos trabajo en balde con las texturas.** Para saber si el juego había cambiado una, se leían todas enteras en cada cuadro, y otra vez cada vez que aparecía una nueva: 10 MB por cuadro en Halo 2, 13 en Need for Speed. Eso vaciaba la memoria rápida que comparten los núcleos de la Switch, y el juego tenía que volver a buscar lo suyo en la lenta. Ahora las que llevan un rato quietas se revisan por partes, más unas muestras de toda la textura: menos de 1 MB en Halo 2 y 2.6 en Need for Speed.
- La cola de dibujos entre los dos hilos vuelve a usar el mismo lugar cuando la gráfica va al día, por lo mismo.
- **Lugar para muchos más juegos.** Los efectos de todos los juegos comparten una lista de 1024, y con diez juegos ya iban 812. Al llenarse, los de un juego nuevo los habría hecho el procesador, lentísimo. Ahora caben 8192.
- Max Payne pregunta cuánta memoria queda libre unas 2000 veces seguidas: 140 milésimas parado. Ahora la cuenta se guarda.

## 0.20.58

- **Halo 2 ya no se traba al guardar un punto de control.** Era un cambio mío de la 0.20.53: para que las partidas valgan con Insignia encendido o apagado, cada firma se calculaba cuatro veces, y se buscaba en un megabyte de datos, siempre. Halo 2 firma unas 35 veces por cuadro al guardar: cada cuadro pasaba de 65 a 260 milésimas durante varios segundos. Ahora solo se hace justo después de leer una partida, que es cuando hace falta. Tus partidas siguen valiendo en los dos modos.
- **Las firmas (SHA-1), con las instrucciones del procesador de la Switch**, y sin copiar los datos antes. Y las cuentas de claves de Xbox Live, que tardaban unas 130 milésimas cada una y trababan el juego al conectarse, ahora son muchísimo más rápidas (en la PC, unas 150 veces). Las dos, comprobadas contra otro programa: 260 casos, ninguno mal. Vale para todos los juegos.
- **La captura de L3 y R3 salía sin el cuadro ni la memoria.** Se avisaba que estaba lista antes de terminar de escribirla en la SD. Ahora sale entera, y el cuadro (que es chico) llega primero, sin esperar los 20 MB de la memoria.

## 0.20.57

- **Max Payne se paraba después del video de la intro, o el sonido quedaba roto.** La causa de fondo, la misma de varias versiones. XboxNX copia cada cuadro terminado a la memoria del Xbox un cuadro después. Al acabar el video, el juego suelta esa pantalla y pone el sonido justo en ese lugar; la copia del último cuadro (negro) llegaba después y borraba las voces. Ahora, si el juego ya soltó esa memoria, no se copia. **Le podía pasar a cualquier juego** al cambiar de pantalla o de nivel: lo que hubiera ahí (sonido, modelos, texturas) quedaba roto.
- También si el juego ya escribió ahí sin soltarla: vale lo suyo.
- **Una textura que el juego suelta mientras la gráfica todavía la va a usar** se dibujaba con lo que el juego puso después. Ahora se espera a que la lea.
- El registro dice cuántas veces pasó cada cosa ("la gráfica y la memoria que el juego suelta").

## 0.20.56

- **Texturas nítidas a lo lejos, en todos los juegos.** Lo que se ve de lado (la pista, el piso, las paredes de un pasillo) salía borroso a pocos metros, como en el Xbox. Ahora se distinguen las líneas de la calle y los ladrillos hasta el fondo. Encendido de serie; si la gráfica no alcanza, se apaga solo. En el menú: Pantalla → Texturas nítidas a lo lejos.
- **Bordes suaves.** Con la resolución automática, si a la gráfica le sobra la mitad del tiempo, dibuja por encima de la pantalla (hasta 1080 líneas en la mano y 1440 en la base) y lo reduce: los bordes dejan de verse en escalera. No le quita velocidad al juego.
- **Los recortes de pantalla que piden los juegos.** Muchos dibujan dentro de un rectángulo y nada fuera de él: listas que se desplazan, mapas, pantallas partidas. XboxNX no hacía caso y se salían.
- **Max Payne se detenía al cambiar de pantalla, después de jugar un rato.** Para eso el juego pide un pedazo de memoria seguido de 2.4 MB. Había memoria de sobra, pero en pedazos más chicos. El Xbox corre a otro lado lo que estorba y junta el lugar; XboxNX contestaba que no había. Ahora hace lo mismo. **Le podía pasar a cualquier juego grande**, y también dejar cosas sin cargar.
- **Memoria que no volvía.** La de los hilos que un juego termina y la de los archivos que cierra se quedaba ocupada hasta salir. Además, un juego que abría más de 64 hilos en una partida recibía un error. Ahora se devuelve, como en el Xbox.
- **La captura de un cuadro ya no se pierde, y los registros no la esperan.** Son unos 20 MB: con un internet lento tardaba más que la partida, y al cerrar XboxNX se perdía junto con los registros. Ahora los registros salen primero, y la captura va en pedazos: si se corta o cierras, sigue donde iba la próxima vez que abras.
- El registro de L3 y R3 dice qué voces suenan y cómo está la memoria.
- **Repaso completo de lo que un juego le puede pedir al Xbox**, aunque ninguno de los probados lo haya usado. Las instrucciones del procesador: están todas las del Pentium III, con una prueba que las recorre. Las funciones del sistema: 41 más (colas, avisos a un hilo, escribir páginas sueltas, excepciones con un código...). Quedan 41 sin hacer, internas de los controladores.

## 0.20.55

- **El sonido crujía al abrir un juego, desde la 0.20.53.** El arreglo de los carros de Max Payne anota las funciones que devuelven su resultado en los flags, y por cada una recorría la tabla entera del código traducido: unos 4 milisegundos parado cada vez, unas 1500 veces en un juego grande, casi todas al arrancar. Ahora va directo a lo de esa función. Los juegos también arrancan con menos tirones.
- **Max Payne se seguía parando después de la intro.** La 0.20.54 arregló un caso, pero no era el suyo. El chip de sonido avisaba de la voz 0, que el juego nunca usa, y el juego la buscaba en su tabla y se paraba. Ahora no se avisa de una voz que no está en ninguna lista. Y si a un juego le llega el aviso de una voz que no tiene, sigue: ahí no hay nada que soltar.
- El informe de una parada dice cómo estaba el chip de sonido: sus registros, las listas de voces y las últimas órdenes.

## 0.20.54

- **Max Payne se detenía en la intro.** Cuando un sonido termina, el chip de sonido le avisa al juego para que lo suelte. XboxNX volvía a poner ese aviso solo, justo después de que el juego lo confirmaba, o cuando el juego detenía el chip un momento. Casi siempre no pasaba nada; pero a veces el juego lo atendía otra vez, buscaba un sonido que ya había soltado y se paraba. Ahora cada aviso llega una sola vez, y el que ya no vale se quita. **Le podía pasar a cualquier juego**, en cualquier momento con sonido.
- El sonido interrumpe al juego la mitad de las veces: cada sonido que terminaba costaba dos interrupciones.

## 0.20.53

- **Tus partidas son las mismas con Insignia encendido o apagado.** Hasta ahora, al encender Insignia los juegos usaban otro disco y parecía que el avance se había borrado (seguía ahí: volvía al apagarlo). Ahora hay un solo lugar. La primera vez que abras cada juego, XboxNX junta lo que tenía en los dos. Si el mismo avance está en los dos y es distinto, te pregunta con cuál seguir; el otro queda guardado y se puede cambiar en el menú, General → Avance guardado. No se borra nada.
- Las partidas de un modo valen en el otro. Los juegos las firman con la clave de la consola, que cambia con Insignia: XboxNX reconoce las dos firmas. Una partida dañada de verdad sigue sin valer.
- **Max Payne: los carros con sus ruedas, y las cosas que aparecían y desaparecían.** El traductor del procesador anota las funciones que devuelven su resultado en los flags, como las que calculan ángulos (`acos` y `asin`), pero solo le cabían 256. Max Payne tiene más de 600: la lista se llenaba, y esas cuentas daban un número inválido según lo último que se hubiera comparado. Seguramente también era lo que lo detenía, al pedir una animación que no existe. Ahora caben todas. **Le podía pasar a cualquier juego grande.**
- Dos casos más de lo mismo, raros: cuando la llamada, o lo que lee el resultado, quedaba partido entre dos páginas de memoria.
- **Max Payne, sin sonido de robot en las partes pesadas.** Ahí el juego no llegaba a la velocidad del Xbox a 60 FPS, iba en cámara lenta y el sonido se estiraba. Ahora, cuando no llega, baja solo a 30 FPS y va a su velocidad; cuando le sobra, vuelve a 60. En el menú, al jugar: General → Límite de FPS de este juego.

## 0.20.52

- **El juego y la gráfica trabajan a la vez también cuando el juego va atrasado.** Al terminar un cuadro, la gráfica espera al refresco de la pantalla para empezar el siguiente. Pero lo esperaba con el reloj del juego, que en las partes pesadas va más lento que el de verdad: empezaba tarde, y el juego se quedaba esperándola con otro núcleo de la consola libre. En Max Payne eran unos 5 de cada 23 milésimas de segundo por cuadro. Ahora, si el juego va atrasado y la gráfica solo espera eso, sigue de una vez. Vale para todos los juegos; se nota en los que esperan a la gráfica en cada cuadro.
- **El sonido y las interrupciones empiezan con su cuenta limpia.** Cuando el sistema del Xbox interrumpía al juego a media operación, el código del sonido seguía con la calculadora del juego a medio llenar, y podía sacar volúmenes inválidos.
- **Las capturas para el registro salen también con Insignia encendido** en los juegos que no usan Xbox Live. Antes de mandarla se borran de ella las claves, el número de serie y la dirección de red de la consola. En los que sí lo usan (Halo 2, Conker, Unreal Championship 2, Burnout Revenge) sigue sin enviarse, y ahora se dice por qué.
- Cada captura busca de dónde salen los números inválidos: durante dos cuadros se anota la instrucción exacta (es para encontrar por qué los carros de Max Payne salen sin ruedas). La consola se siente lenta un segundo, solo al capturar.

## 0.20.51

- **Más nitidez: la resolución se ajusta sola.** El Xbox dibuja a 640x480, y así dibujaba XboxNX. A la gráfica de la Switch casi siempre le sobra tiempo, así que ahora los juegos suben hasta 1280x720 en la mano y 1920x1080 en la base. Cada segundo se mira cuánto tarda la gráfica: si no alcanza, baja; si sobra, sube. No le quita velocidad al juego, que casi siempre depende del procesador. En el menú, Pantalla → Resolución interna: Automática (de serie) o una fija. El contador de FPS dice a cuánto va.
- **Las cinemáticas en negro, o que aparecen y desaparecen.** Prince of Persia: The Two Thrones pone sus videos en la memoria donde antes dibujó el resplandor del menú, y XboxNX seguía mostrando ese dibujo. Ahora, si el juego escribe encima, vale lo que escribió; y lo que dibujó un juego ya no le sale al siguiente. Le podía pasar a cualquier juego con videos.
- **El sonido, con menos cortes cuando el juego se atrasa por ratos** (Burnout Revenge en carrera): guarda un poco más de sonido solo cuando hace falta, y repite unas tres veces menos.
- **Max Payne, un poco más rápido:** los modelos con muchas luces (5 o más) todavía los calculaba el procesador, vértice por vértice. Ahora también los hace la gráfica. Vale para todos los juegos que usan la función fija del Xbox.
- Al cambiar la resolución, lo que hay en pantalla se conserva.

## 0.20.50

- **Burnout Revenge: la pista se ve.** Al empezar la carrera solo se veía el carro pegado a la pantalla, todo quemado de blanco. En cada cuadro el juego dibuja primero los reflejos, en imágenes chicas, y después cambia a la escena y borra solo la profundidad. XboxNX borraba la de la imagen chica: la de la escena no se borraba nunca, y lo que tapó la cámara al principio se quedaba para siempre. Vale para cualquier juego que borre así.
- **Prince of Persia: The Two Thrones se quedaba trabado en el menú.** El juego cambia órdenes que ya mandó a la gráfica si todavía faltan 8 KB para llegar a ellas, y luego espera su aviso. XboxNX le decía muy de vez en cuando por dónde iba: la gráfica ya había pasado, el aviso no llegaba y el juego esperaba para siempre. Ahora se lo dice cada 1 KB. Le podía pasar a cualquier juego, y los que esperan mucho a la gráfica (Need for Speed: Underground) esperan menos.
- **El traductor del procesador, más rápido**, sobre todo en juegos con mucho código (de 1,2 a 1,7 veces en las pruebas, según el tamaño): las vueltas de las funciones van directo con la predicción del procesador de la Switch, y el código traducido ocupa un 28 % menos.
- **El sonido ya no suena robótico cuando el juego se atrasa un poco.** Con el juego al 95-98 % de su velocidad, faltaba sonido y se repetían pedacitos, varios por segundo. Ahora se toca hasta un 3 % más despacio, que no se nota, y solo si no alcanza se repite algo.
- **La red vuelve sola cuando la consola despierta.** Si se dormía con el juego abierto, al despertar no salía nada a Insignia ni al System Link hasta abrir el juego otra vez.

## 0.20.49

- **Need for Speed: Underground, los carros con su brillo.** El juego dibuja lo que hay alrededor del carro en las 6 caras de un cubo y con eso hace los reflejos de la pintura. XboxNX leía ese cubo de la memoria, donde no había nada, y los carros salían planos. Ahora usa el que dibujó la gráfica. Vale para cualquier juego con reflejos hechos al momento.
- **Max Payne, más rápido.** Dibuja casi todo sin programa de vértices propio, con la "función fija" del Xbox, y XboxNX la calculaba en el procesador, vértice por vértice: el juego esperaba eso 6 de cada 30 segundos. Ahora la calcula la gráfica. Vale para todos los juegos que la usan.
- **Max Payne, los logos y las cargas.** Los logos iban a una quinta parte de su velocidad, porque el juego cuenta el tiempo mirando el reloj sin parar. Y al cargar pregunta por miles de archivos que no están en el disco, y cada pregunta volvía a leer la tarjeta SD: ahora la lista de archivos se lee una vez.
- **Prince of Persia: The Two Thrones, las cargas y el menú.** Pide y suelta permisos del sistema casi 900 000 veces por segundo, y eso era lo que más tiempo se llevaba. Esas cuatro funciones ahora son código del propio Xbox, como en la consola, y cuestan casi nada. Vale para todos los juegos.
- **Al abrir un juego sale su icono y "Cargando"**, en lugar de "Todavía no hay imagen" con datos técnicos, que parecía un error.
- **El menú ya no cambia un ajuste sin querer.** Al bajar con la palanca un poco de lado, el valor de la fila cambiaba solo: así quedaban el reloj del juego en 8 y los gráficos sin su núcleo, y todo iba lento. Además esos ajustes, que solo sirven para hacer pruebas, ya no salen en el menú, y siempre van en el valor bueno.
- **Los juegos con videos ya no vacían toda la memoria de texturas** cuando se llena: solo se van las que llevan más tiempo sin usarse. Eran tirones de más de una décima de segundo.
- L3 + R3 manda también lo que hace falta para volver a dibujar ese cuadro, si el envío de registros está puesto. Con Insignia encendido, no.
- `resumen.txt` dice en cada tirón cuánto se esperó a la tarjeta SD, cuánto fue el límite de FPS y cuánto pasó fuera del juego.

## 0.20.48

- **Black y Burnout Revenge, más rápidos.** En cada cuadro estos juegos le dejan una orden al procesador de efectos del sonido y esperan a que la lea. XboxNX tardaba unos 20 turnos del sonido en leerla, y el juego perdía ahí 26 ms de cada cuadro: Black iba a 25 FPS con la mitad del procesador sin usar. Ahora la lee en uno o dos. Vale para cualquier juego que cambie los efectos del sonido mientras se juega.
- **Max Payne: lento, y la imagen en un pedazo de la pantalla.** Al empezar pasa a una pantalla de 16 bits de color. XboxNX la dibujaba con el procesador (130 ms por cuadro) y la guardaba como si fuera de 32 bits: salía achicada y repetida, y tapaba los modelos del juego, que están justo después. Ahora la dibuja la gráfica, y cada pantalla ocupa lo suyo. Vale para todos los juegos con pantalla de 16 bits.
- **La imagen en la mitad de la pantalla, en todos los juegos, después de abrir Max Payne.** En sus menús usa antialiasing: dibuja al doble de ancho y lo reduce. XboxNX agrandaba su pantalla a ese ancho y así se quedaba hasta cerrarlo. Ahora la pantalla es siempre de la medida que pide el juego, y al abrir otro empieza de cero.
- **Burnout Revenge, al empezar una carrera:** mientras se preparaban sus efectos (la primera vez, unos segundos) faltaban los letreros y la imagen final, y se veía una mezcla de cuadros viejos. Era el mismo dato en 0 de Black, en el camino que se usa mientras tanto.
- **Pasar juegos: un código QR** en la pantalla de la consola. Se escanea con la cámara del teléfono y abre la página, sin escribir la dirección.
- `resumen.txt` dice cuánto esperó el juego al procesador del sonido.

## 0.20.47

- **Black: pantalla negra con el sonido bien.** El juego dibuja sus menús y sus videos con un 0 en un dato que en la gráfica del Xbox cuenta como 1 (la profundidad `w` de lo que ya está en pantalla), y XboxNX descartaba todos esos dibujos.
- **El brillo que pide cada juego.** El Xbox pasa la imagen por una curva de brillo que elige el juego, y XboxNX nunca la usó. Black dibuja a media luz y con la curva casi la dobla; Unreal Championship 2 también la usa en la partida. Los dos se veían más oscuros de lo que son, y cualquier otro que la use. Los ajustes de Pantalla (brillo, contraste, gamma) se suman a ella. `resumen.txt` dice qué curva puso el juego.
- **Max Payne se detenía al abrir** con "instrucción que falta". Es la biblioteca de sus videos (Bink, la de muchos juegos) mirando qué procesador tiene la consola. Están esas y casi todas las del Pentium III que faltaban: segmentos, punteros largos, números en decimal, registros del sistema.

## 0.20.46

- **Pasar juegos: la página se quedaba en "Se cortó" con el segundo juego.** Mientras la consola descomprimía el primero, el hilo que descomprime le quitaba el procesador al que atiende la red, y la página no recibía respuesta. Era un error de la 0.20.45. Ahora la red va siempre primero, y el que descomprime usa lo que sobra en los tres núcleos: se puede descomprimir un juego y recibir otro a la vez.
- Si la consola deja de contestar un momento, la página lo quita de arriba en cuanto vuelve. `recibir.txt` anota si la red se quedó sin atender, y cuánto.

## 0.20.45

- **Pasar juegos por Wi-Fi: también en .zip y .7z.** Llega comprimido, la consola le saca la ISO, comprueba que esté bien y borra el comprimido: solo queda la ISO. Se ve cuánto lleva en la pantalla y en la página, y mientras se puede enviar otro. Si se cierra "Pasar juegos" antes de que termine, sigue la próxima vez que se abra. Hace falta espacio para los dos mientras se descomprime. Un .7z tarda bastante más que un .zip: descomprimirlo es mucho más trabajo para el procesador. Con contraseña, en partes (.7z.001) o en .rar, no.
- Funciona igual por FTP, y en tarjetas FAT32 la ISO queda en partes, como siempre.

## 0.20.44

- **Conker: el mando en el video del inicio.** Mientras corre ese video, el juego copia sus sonidos al disco duro del Xbox y no hace caso a los botones. La 0.20.42 lo hacía copiar más rápido, pero no alcanzaba: son más datos de lo que se había calculado. Ahora, si aprietas un botón, el video se acaba ahí y sale la barra de carga del propio juego hasta que termine de copiar.
- **Cada juego guarda su caché.** El disco del Xbox tiene 3 espacios para que los juegos copien lo que más usan, y con un cuarto juego se borra el del que lleva más tiempo sin jugarse. Por eso Conker volvía a copiar todo después de probar otros juegos. Ahora hay 7, y la copia se hace una vez. Usan más espacio de la tarjeta SD: hasta 750 MB por juego, y casi todos mucho menos.
- `resumen.txt` dice si el juego encontró su caché o la tuvo que hacer otra vez.

## 0.20.43

- **El Límite de FPS ahora es de cada juego.** Era uno solo para todos: puesto a 30 para uno, los demás también iban a 30, y Mortal Kombat: Shaolin Monks, que cuenta con 60, corría a la mitad de su velocidad. Se cambia con el juego abierto, en el menú, pestaña General, y solo vale para ese juego. Lo que estaba puesto antes ya no se usa: todos empiezan en "Según el juego".
- **Unreal Championship 2, la carga de la partida.** La pantalla de carga es un video, y compite por el procesador con la carga. Pasar cada cuadro a colores de pantalla era casi la mitad de lo que cuesta el video; ahora lo hace XboxNX directo, con el mismo resultado punto por punto. Y mientras se ve un video, el reloj del juego ya no se atrasa: iba al 40 %, con el video en cámara lenta y el sonido a pedazos. Vale para cualquier juego que use la misma versión de los videos del Xbox.
- **Saber cuánto espacio queda en el disco del Xbox ya no recorre toda la tarjeta SD.** Varios juegos lo preguntan antes de guardar, y con muchos guardados podía tardar cientos de milésimas cada vez. Ahora se cuenta una vez y después se lleva la cuenta.
- En `resumen.txt`, cada tirón dice qué funciones del sistema tardaron más, y qué límite de FPS está puesto.

## 0.20.42

- **Conker: el video del inicio que no se dejaba saltar** (parecía que el mando no funcionaba). Mientras corre ese video, el juego copia unos 130 MB a su espacio en el disco duro, y hasta que termina no hace caso a los botones; copiaba un pedazo de 128 KB por cuadro. En un Xbox pasa la primera vez que se abre, y otra vez si después se jugaron varios juegos más, porque comparten ese espacio. Ahora copia varios pedazos por cuadro, así que se puede saltar mucho antes. La ISO no se toca; con `sin_parches.txt` se apaga.

## 0.20.41

- **Conker: se quedaba pegado al iniciar.** Mientras un juego carga, XboxNX hace que su reloj no se atrase; y cuando va adelantado, duerme la diferencia. Las dos cosas podían empujarse una a la otra: el rato dormido se le sumaba otra vez al reloj del juego, había que dormir de nuevo, y la parte del juego que carga no corría nunca. Ahora el reloj de la carga llega hasta la hora de verdad, y no más. Vale para cualquier juego que dibuje mucho mientras carga.
- **Halo 2, el sonido que se paraba** en el menú y en las cargas. El juego espera cada cuadro dando vueltas, y mientras había una lectura de la tarjeta SD en camino, su reloj se quedaba casi quieto: iba al 82 % y el sonido se quedaba sin datos (un 19 % era sonido repetido). Ahora, mientras lee, el tiempo sigue corriendo al ritmo de verdad.
- **Al cambiar de juego se vacía el código traducido del anterior.** Se iba juntando, y después de probar varios juegos seguidos se llenaba a media partida: un tirón mientras se traducía todo otra vez.

## 0.20.40

- **Need for Speed: Underground, los tirones de medio segundo.** Para esperar a la gráfica, el juego le pregunta una y otra vez si ya terminó, sin parar. Esa pregunta es veinte veces más lenta en XboxNX que en la consola: esperar un cuadro, 17 milésimas, tardaba 330, y a veces 700. Ahora XboxNX se da cuenta de que solo está esperando, y salta directo al momento en que la gráfica termina. Vale para cualquier juego que espere así.
- **Menos trabajo por cada dibujo** (con Vulkan), en todos los juegos. El hilo que prepara los dibujos comparaba y copiaba unos 8 KB en cada uno; ahora, alrededor de 2. En las capturas de prueba tarda entre un 15 y un 55 % menos por cuadro. Se nota en los juegos que mandan miles por cuadro, como Need for Speed y Conker.
- **Halo 2 y los demás: el código del juego, mejor acomodado en la memoria.** Halo 2 se queda corto por el procesador, no por la gráfica. El código traducido de cada trozo del juego iba mezclado con sus datos y con caminos que casi nunca se usan: de cada seis páginas de memoria, corría una. Ahora lo que corre va junto, y la memoria se pide en páginas grandes, para que el procesador pierda menos tiempo buscando. La mejora depende de la consola: `resumen.txt` lo dice para poder compararla.

## 0.20.39

- **Mortal Kombat: Shaolin Monks, de 12 FPS a su velocidad normal** (con Vulkan). El resplandor de la imagen sale de tres dibujos en superficies de 16 bits, y esos los hacía el procesador: 75 de los 82 ms de cada cuadro. Ahora los hace la gráfica. También se van las **manchas verdes**, que salían de ahí mismo. Vale para cualquier juego que dibuje en superficies de 16 bits más angostas que la pantalla.
- **Unreal Championship 2, la mancha negra alrededor de los personajes** (con Vulkan). Es su sombra: el juego la dibuja en una superficie de 8 bits, que XboxNX no hacía, y quedaba en negro. Ahora sí se dibuja.
- **Unreal Championship 2, el sonido estirado y el juego en cámara lenta.** El juego pide 60 cuadros por segundo, el procesador de la Switch llega a 35 o 50, y mientras tanto todo iba entre el 65 y el 84 % de su velocidad, el sonido incluido. Ahora XboxNX le da 30 FPS parejos, y el juego y el sonido van al 100 %. Se elige en el menú, pestaña General, **Límite de FPS**: según el juego, no, o 30. En un juego que no calcula el tiempo de cada cuadro, 30 lo pone en cámara lenta: por eso solo viene puesto en los que se sabe que sí.
- Una superficie dibujada que el juego lee con otra medida ya no sale estirada.

## 0.20.38

- **Pasar un juego de una Switch a otra**, por el mismo Wi-Fi y sin computadora. Las dos abren menú (+ y −) → General → "Pasar juegos por Wi-Fi"; se encuentran solas y se ven con su nombre. En la que tiene el juego: **A**, elegir la consola y el juego, y **A**. Si se corta, sigue sola donde iba. Si el Wi-Fi no deja que se vean, con **X** se escribe la dirección que sale en la otra. Los juegos en partes (`juego.1.iso`, `juego.2.iso`) llegan como uno solo.
- **Unreal Championship 2: se quedaba cargando para siempre.** La 0.20.37 ya hacía las excepciones del juego, pero no ponía en la cadena el registro que el sistema pone mientras pregunta quién atrapa el error. La biblioteca de C++ de Microsoft cuenta con él: sin ese registro, la cadena quedaba apuntando a sí misma y el segundo error daba vueltas sin fin. Ahora es como en Windows, también con un error dentro de otro. Probado con el código de excepciones del propio juego.
- **Mortal Kombat: Shaolin Monks: se cerraba al entrar al nivel.** El juego dibuja las sombras en una superficie de solo profundidad, con el color apagado y sin superficie de color (dirección 0). Esos dibujos de 16 bits los hacía la CPU, y escribían el color de todos modos: encima de la memoria del USB del juego. Ahora el color apagado se respeta, y en la dirección 0 no se dibuja ni se borra nada. Esas sombras todavía no se ven; dejar de hacerlas por la CPU también quita tirones.

## 0.20.37

- **Mortal Kombat: Shaolin Monks: ya salen los menús y la selección de personaje.** El juego dibuja esas pantallas con vértices que traen un 0 donde va el inverso de la profundidad. La gráfica del Xbox los pinta igual; XboxNX los descartaba, y quedaba negro. Vale para cualquier juego que haga lo mismo. Solo cambian los programas de vértices que tienen ese caso, así que los efectos ya guardados de los demás juegos siguen sirviendo.
- **Pasar juegos por Wi-Fi ya no se corta.** Era un error de XboxNX, no de la tarjeta SD: al empezar el segundo tramo (a los 512 MB) preguntaba el tamaño de un archivo que él mismo tenía abierto, la consola no lo permite, y salía "No se pudo escribir en la tarjeta SD". Ahora, además, si la tarjeta falla un momento, lo intenta de nuevo; los tramos son de 128 MB; la página reintenta sola, y si no puede deja un botón "Seguir". Lo que ya había llegado se aprovecha: se elige la misma ISO y sigue donde iba. El detalle queda en `recibir.txt`.
- **Unreal Championship 2: se detenía al cargar la partida** ("int3 en 0004CEA4"). El juego lanza un error propio cuando no encuentra algún archivo, lo atrapa él mismo y sigue; a XboxNX le faltaban las dos funciones del sistema que hacen eso (`RtlRaiseException` y `RtlUnwind`). Ya están, para cualquier juego con excepciones de C++ o SEH. Si nadie atrapa el error, el registro dice cuál fue.

## 0.20.36

- **Unreal Championship 2: seguía sin entrar a la partida.** La 0.20.35 ya le daba turnos al hilo que la carga, pero ese hilo estaba atrapado: esperaba a que la gráfica llegara a cierto punto, el video de la pantalla de carga le quitó el turno justo ahí, y la gráfica pasó de largo. La espera de la biblioteca gráfica del Xbox (D3D) compara de una forma que, si eso pasa, no termina nunca. En la consola casi no puede pasar, porque el video se detiene a cada rato a leer del disco. Ahora XboxNX reconoce esa espera y, si lo que esperaba ya está hecho, la termina. Vale para cualquier juego con esa biblioteca.
- El diagnóstico guarda el código de todos los hilos del juego, no solo del que corre.

## 0.20.35

- **Unreal Championship 2: la partida no empezaba nunca.** La pantalla de carga es un video, y el juego lo hace en un hilo con más prioridad que el que carga la partida. Entre un cuadro y otro ese video solo da vueltas esperando; XboxNX se saltaba esa espera, y el hilo que carga, siempre listo, no recibía ni un turno. Ahora, si un hilo lleva mucho sin correr, se le da el tiempo que otro pasa esperando; y si el otro no espera nunca, un rato por delante de todos. Con el juego dibujando de verdad se le da mucho menos, para no quitar cuadros.
- **Los videos, mucho más livianos.** El 80 % del tiempo de ese video se iba en pasar los colores de YUV a RGB, con instrucciones (MMX y SSE mezcladas) que XboxNX todavía hacía una por una, sin traducir. Ahora están traducidas todas las que usa: `cvtpi2ps`, `cvtps2pi`, `pshufw`, los desplazamientos con cuenta en un registro y otras; y los registros MMX quedan en registros de la Switch en vez de ir y venir de la memoria. En las pruebas, ese bucle va unas seis veces más rápido. Sirve a cualquier juego con videos o con MMX.
- `resumen.txt` dice qué hilo del juego usa el tiempo y dónde da vueltas esperando.

## 0.20.34

- La guía de Insignia dice dónde y cómo poner sus DNS (`46.101.64.175` y `1.1.1.1`) en el menú de Xbox, qué versión del menú hace falta, y qué hacer si el proveedor de Internet no deja usarlos. En la Switch no hay que ponerlos: los pone XboxNX.

## 0.20.33

- **Funciona con solo copiar el `.nro`.** Vulkan y la pantalla directa vienen encendidos: ya no hay que crear archivos ni buscarlos en el menú. Si Vulkan se cierra al abrir, la vez siguiente XboxNX usa OpenGL y lo avisa.
- **Preparar Insignia, paso a paso** (menú → Red, en la biblioteca). Cada quien con su propia consola y su propia cuenta: una guía con los enlaces oficiales para generar la EEPROM, registrarla y crear la cuenta de Xbox Live en una computadora, con xemu. La misma página saca de xemu los tres datos que hacen falta y los manda a la consola, o los guarda en un `.zip` para copiarlos a la SD. La consola dice cuáles están, cuáles faltan y si sirven.
- La guía también viene aparte: `Preparar_Insignia.html`, que se abre con cualquier navegador, y [docs/INSIGNIA.md](docs/INSIGNIA.md).
- Para quien lo abre por primera vez: el idioma del Xbox es el de la Switch, y el reloj y los cuadros vienen en los valores con que se probó Halo 2 (1 ns, saltar hasta 2 cuadros si la gráfica va atrasada). A quien ya lo usaba no le cambia nada.
- Si se abre desde el Álbum, avisa que así no alcanza la memoria y cómo abrirlo.

## 0.20.32

- **Tocar la pantalla al jugar ya no muestra los datos** ni saca del juego sin querer. Quien los quiera ver: menú (− y +) → General → "Datos al tocar la pantalla: Sí". El menú se sigue pudiendo tocar.
- En los datos, el texto del control ya no se encima con el de los FPS.

## 0.20.31

- El autor que muestra el Homebrew Menu ahora es **Linkinterk**. Los créditos de hakuX y de los demás proyectos siguen en el README.

## 0.20.30

- **Pasar juegos sin salir de XboxNX.** Menú (+ y −) → General → "Pasar juegos por Wi-Fi": la consola muestra una dirección, se abre en el navegador de la computadora o del teléfono, y se eligen las ISO. No hay que instalar nada. Quedan en `sd:/xbox` y aparecen al volver a la biblioteca.
- Si se corta (el Wi-Fi, la consola, el teléfono), sigue donde iba: no empieza de cero.
- También por FTP (puerto 5000, sin usuario ni clave), para quien ya usa un programa así. Solo guarda ISO, y solo en esa carpeta.
- En una tarjeta FAT32, los juegos de más de 4 GB se guardan solos en partes (`juego.1.iso`, `juego.2.iso`...).
- Avisa antes de enviar si el archivo no es de Xbox original o si no cabe, y al terminar, si la ISO está incompleta.
- La consola solo atiende la red mientras esa pantalla está abierta.

## 0.20.29

- **El sonido robótico.** Cuando el juego baja un poco de velocidad, falta sonido, y XboxNX lo estiraba con pedacitos de 10 ms: menos de lo que dura un ciclo de una voz grave. Además lo hacía casi siempre, también al 100 %. Ahora el sonido sale tal como lo hace el juego, muestra por muestra, y solo cuando falta se repite un ciclo de la onda donde mejor empalma: con el juego al 95 %, unas tres veces por segundo. En las pruebas, con voz y con música, la diferencia con el original es menos de la mitad que antes.
- **Las voces, más claras.** La mayoría vienen a 22 kHz, y se pasaban a 48 uniendo los puntos con rectas: se perdían agudos y quedaba un zumbido metálico encima. Ahora con un filtro de verdad.
- El sonido sale con unos 20 ms menos de retraso.
- **Elegir un juego lo arranca de una vez.** Antes había que abrirlo, cargarlo, ejecutarlo y pasar a la pantalla. Sus datos quedan en el menú, pestaña General.
- **Menos botones.** El reloj, saltar cuadros, el sonido y el volcado salieron de la barra de abajo: están en el menú, con + y −. Al detener un juego se vuelve a la biblioteca.
- `resumen.txt` dice cuánto sonido se repitió.

## 0.20.28

- **Halo 2: agacharse caminando.** Halo 2 ignora el joystick izquierdo apretado si en ese momento va a más de la mitad; hay que detenerse, apretarlo y volver a caminar. Ahora se puede apretar en plena carrera: XboxNX le muestra el joystick quieto unos dos cuadros, lo justo para que el juego lo acepte, y sigue caminando agachado mientras lo mantengas apretado. El código del juego no se toca. Se apaga en el menú, pestaña Controles.

## 0.20.27

- **Halo 2, la niebla que tapaba todo** (con Vulkan). En algunas zonas el juego pone la niebla al final, leyendo la profundidad de la escena como si fuera una imagen. Halo 2 guarda la distancia tal cual, y XboxNX la guarda en la gráfica de otra forma, más precisa de cerca: se la daba al juego sin convertirla, y todo parecía estar lejísimos. Ahora la convierte. Venía de la 0.20.21.
- **Conker, las cargas de 7 a 9 segundos.** Los cambios de la 0.20.25 y la 0.20.26 no las acortaron, y la explicación de la 0.20.26 estaba mal: Conker no tiene un segundo hilo que cargue. La función que carga el nivel avanza un paso cada 16 ms del reloj del juego, y son más de 200 pasos. En la consola dan 3.4 segundos; aquí, cargando, ese reloj iba a menos de la mitad. Dos cambios:
  - Mientras un juego carga (miles de dibujos sin mostrar un cuadro), su reloj no va más lento que el de verdad.
  - Conker da un paso cada 2 ms en vez de cada 16. Es un número cambiado en la memoria, al abrirlo; la ISO no se toca. Jugando no cambia nada. Se apaga con `sin_parches.txt`.
- **La primera vez que se entra a una parte nueva**, los cuadros de casi un segundo mientras se compilan los efectos: ahora los compilan dos hilos, y lo que todavía no tiene su efecto listo aparece un momento después en vez de frenar todo. Las veces siguientes ya están guardados.
- `resumen.txt` cuenta todos los avisos de vibración del juego, y cuánto se adelantó el reloj en cada carga.

## 0.20.26

- **Vibración del control.** Los dos motores del control del Xbox van a las dos bandas de los Joy-Con y del Pro. Se elige en el menú, pestaña Controles: No, Suave, Normal o Fuerte. En pausa y en el menú, el control queda quieto.
- **Conker, las pausas de 7 segundos al empezar una parte.** El cambio de la 0.20.25 no las acortó: lo que se registró esta vez dice por qué. Mientras carga, el juego pinta la barra en un bucle, sin parar, y quien descomprime el nivel es otro hilo de menos prioridad. En la consola de verdad ese bucle duerme casi todo el tiempo, esperando a la gráfica; aquí el dibujo es rápido, no dormía nunca, y el que carga solo recibía uno de cada ocho turnos. Ahora, cargando, recibe la mitad, y además el tiempo en que el otro solo espera a la gráfica.
- **Las escenas con muchos dibujos** (Conker bajaba a 22–28 FPS con más de mil por cuadro): los modelos que no cambian de un cuadro al otro quedan convertidos y subidos, en vez de rehacerse 30 veces por segundo. Con las capturas de Conker, entre un cuarto y la mitad menos de trabajo para el procesador, y la misma imagen.
- `resumen.txt` dice cuántos modelos se reusaron, y lo que el juego pide de vibración.

## 0.20.25

- **Conker, las pausas de 6 o 7 segundos al empezar una parte** (con Vulkan). El registro de tirones de la 0.20.24 las mostró: antes de enseñar la escena, el juego hace hasta 40 000 dibujos, y uno de cada dos lee la pantalla que está dibujando. Para cada uno XboxNX copiaba la pantalla entera. Ahora, después de las primeras 24 copias de un cuadro, la lee en el mismo lugar, como la consola de verdad. Un cuadro normal hace unas seis, así que se ve igual que antes.
- `vulkan.txt` anota qué son esos dibujos, y `resumen.txt` dice, en cada pausa de más de un cuarto de segundo, si el juego estaba calculando, en el kernel o esperando, y en qué parte de su código.

## 0.20.24

- **Conker, las pausas de dos o tres segundos.** Al cortar un sonido, Conker espera a que el chip de sonido conteste, y esa respuesta llega con una interrupción. En la consola de verdad la interrupción entra aunque el juego esté esperando; en XboxNX quedaba en la fila, y el juego se rendía al medio segundo suyo, que con el reloj en 1 ns eran más de dos de verdad. Ahora entra. En las pruebas, esa espera bajó de 500 ms a 32.
- El hilo que prepara los dibujos frena menos: mira si tiene que parar sin esperar a la memoria, y despierta al de la gráfica cada tantos dibujos en vez de en cada uno.
- `resumen.txt` anota **cada tirón** (más de 70 ms entre dos cuadros) con la hora y qué se hacía en ese momento: leer la SD, compilar efectos, texturas, sonido.

## 0.20.23

- **Conker, mucho menos tirones** (con Vulkan). Los registros de la 0.20.22 mostraron la causa: la gráfica tardaba 6 ms por cuadro, pero el hilo que le prepara los dibujos, 89. De esos, 80 se iban en leer las texturas enteras una y otra vez para ver si habían cambiado: la tabla que recuerda las ya revisadas usaba solo unas pocas casillas, y las texturas se borraban entre sí. Ahora cada una se lee una vez por cuadro.
- **Halo 2 también leía de más**, cerca del doble: debería ir más parejo en combate.
- Revisar una textura usa el CRC del procesador, varias veces más rápido.
- Los vértices se convierten de a cuatro números a la vez (NEON), con el mismo resultado bit por bit.
- `perfil_gpu.txt` ahora también mira el hilo del push buffer, el siguiente en frenar.

## 0.20.22

- **Al actualizar, XboxNX se vuelve a abrir solo** con la versión nueva (o la anterior que elijas).
- **Un solo menú**: en la biblioteca, + y − juntos abren la configuración, como dentro del juego. Ahí están el idioma, la región, el formato de pantalla y las pruebas de la consola, que antes eran botones sueltos (R, L, ZR y X).
- **La barra de abajo se toca**, en todas las pantallas, y el menú también. *Versiones* bajó a esa barra: arriba tapaba el texto. Si hay una versión nueva, se pone verde.
- En la pestaña Pantalla, *Gamma* no se veía y cambiaba junto con *Saturación*. Ahora cabe.
- Con + se sale al soltar el botón, no al apretarlo (para poder apretar los dos).
- Quieto en la biblioteca gasta menos batería.
- **Para encontrar los tirones de Conker**: `resumen.txt` dice cuánto tarda la gráfica por cuadro, `perfil_gpu.txt` en qué se va el tiempo de su hilo, y `vulkan.txt` los dibujos más caros de algún cuadro lento.

## 0.20.21

- **Escenas borrosas o apagadas que de golpe se veían nítidas en Conker** (con Vulkan): el juego desenfoca lo que no está en foco leyendo la profundidad de la escena como si fuera una imagen. Esa profundidad está en la gráfica, y XboxNX leía lo que hubiera en la RAM: unas veces desenfocaba todo y otras nada. Ahora lee la de verdad, y queda borroso solo lo que el juego quiere.
- **El resplandor** (letreros, fuego, luces) sale de esa misma lectura, con el stencil: casi nunca se veía, y ahora sí.

## 0.20.20

- **Conker: la pantalla negra y el cierre al entrar a un juego** (con Vulkan). Al cargar un nivel, Conker hace unos 85 000 dibujos sin mostrar un cuadro, y XboxNX los juntaba todos en un solo envío de 128 MB: se perdían dibujos y la gráfica de la Switch se caía. Ahora un cuadro así va por partes. Lo que decía la 0.20.18 (una textura soltada antes de tiempo) era una falla de verdad, pero no la causa de esto.
- **En tu GitHub queda solo lo último**: cada envío reemplaza al anterior, sin historia que ocupe espacio.
- **La captura de un cuadro también va a tu GitHub**, comprimida. Con Insignia encendido no, porque la RAM llevaría datos de tu cuenta.
- También va el informe de Atmosphère cuando XboxNX se cierra sin aviso, sin los volcados de la pila.

## 0.20.19

- **Los registros se pueden mandar solos a tu GitHub**, sin sacar archivos de la tarjeta: a un repositorio privado tuyo, con un token limitado que pones en `github_token.txt` (los pasos, en el README). Salen al abrir XboxNX, con lo que dejó la vez anterior aunque se haya cerrado por un error; cuando un juego se detiene; y desde el menú, pestaña Sistema. Solo registros de texto: nunca la EEPROM, las claves, la RAM, los volcados ni las partidas. Sin ese archivo no se manda nada.
- `vulkan.txt` de la vez anterior queda como `vulkan_anterior.txt`: antes se escribía encima.

## 0.20.18

- **Pantalla negra con el juego andando** (con Vulkan): una textura que se dibujaba en todos los cuadros se soltaba «por vieja», a los 10 segundos con mucha memoria en uso o al minuto con poca, mientras el chip todavía la leía. En la Switch eso tumba la gráfica, y desde ahí no se dibuja nada más. Pasa en pantallas que no usan superficies aparte, como las de carga y algunos menús. Es la causa más probable de la pantalla negra al entrar a un juego de Conker.
- **Si la gráfica se cae, se abre otra vez sola** y el juego sigue. Lo que estaba dibujado aparte (mapas de luz) queda gris hasta que el juego lo dibuje de nuevo.
- **`vulkan.txt`**: lo que dicen XboxNX y el controlador cuando la gráfica falla, y cuánta memoria usa. Antes esos mensajes se perdían.
- Un dibujo con textura 3D, mientras se compilaba su programa, la leía como mapa de cubo.

## 0.20.17

- **Los colores de arcoíris del bar de Conker** (con Vulkan): cada objeto con brillo lee un mapa de luz de 32x32 que el juego dibuja una vez y sigue usando en los cuadros siguientes. XboxNX guardaba 16 superficies a la vez y el bar usa más de 26: soltaba mapas que todavía hacían falta y en su lugar se leía lo que hubiera en la RAM. Ahora guarda 128. Con el cupo lleno también se perdían dibujos, como algunas sombras.
- Si el juego suelta una de esas superficies y carga otra textura en la misma dirección, se nota y se usa la textura.

## 0.20.16

- **Versiones y actualización desde la Switch**: en la biblioteca, − (o tocar el botón de arriba) muestra las versiones publicadas en GitHub y avisa si hay una nueva. A dos veces la baja y la pone en el lugar del `.nro`; sirve igual para volver a una anterior. Solo se instala si coincide con el tamaño y la firma SHA-256 que da GitHub, y la que tenías queda al lado como `.anterior`. Para que no busque sola al abrir: crear `sin_buscar_version.txt`.
- **Texturas con signo** (con Vulkan): los mapas de relieve guardan números de −1 a 1. XboxNX solo lo respetaba al desplazar otra textura; usados directo en los combinadores o en un producto punto, un −0.01 se leía 0.99 y el material salía blanco y de colores de arcoíris.
- `diagnostico.txt` lleva la lista de materiales que usa el juego: cómo mezcla las texturas, sin la RAM ni las texturas.

## 0.20.15

- **Texturas 3D** (con Vulkan): el juego las guarda con los bloques de cuatro capas intercalados, y XboxNX las leía como planas: salían hechas cuadritos. Ahora se leen con todas sus capas, también en DXT, y se mezclan como en el Xbox. En Conker, el agua del fondo; es la causa más probable de los colores de arcoíris que quedaban en el bar.
- **Sombras de los personajes en Conker**: el juego las dibuja aparte, en superficies de 16 bits con swizzle, y las suaviza leyendo la misma superficie que dibuja. XboxNX se saltaba esos dibujos.
- Reflejos con el ojo fijo (DOT_RFLCT_SPEC_CONST) y texturas 3D por vector (DOT_STR_3D).

## 0.20.14

- **Relieve y reflejos** (con Vulkan): los cascos y las botellas de Conker salían con colores de arcoíris. El juego los pinta con etapas de textura que leen a otra etapa, y XboxNX no guardaba cómo se conectan ni las matrices del relieve, y usaba el mapa de reflejos como una imagen plana. Ahora funcionan los reflejos con brillo y difusos, el desplazamiento por relieve y las lecturas encadenadas. Se comprueban contra un cálculo aparte.
- Las etapas que no leen textura cuentan aunque la suya esté apagada.
- Formatos de textura que faltaban o salían mal: R8B8, G8B8 (también lineales) y R6G5B5.
- `diagnostico.txt` anota qué modos y formatos de textura usa el juego.

## 0.20.13

- **Conker: Live & Reloaded** se detenía al arrancar con "acceso a memoria sin mapear en 0xF1AF7A80". En el Xbox toda la RAM se ve también en 0xF0000000, la ventana de la GPU, y algunos juegos llenan por ahí sus texturas y vértices. XboxNX no la tenía. Ahora sí, con el mismo camino rápido que el resto de la memoria. Vale para todos los juegos.
- Nueva instrucción: `maskmovq` (copiar gráficos con máscara).

## 0.20.12

- **Salir con + y volver al menú homebrew**: el cargador de los accesos directos abre el menú usando toda la memoria del programa anterior; si queda tomada una sola parte, se cierra todo. Al salir, XboxNX ahora revisa esa memoria, suelta lo que quede (la gráfica, pilas de hilos) y recién entonces pide abrir el menú. Lo que encontró queda en `salida.txt`.
- **Informe para los juegos que no andan**: con cualquier juego que no sea Halo 2 se escribe solo `diagnostico.txt`, con lo que el juego pide y XboxNX todavía no hace, los cuadros y dibujos cada pocos segundos, y el estado completo si se detiene o pasa 20 s sin mostrar un cuadro nuevo. No lleva la RAM ni archivos del juego.

## 0.20.11

- **Sonido más barato para el procesador**: con muchas voces a la vez (combates), el juego manda miles de órdenes de volumen, tono y filtros. Ahora el código traducido las deja directo en una cola, sin salir a atenderlas una por una, y se hacen en grupo. Encender, apagar y pausar una voz se sigue haciendo en el momento.
- La pregunta de si hay lugar en la cola del sonido se responde dentro del código traducido.

## 0.20.10

- **Menos tirones**: cuando el juego lee de la SD, espera solo el hilo que pidió la lectura, como en un Xbox. Antes se paraba todo el emulador. Halo 2 carga texturas, mallas y sonidos con un hilo aparte mientras se juega: en un combate medido eran unas 1500 lecturas cada 30 s, más de 2 s de pausas.
- Preguntar el tamaño de un archivo ya no espera a las escrituras pendientes.
- **Resolución interna**: si está en 2x o 3x y la gráfica no alcanza, baja sola. Vuelve a lo elegido al cambiarla en el menú o al abrir otro juego. `resumen.txt` dice cuál se usa.
- Los registros del sonido y de la GPU se atienden por un camino más corto.
- Arreglado un error de la 0.20.9: al pasar de un ejecutable a otro, un archivo abierto dos veces podía cerrarse dos veces.

## 0.20.9

- **La actualización de Xbox Live**: la descarga se cortaba al segundo. En la Switch un archivo abierto para escribir no se puede abrir otra vez para leer, y el lector en segundo plano lo hacía: el actualizador recibía "error de disco". Ahora todos los que abren un archivo comparten el mismo, y se puede renombrar abierto, como en el Xbox.
- **Letras y botones que no se veían**: los vértices sin vertex program ("función fija" del NV2A) no se dibujaban. Ahora sí: posición, mezcla de huesos, luces, materiales, coordenadas de textura generadas y niebla. Lo usan el actualizador y juegos de los primeros años. El brillo especular es aproximado.
- **Al salir se vuelve al menú homebrew**: con Vulkan, la GPU, sus hilos y su memoria quedaban sin cerrar y podía cerrarse todo.
- Las pruebas de la PC usan las reglas de archivos de la SD de la Switch.

## 0.20.8

- Versión de diagnóstico para la descarga de la actualización de Halo 2. La consola ya entra a Insignia y empieza a bajarla, pero el actualizador corta la descarga y su texto no se ve.
- Cada programa deja su informe aparte (`parada_update.xbe.txt`), también al volver al juego, con las comprobaciones de firmas y más llamadas.
- `programa_update.xbe` es una copia del actualizador de tu disco, para estudiar el fallo. No lleva datos tuyos; no la publiques, es de Microsoft.

## 0.20.7

- El actualizador de Halo 2 se quedaba congelado con la imagen en pantalla. Un programa que sube la prioridad, llama al kernel y la baja sin parar podía dejar sin turno al video y a los demás hilos. Ahora lo pendiente corre en cuanto baja la prioridad, como en un Xbox. Vale para todos los juegos.
- Al salir de la pantalla de un actualizador, `parada.txt` guarda en qué estaba.

## 0.20.6

- El actualizador de Halo 2 se apagaba solo: comprueba que las letras sean las del menú del Xbox. XboxNX busca primero las originales en el disco del jugador (los juegos de Xbox Live traen instaladores de ese menú) y, si no están, hace que acepte la suya. El cambio es solo en la memoria; el disco no se toca.
- `reinicios.txt` dice qué letras se usaron, y `parada.txt` trae más código alrededor de la parada.

## 0.20.5

- El actualizador de Halo 2 se caía al dibujar su texto: usa una letra que el menú del Xbox guarda en su disco duro. Si no la tienes, XboxNX pone una propia, hecha de Liberation Sans (licencia libre SIL OFL). Si tienes la tuya en `Partition2`, no se toca.
- Si un programa se detiene solo, ahora se ve el motivo en pantalla y queda en `parada.txt`, sin la memoria del juego.

## 0.20.4

- **Los juegos ya pueden pasar a otro ejecutable**, como en un Xbox (`XLaunchNewImage`). Antes, al elegir «Obtener la actualización» en Halo 2, el juego se quedaba pegado: quería reiniciarse en su `update.xbe`. Ahora lo abre desde tu disco y, cuando la actualización queda instalada, arranca la versión nueva desde el disco duro.
- La actualización la baja cada jugador de Insignia con su propio disco original. XboxNX no trae archivos de Microsoft, no cambia la imagen del disco y ya no toma la 1.5 de h2nx.
- `reinicios.txt` anota a qué ejecutable pasa el juego.

## 0.20.3

- Insignia pide Halo 2 actualizado a la versión 1.5. Con la red en modo Insignia, XboxNX usa el ejecutable 1.5 que ya trae tu copia de h2nx (`switch/h2nx/game/default.xbe`): lo comprueba, lo copia a su carpeta y no cambia nada en h2nx ni en la imagen del disco. Sin Insignia se sigue usando el del disco.
- El perfil de Halo 2 de h2nx se copia aunque falten las claves del juego.
- Si un juego abre el menú del Xbox para actualizarse, ahora se dice en pantalla.
- `red.txt` anota la versión del juego.

## 0.20.2

- Insignia: la dirección de sus servidores se le pregunta a su DNS cada vez que arranca un juego, en vez de darla por sabida.
- Insignia: los pedidos de entrada salen por un puerto libre, como los de la prueba de conexión (que sí recibe respuesta). Solo la puerta de Xbox Live (3074) conserva el suyo.
- `red.txt` anota las direcciones que da el DNS, los errores al recibir y qué opciones usa h2nx (solo los nombres, nunca los valores).

## 0.20.1

- Insignia: XboxNX contesta él mismo los tres nombres con los que empieza Xbox Live. Así funciona también con proveedores de Internet que bloquean el DNS de Insignia.
- Insignia: encuentra las claves del juego en la carpeta de h2nx con cualquier nombre. Si faltan, `red.txt` dice qué archivos hay (solo nombres y tamaños).
- `red.txt` prueba la conexión al arrancar.
- XboxNX le pide el Wi-Fi al sistema mientras se juega en red, para que no lo suelte.

## 0.20.0

Reúne todo lo hecho en pruebas desde la 0.19.0.

**Gráficos**
- La imagen va directo a la pantalla con Vulkan, sin copias. Resolución interna de 1x a 3x.
- Los vertex programs del juego corren en la gráfica y se guardan: la segunda vez hay menos esperas.
- Arreglados en Halo 2: personajes sin cuerpo, sombras con un cuadro claro, puntos en paredes y suelos, el fondo del menú, los destellos y las luces rojas de la prueba de la mirada.
- El tranvía de Cairo Station ya no desaparece (parche).

**Velocidad**
- El traductor usa la mitad de instrucciones que antes. Halo 2 en combate pasó de 20–25 a 26–30 FPS en una OLED con la CPU a 1963 MHz.
- El sonido y la preparación de los dibujos ya no hacen esperar al juego.
- El juego no corre más rápido que en un Xbox.

**Red (nuevo, experimental)**
- System Link por Wi-Fi, con el mismo formato que h2nx.
- Insignia (Xbox Live), con la EEPROM, las claves y la cuenta de tu propia consola. Usa un disco aparte, así que tus partidas no se tocan. Todavía no se ha confirmado una conexión completa.

**Lo demás**
- Menú sobre el juego con − y + juntos.
- Se puede usar la EEPROM de tu consola.
- Arreglados: `acos` daba un valor inválido, cierres al volver de la pantalla directa y al hacer un volcado, y sonidos que se quedaban sin su aviso de fin.

## 0.19.0

- Primera versión que dibuja con Vulkan.

## 0.18.x

- Memoria plana para el traductor, dibujo en su propio hilo, sonido por la Switch, idioma, región y 16:9, y 250 funciones del kernel.
