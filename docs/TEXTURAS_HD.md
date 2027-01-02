# Texturas HD

*([English below](#hd-textures))*

Con **Menú → Pantalla → Texturas → HD** (así viene), XboxNX agranda solo las texturas del juego mientras juegas: bordes lisos y
más detalle en paredes, calles y ropa. No hay que preparar nada.

Para que se vea todavía mejor puedes hacer **un paquete**: las texturas del juego mejoradas en tu computadora con un programa de
inteligencia artificial. XboxNX las usa en lugar de las originales.

## Hacer un paquete

1. En la Switch: **+ y −** → **Pantalla** → **Texturas** → **HD, y guardar las del juego**.
2. Juega un rato por los lugares que quieras mejorar. Cada textura que se ve queda en la SD, en
   `switch/XboxNX/texturas/<juego>/originales/`. `<juego>` es el número del juego: el de GTA San Andreas es `545400A4`.
3. Copia la carpeta `originales` a la computadora.
4. Agranda todas las imágenes al **cuádruple (4x)** con un programa que trabaje carpetas enteras. [Upscayl](https://upscayl.org) es
   gratuito, de código abierto, y sirve para Windows, Mac y Linux: activa **Batch Upscayl**, elige la carpeta
   y pulsa **Upscayl**. Que guarde en **PNG**. Necesita una tarjeta gráfica compatible con Vulkan.
5. Copia las imágenes nuevas a `switch/XboxNX/texturas/<juego>/hd/`.
6. En el menú, deja **Texturas** en **HD** y abre el juego otra vez.

- **El nombre importa:** tiene que empezar con los 16 números y letras del original. Lo que el programa agregue detrás no molesta.
- PNG normales, de 8 bits. Las de más de 1024 puntos de lado se reducen: la memoria de la gráfica es la del juego.
- Puedes cambiar solo algunas. Las que falten las agranda XboxNX. También puedes retocarlas a mano.
- `resumen.txt` dice cuántas usó.

**Las texturas son de quien hizo el juego.** Haz el paquete con las de tu propio disco y para ti; no lo publiques.

---

# HD textures

With **Menu → Display → Textures → HD** (the default), XboxNX enlarges the game's textures by itself while you play.

To go further, make **a pack**: the game's textures improved on your computer with an AI upscaler.

1. On the Switch: **+ and −** → **Display** → **Textures** → **HD, and save the game's own**.
2. Play around the places you want to improve. Each texture on screen is saved to `switch/XboxNX/texturas/<game>/originales/` on the
   SD card (`<game>` is its title number; GTA San Andreas is `545400A4`).
3. Copy the `originales` folder to your computer.
4. Enlarge every image **4x** with a program that takes whole folders. [Upscayl](https://upscayl.org) is free and open source
   (turn on **Batch Upscayl**); it needs a Vulkan graphics card. Save as **PNG**.
5. Copy the new images to `switch/XboxNX/texturas/<game>/hd/`. Their names must start with the same 16 characters.
6. Set **Textures** to **HD** and open the game again.

Anything missing from the pack is enlarged by XboxNX. **The textures belong to the game's makers:** use the ones from your own disc, for
yourself, and do not publish them.
