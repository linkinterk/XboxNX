/* v0.20.19: mandar los registros (texto) a un repositorio PRIVADO de GitHub del
 * dueño de la consola, para no sacarlos de la tarjeta a mano.
 *
 * Solo funciona si existe switch/XboxNX/github_token.txt con un token de GitHub
 * de los limitados (github_pat_...), hecho por el dueño y con permiso sobre ese
 * repositorio nada más. Sin ese archivo no se manda nada a ningún lado. El
 * repositorio es <usuario del token>/XboxNX-registros; si es público, no se manda.
 *
 * Van solo los registros de texto de la lista de enviar.c y, si el dueño captura
 * un cuadro, esa captura (lleva la RAM del juego: el que llama no la manda con
 * Insignia encendido si el juego usa Xbox Live, porque ahí estarían los datos de su
 * cuenta; y de las demás se borra lo que diga env_tapa). Nunca la
 * EEPROM, las claves, los volcados enteros, las partidas ni la ISO. En el
 * repositorio queda solo lo último. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ENV_REPO "XboxNX-registros"

typedef enum { ENV_NADA, ENV_ENVIANDO, ENV_LISTO, ENV_ERROR } EnvEstado;

/* dir: la carpeta de los registros, terminada en /. Al abrir la app: si hay
 * token, junta lo que dejó la sesión anterior (antes de que se escriba encima)
 * y lo manda en otro hilo. */
void env_init(const char *dir, const char *version);
bool env_hay(void);                 /* hay un token bien escrito */
bool env_enviar(const char *por);   /* junta y manda lo que cambió; por: qué pasó */
bool env_captura(const char *dir);  /* la captura de esa carpeta: cuadro.bin, cuadro_ram.bin y cuadro_estado.bin */
/* v0.20.52: antes de mandar un pedazo de la RAM (sin límites de alineación), borrar
 * en él lo que sea de la consola: cada cosa, de 16 bytes o menos */
void env_tapa(void (*fn)(uint8_t *p, size_t n));
void env_exit(void);                /* corta lo que haya; lo que faltó sale la próxima vez */
EnvEstado env_estado(void);
void env_texto(char *o, size_t n);  /* para la pantalla; "" si no hay nada que decir */
unsigned env_cambios(void);         /* sube cuando hay algo que volver a dibujar */

/* para las pruebas */
bool env_token_ok(const char *t);
size_t env_sin_ip(char *p, size_t n);
size_t env_sin_bytes(char *p, size_t n);
size_t env_base64(const void *p, size_t n, char *o);
#ifdef ENV_PRUEBA
void env_prueba(const char *api);   /* otra dirección en vez de la de GitHub */
#endif
