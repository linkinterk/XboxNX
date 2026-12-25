/*
 * XboxNX — la red del Xbox (v0.23.0). Ver net.c.
 */
#ifndef XBOXNX_NET_H
#define XBOXNX_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct Kernel;

enum { NET_OFF, NET_LINK, NET_LIVE }; /* apagada, System Link, System Link e Insignia */

/* Lo elegido en el menú: vale desde el próximo arranque del juego. */
void net_set_mode(int mode);
int net_mode(void);
/* Un juego arranca (hw_init) o termina. dir: donde va red.txt ("" ninguno). */
void net_set_log(const char *path);
void net_attach(struct Kernel *k);
/* v0.20.4: el próximo net_attach sigue el mismo red.txt (el juego se reinició solo) */
void net_log_keep(void);
void net_detach(void);
void net_exit(void);
bool net_sockets(void); /* v0.20.16: la red de la Switch lista (la suelta net_exit) */
bool net_on(void); /* con un juego en marcha y la red encendida */

/* La tarjeta (0xFEF00000, IRQ 4), en el hilo del juego. */
uint32_t net_read(uint32_t off, int size);
void net_write(struct Kernel *k, uint32_t off, int size, uint32_t v);
void net_tick(struct Kernel *k); /* entrega lo recibido */
bool net_irq(void);

/* Una línea para el menú y resumen.txt (sin direcciones). */
void net_status(char *o, size_t n);

#endif
