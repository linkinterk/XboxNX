/*
 * XboxNX — v0.20.12: la salida al menú homebrew.
 *
 * El cargador (hbloader, o el de los accesos directos de sphaira) abre el
 * programa siguiente en este mismo proceso y en el mismo montón. El de sphaira
 * lee el archivo con todo el montón como búfer: una sola página que siga
 * prestada, sin caché o en uso por la GPU hace fallar la lectura y se cierra
 * todo. Aquí, con todo ya cerrado, se revisa el montón, se suelta lo que quede
 * y se anota en salida.txt.
 */
#ifndef XBOXNX_SALIDA_H
#define XBOXNX_SALIDA_H

/* El programa que se abre después (NULL: el que diga el cargador). Se le pasa
 * al cargador al final, solo si el montón quedó limpio. */
void salida_next(const char *nro);

#endif
