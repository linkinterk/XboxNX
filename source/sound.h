/*
 * XboxNX — etapa 3h: el sonido del Xbox por la Switch (audout).
 */
#ifndef XBOXNX_SOUND_H
#define XBOXNX_SOUND_H

#include <stdbool.h>
#include <stdint.h>

/* Conecta la salida del APU y empieza audout (una vez, al abrir la app). */
bool sound_init(void);
void sound_exit(void);
/* Encender / apagar (A en el registro, con el juego corriendo). */
void sound_set_on(bool on);
bool sound_on(void);
/* v0.20.67: si el juego va lento, el sonido sigue a su velocidad (true, como en un
 * Xbox) o va más lento con la imagen (false, como antes). */
void sound_set_propio(bool on);
bool sound_propio(void);
/* v0.20.29: para resumen.txt (muestras por canal; empalmes, cuántos; forzados: los
 * que no pudieron esperar un buen lugar) */
typedef struct SoundStats {
    uint64_t salio, callado, perdido, repetido, saltado;
    int64_t alargado; /* v0.20.50: muestras de más por tocar un poco más despacio (o de menos) */
    uint32_t empalmes, forzados;
} SoundStats;
void sound_stats(SoundStats *s);
/* Una línea para la pantalla. */
const char *sound_info(void);
#ifndef __SWITCH__
/* PC: sacar lo que hay en el anillo (pruebas). */
unsigned sound_take(int16_t *out, unsigned n);
/* v0.18.76: la salida estirada (n múltiplo de 256) y meter muestras como el APU. */
void sound_render_test(int16_t *out, unsigned n);
void sound_ritmo_test(void); /* v0.20.67: que el chip siga a la salida, como en la Switch */
void sound_push_test(const int16_t *st, unsigned n);
#endif

#endif
