/*
 * XboxNX — invitar un cafecito (v0.20.63): por dónde se le puede mandar algo a
 * quien hace XboxNX. Son direcciones públicas, solo para recibir; XboxNX no
 * cobra, no pide datos ni se conecta a nada: muestra un código QR y ya.
 */
#ifndef XBOXNX_CAFE_H
#define XBOXNX_CAFE_H

typedef struct CafeVia {
    const char *nombre; /* "PayPal", "USDT" */
    const char *red;    /* la red de la moneda ("" en PayPal) */
    const char *dir;    /* lo que se lee y se copia ("": no se muestra esta vía) */
    const char *antes;  /* lo que va delante de la dirección en el código QR */
} CafeVia;

int cafe_vias(void); /* 0: ni aviso ni fila en el menú */
const CafeVia *cafe_via(int i);
void cafe_pon(const CafeVia *v, int n); /* otras, para las vistas previas (NULL: las de siempre) */

#endif
