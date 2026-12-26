# Jugar en línea: Insignia (Xbox Live)

[Insignia](https://insignia.live) es el reemplazo gratis de Xbox Live para la Xbox
original. Cada persona necesita **su propia consola registrada y su propia cuenta**:
XboxNX no trae ninguna. Se crean una sola vez en una computadora, con el emulador xemu,
y después se pasan a la Switch. Para la campaña y para System Link no hace falta nada de esto.

**Lo más fácil es abrir la guía interactiva**, que además saca los datos sola:

- desde XboxNX: en la biblioteca, **+ y −** → **Red** → **Preparar Insignia, paso a paso**, y abre en la
  computadora la dirección que sale en la consola;
- o baja `Preparar_Insignia.html` de [Releases](../../../releases/latest) y ábrelo con el navegador.

## Lo que vas a usar

| Qué | De dónde |
|---|---|
| xemu, el emulador para computadora | [xemu.app](https://xemu.app) |
| `Insignia-Setup.iso`, para registrar la consola | [Insignia Setup Assistant](https://github.com/insignia-live/setup-assistant-releases/releases) |
| Código de suscripción (gratis, llega al correo) | [insignia.live](https://insignia.live) |
| DNS de Insignia | **primario `46.101.64.175`**, secundario `1.1.1.1` (o `8.8.8.8`) |
| EEPROM | la genera xemu sola, o a mano en el [Xbox EEPROM Editor](https://eeprom.xboxarchive.org) |
| ROM de arranque (MCPX) y BIOS | de tu propia Xbox: [cuáles pide xemu](https://xemu.app/docs/required-files/) |
| Disco duro de Xbox con el menú oficial | de tu propia Xbox. El que ofrece xemu no trae ese menú, y ahí se crea la cuenta |
| ISO de Halo 2 | de tu disco |

Los archivos de Microsoft (MCPX, BIOS, menú y juegos) no están en este proyecto ni hay enlaces para bajarlos.

## Pasos en la computadora

1. **Pide tu código** en insignia.live, con tu correo.
2. **Prepara xemu.** En *Machine → Settings → System*: MCPX, BIOS y disco duro. Deja *EEPROM* vacío y xemu genera
   una nueva, solo tuya (`eeprom.bin`). Para hacerla a mano: en el Xbox EEPROM Editor pulsa cada botón *Generate*,
   luego *Download EEPROM*, y elige ese archivo en xemu. Si ya tienes una Xbox registrada, usa la suya.
   En *Network*, enciende la red en modo NAT. Cierra xemu y ábrelo otra vez.
3. **Pon los DNS de Insignia.** Arranca xemu sin disco y, en el menú de Xbox, *Settings → Network Settings → DNS*:
   cambia de *Automatic* a **Manual**.

   | | |
   |---|---|
   | Primary DNS | `46.101.64.175` |
   | Secondary DNS | `1.1.1.1` |

   Sin esto no hay conexión, y es lo que más se olvida. El menú tiene que ser la versión `D:1.00.5960.01`; si es más
   viejo, abre Halo 2 y elige Xbox Live para que lo actualice.
4. **Registra la consola.** *Machine → Load Disc*, `Insignia-Setup.iso`, **Register Xbox**. Saca el disco y reinicia.
   Desde aquí no cambies la EEPROM.
5. **Crea la cuenta.** En el menú de Xbox, *Xbox Live*, cuenta nueva: tu gamertag, el código y el mismo correo. Si pide
   datos de pago, son de relleno: no pongas una tarjeta de verdad. Si ya tienes cuenta, usa *Account Recovery*
   ([guía de Insignia](https://insignia.live/guide/recover)).
6. **Pruébala.** Abre Halo 2 en xemu y entra a Xbox Live. Si ahí no entra, en la Switch tampoco: revisa los DNS. Si están
   bien, puede que tu proveedor de Internet no deje usar otros DNS: Insignia tiene
   [un programa para eso](https://github.com/insignia-live/insigniaDNS).
7. **Saca las claves del juego.** Con Halo 2 abierto en xemu, tecla `` ` `` (o *Debug → Monitor*), y escribe:

   ```
   pmemsave 0 0x4000000 halo2.ram
   ```

   Queda en la carpeta de xemu.
8. **Cierra xemu**, para que el disco duro quede guardado.
9. **En la guía interactiva** elige los tres archivos: `eeprom.bin`, el disco duro (`.qcow2` o `.img`) y `halo2.ram`.
   No se suben a Internet: el navegador lee solo lo necesario, menos de 9 KB. Después, **Enviar a la consola**, o
   **Guardar para copiar a mano** y copia la carpeta `switch` a la raíz de la SD.

En *Machine → Settings → System* de xemu se ve dónde están `eeprom.bin` y el disco duro. En Windows, `eeprom.bin` suele
estar en `%APPDATA%\xemu\xemu`.

## En la Switch

1. **Red → Red del Xbox: Insignia** (o **A** en la pantalla *Preparar Insignia*, cuando está todo).
   Los DNS los pone XboxNX solo: no cambies los de la Switch.
2. Abre Halo 2 y entra a Xbox Live. La primera vez pide una actualización: acéptala. Se baja de Insignia, el juego se
   vuelve a abrir en la versión 1.5, y tu ISO queda igual.

## Los archivos

Van en `sd:/switch/XboxNX/`. El resto (`hdd_live/`, con la actualización y los perfiles) lo crea XboxNX.

| Archivo | Qué es |
|---|---|
| `eeprom_live.bin` | la EEPROM de tu consola (256 bytes) |
| `cuenta_live.bin` | los sectores 8 a 23 del disco, donde está tu cuenta (8 KB) |
| `claves_4D530064.bin` | las claves con que firma Halo 2 (288 bytes: LAN, firma y 16 alternas). Con otro juego cambia el número, que es su Title ID |

Si ya juegas en línea con h2nx en la misma SD, XboxNX los copia de ahí la primera vez, con tus perfiles de Halo 2. En la
carpeta de h2nx solo lee.

## Cuidado

- **No compartas esos archivos, `hdd_live/` ni `volcados/`**: son tu consola y tu cuenta. Quien los tenga puede entrar como
  si fuera tú. Cuando la Switch ya entre, borra `halo2.ram` de la computadora.
- **No uses la misma consola en xemu y en la Switch a la vez.**
- **Juega limpio.** Insignia puede quitarle el acceso a quien quiera. No hizo XboxNX ni lo respalda.
- El arreglo del tranvía de la campaña de Halo 2 es para la versión del disco: para la campaña, juega con la red apagada o
  en System Link.
- Sin una EEPROM válida, nada sale a Internet. `red.txt` no guarda contenidos, claves, serie ni MAC.
