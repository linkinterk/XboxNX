/* v0.20.16: las versiones publicadas en GitHub: ver si hay una nueva, e
 * instalar esa o volver a una anterior desde la Switch. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ACT_REPO "linkinterk/XboxNX"
#define ACT_MAX  40

typedef struct {
    char version[24];   /* sin la v */
    char date[12];      /* AAAA-MM-DD */
    char url[200];
    uint32_t size;
    uint8_t sha[32];
    bool sha_ok;        /* GitHub dio la firma */
} ActVersion;

typedef enum { ACT_NADA, ACT_BUSCANDO, ACT_LISTA, ACT_BAJANDO, ACT_INSTALADA, ACT_ERROR } ActEstado;

/* path: el .nro que está corriendo; asset: el nombre del archivo de cada
 * versión; version: la que corre. */
void act_init(const char *path, const char *asset, const char *version);
bool act_buscar(void);          /* en otro hilo; false: ya hay algo en marcha */
bool act_instalar(int i);       /* baja la versión i, la comprueba y la pone */
void act_parar(void);           /* corta lo que haya en marcha y espera al hilo */
void act_exit(void);
bool act_red(void);             /* deja listas la red y libcurl (también para enviar.c); desde cualquier hilo */
ActEstado act_estado(void);
int act_cuantas(void);          /* con ACT_BUSCANDO o ACT_NADA: 0 */
const ActVersion *act_version(int i);
const char *act_nueva(void);    /* la más nueva, si es más nueva que la que corre; NULL si no */
const char *act_path(void);     /* el .nro que se cambia */
const char *act_instalada(void);/* la que quedó puesta en esta sesión, o NULL */
unsigned act_avance(void);      /* por mil */
const char *act_error(void);
unsigned act_cambios(void);     /* sube cuando hay algo que volver a dibujar */
int act_comparar(const char *a, const char *b);

/* para las pruebas */
int act_leer_lista(const char *json, size_t n, const char *asset, ActVersion *v, int max);
void act_sha256(const void *p, size_t n, uint8_t out[32]);
