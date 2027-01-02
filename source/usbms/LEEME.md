# libusbhsfs, para leer memorias USB

De [DarkMatterCore/libusbhsfs](https://github.com/DarkMatterCore/libusbhsfs), versión 0.2.10,
commit `3b897ed6a79c910aa3f13693f17b80afb802b3b5`. Habla con la memoria (USB Mass Storage) y
monta sus particiones como `ums0:`, `ums1:`...

- Licencia: ISC ([LICENSE_ISC.md](LICENSE_ISC.md)). Con NTFS (`GPL_BUILD`, que usa NTFS-3G),
  GPLv2 o posterior ([LICENSE_GPLv2+.md](LICENSE_GPLv2+.md)). XboxNX es GPL-3.0-or-later.
- `fatfs/` es [FatFs](http://elm-chan.org/fsw/ff/) de ChaN, con su licencia en `ff.c`.

## Lo que cambia aquí

Marcado con `XboxNX` en el código:

- `fatfs/ff_dev.c`: un archivo grande abierto para leer guarda la lista de sus tramos
  (`FF_USE_FASTSEEK`). Sin eso, cada salto dentro de una ISO recorría la tabla del disco desde
  el principio. Y `fstat()` dice el tamaño.
- `fatfs/diskio.c`: los sectores sueltos (la tabla y las carpetas) se leen de 32 KB en 32 KB.
- `fatfs/ff.c`: cerrar un archivo de un volumen de solo lectura devolvía error.
- `usbhsfs_mount.c`, `usbhsfs_manager.c`: sin EXT (lwext4), y sin contar el espacio libre de un NTFS.
- `usb_common.h`: unos nombres que los libnx nuevos ya traen.

No se incluye `lwext4/` ni los ejemplos.
