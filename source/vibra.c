/*
 * XboxNX v0.20.26 — la vibración (GPL-3).
 *
 * El juego manda la fuerza de los dos motores en el reporte de salida del
 * control (source/usb/xid.c). La Switch no tiene motores sino actuadores que
 * vibran en dos bandas a la vez: el motor grande va a la baja y el chico a la
 * alta, cerca de las dos resonancias del Joy-Con (160 y 320 Hz).
 */
#ifdef __SWITCH__
#include <switch.h>
#endif
#include <stdbool.h>
#include <string.h>

#include "vibra.h"

void vibra_mapa(unsigned nivel, uint16_t grande, uint16_t chico, float *baja, float *alta)
{
    static const float k[VIBRA_N] = {0.0f, 0.35f, 0.65f, 1.0f};
    float f = k[nivel < VIBRA_N ? nivel : VIBRA_NORMAL];
    /* por debajo de un décimo no se siente: lo poco que pide un juego (el roce
     * de un coche) empieza ahí */
    *baja = grande ? f * (0.1f + 0.9f * (float)grande / 65535.0f) : 0.0f;
    *alta = chico ? f * (0.1f + 0.9f * (float)chico / 65535.0f) : 0.0f;
}

#ifdef __SWITCH__
#define REPETIR_NS 400000000ull /* lo mismo otra vez: por si se cambió de control */

static u64 g_prueba; /* hasta cuándo dura el toque del menú */

static u64 ahora(void) { return armTicksToNs(armGetSystemTick()); }

/* Los actuadores del control en uso por ese jugador; 0 si no hay. El 1 es también
 * el de los Joy-Con puestos en la consola. */
static int aparatos(unsigned j, HidVibrationDeviceHandle h[2])
{
    static const struct {
        u32 estilo;
        int n;
    } t[] = {{HidNpadStyleTag_NpadFullKey, 2}, {HidNpadStyleTag_NpadJoyDual, 2}, {HidNpadStyleTag_NpadJoyLeft, 1},
             {HidNpadStyleTag_NpadJoyRight, 1}, {HidNpadStyleTag_NpadHandheld, 2}};
    static HidVibrationDeviceHandle g[4][5][2];
    static bool hecho[4][5];
    for (int i = 0; i < (j ? 4 : 5); i++) {
        const HidNpadIdType id = i == 4 ? HidNpadIdType_Handheld : (HidNpadIdType)(HidNpadIdType_No1 + j);
        if (!(hidGetNpadStyleSet(id) & t[i].estilo)) {
            continue;
        }
        if (!hecho[j][i]) {
            if (R_FAILED(hidInitializeVibrationDevices(g[j][i], t[i].n, id, (HidNpadStyleTag)t[i].estilo))) {
                continue;
            }
            hecho[j][i] = true;
        }
        memcpy(h, g[j][i], sizeof(g[j][i]));
        return t[i].n;
    }
    return 0;
}

void vibra_tick(unsigned jugador, unsigned nivel, uint16_t grande, uint16_t chico)
{
    static struct {
        float b, a;
        u64 cuando;
    } antes[4];
    float b, a;
    u64 t = ahora();
    if (jugador >= 4) {
        return;
    }
    if (t < g_prueba) {
        grande = chico = 0xC000;
    }
    vibra_mapa(nivel, grande, chico, &b, &a);
    bool igual = b == antes[jugador].b && a == antes[jugador].a;
    if (igual && ((b == 0 && a == 0) || t - antes[jugador].cuando < REPETIR_NS)) {
        return;
    }
    HidVibrationDeviceHandle h[2];
    int n = aparatos(jugador, h);
    if (n) {
        HidVibrationValue v[2];
        for (int i = 0; i < 2; i++) {
            v[i].amp_low = b, v[i].freq_low = 160.0f, v[i].amp_high = a, v[i].freq_high = 320.0f;
        }
        if (R_FAILED(hidSendVibrationValues(h, v, n))) {
            return; /* otra vez en la vuelta que sigue */
        }
    }
    antes[jugador].b = b, antes[jugador].a = a, antes[jugador].cuando = t;
}

void vibra_probar(void) { g_prueba = ahora() + 250000000ull; }

bool vibra_permitida(void)
{
    bool si = true;
    return R_FAILED(hidIsVibrationPermitted(&si)) || si;
}
#endif
