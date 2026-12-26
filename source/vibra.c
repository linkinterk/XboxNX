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

/* Los actuadores del control en uso; 0 si no hay. */
static int aparatos(HidVibrationDeviceHandle h[2])
{
    static const struct {
        HidNpadIdType id;
        u32 estilo;
        int n;
    } t[] = {{HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey, 2}, {HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual, 2},
             {HidNpadIdType_No1, HidNpadStyleTag_NpadJoyLeft, 1}, {HidNpadIdType_No1, HidNpadStyleTag_NpadJoyRight, 1},
             {HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld, 2}};
    static HidVibrationDeviceHandle g[5][2];
    static bool hecho[5];
    for (int i = 0; i < 5; i++) {
        if (!(hidGetNpadStyleSet(t[i].id) & t[i].estilo)) {
            continue;
        }
        if (!hecho[i]) {
            if (R_FAILED(hidInitializeVibrationDevices(g[i], t[i].n, t[i].id, (HidNpadStyleTag)t[i].estilo))) {
                continue;
            }
            hecho[i] = true;
        }
        memcpy(h, g[i], sizeof(g[i]));
        return t[i].n;
    }
    return 0;
}

void vibra_tick(unsigned nivel, uint16_t grande, uint16_t chico)
{
    static float p_b, p_a;
    static u64 cuando;
    float b, a;
    u64 t = ahora();
    if (t < g_prueba) {
        grande = chico = 0xC000;
    }
    vibra_mapa(nivel, grande, chico, &b, &a);
    bool igual = b == p_b && a == p_a;
    if (igual && ((b == 0 && a == 0) || t - cuando < REPETIR_NS)) {
        return;
    }
    HidVibrationDeviceHandle h[2];
    int n = aparatos(h);
    if (n) {
        HidVibrationValue v[2];
        for (int i = 0; i < 2; i++) {
            v[i].amp_low = b, v[i].freq_low = 160.0f, v[i].amp_high = a, v[i].freq_high = 320.0f;
        }
        if (R_FAILED(hidSendVibrationValues(h, v, n))) {
            return; /* otra vez en la vuelta que sigue */
        }
    }
    p_b = b, p_a = a, cuando = t;
}

void vibra_probar(void) { g_prueba = ahora() + 250000000ull; }

bool vibra_permitida(void)
{
    bool si = true;
    return R_FAILED(hidIsVibrationPermitted(&si)) || si;
}
#endif
