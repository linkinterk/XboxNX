/* v0.22.3 — vigía de Halo 2 (4D530064): quién borra un aparato en marcha.
 *
 * En Cairo Station el tranvía desaparece en el segundo paso de su viaje, con
 * la posición y la velocidad correctas, y los que van arriba caen. Ningún guion
 * del nivel lo borra, y con la misma RAM el paso del juego (game_tick) no lo
 * hace ni en Unicorn ni con este JIT. Falta saber quién llama a object_delete:
 * se anota en borrados.txt la pila de cada llamada. Mientras tanto (un PARCHE,
 * no el arreglo) el tranvía en marcha no se borra.
 *
 * Tres funciones del juego empiezan con int 0x3F y un ordinal propio; lo que
 * pisaba (6 bytes) se hace aquí. Solo si los bytes son exactamente los de esta
 * versión del juego. */
#define VIGIA_ORD 0x3F8u
#define H2_OBJECTS 0x4E0300u
#define H2_TIME    0x510C54u
static const struct {
    uint32_t va, pop;
    uint8_t was[6];
} g_vigia[3] = {
    {0xB8540u, 4, {0x8B, 0x0D, 0x00, 0x03, 0x4E, 0x00}},  /* object_delete(obj): mov ecx, [objects] */
    {0xB83B0u, 8, {0x8B, 0x0D, 0x00, 0x03, 0x4E, 0x00}},  /* borrar ya (obj, 1): igual */
    {0xB8460u, 8, {0x53, 0x55, 0x8B, 0x6C, 0x24, 0x0C}},  /* soltar su memoria (obj, 1): push ebx; push ebp; mov ebp, [esp+12] */
};
static unsigned g_vigia_lines, g_vigia_n;
static uint32_t g_vigia_tick;

static bool vigia_install(Vm *vm)
{
    g_vigia_lines = g_vigia_n = 0;
    g_vigia_tick = 0;
    for (unsigned i = 0; i < 3; i++) {
        uint8_t b[6];
        if (!vm_read(vm, g_vigia[i].va, b, 6) || memcmp(b, g_vigia[i].was, 6)) {
            return false;
        }
    }
    for (unsigned i = 0; i < 3; i++) {
        uint8_t b[6] = {0xCD, 0x3F, (uint8_t)(VIGIA_ORD + i), (uint8_t)((VIGIA_ORD + i) >> 8), 0x90, 0x90};
        vm_write(vm, g_vigia[i].va, b, 6);
    }
    return true;
}

static float vigia_f(const Vm *vm, uint32_t va)
{
    uint32_t u = vm_rd32(vm, va);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static FILE *vigia_file(void)
{
#ifdef __SWITCH__
    return fopen("sdmc:/switch/XboxNX/borrados.txt", g_vigia_lines ? "a" : "w");
#else
    const char *p = getenv("XBOXNX_BORRADOS");
    return p ? fopen(p, g_vigia_lines ? "a" : "w") : NULL;
#endif
}

static bool vigia_call(Cpu *c, unsigned i)
{
    const Vm *vm = c->vm;
    uint32_t esp = c->r[R_ESP], ret = vm_rd32(vm, esp), h = vm_rd32(vm, esp + 4);
    uint32_t e = vm_rd32(vm, vm_rd32(vm, H2_OBJECTS) + 0x44) + (h & 0xFFFFu) * 12u;
    uint32_t hd = vm_rd32(vm, e), p = vm_rd32(vm, e + 8);
    bool keep = false;
    if ((h & 0xFFFFu) < 0x800u && (hd & 0xFFFFu) == h >> 16 && (hd >> 24) == 7u && vm_host(vm, p)) {
        float vel = vigia_f(vm, p + 0x144), rad = vigia_f(vm, p + 0x3C);
        uint32_t tick = vm_rd32(vm, vm_rd32(vm, H2_TIME) + 8);
        bool moving = vm_rd32(vm, p + 0x13C) != 0xFFFFFFFFu && vel != 0.0f;
        if (tick != g_vigia_tick) {
            g_vigia_tick = tick;
            g_vigia_n = 0;
        }
        /* el tranvía: radio 2,25; más de 20 veces en un paso es que se está
         * cerrando el nivel: que siga */
        keep = moving && rad == 2.25f && !(hd & 0x100000u) && ++g_vigia_n <= 20;
        FILE *f;
        if (g_vigia_lines < 60 && (moving || i == 0) && (f = vigia_file())) {
            fprintf(f, "%s paso %u objeto %08X tag %08X marcas %02X radio %.2f en %.2f %.2f %.2f · posición %.5f velocidad %.5f%s\n",
                    i == 0 ? "borrar" : i == 1 ? "borrar ya" : "soltar", (unsigned)tick, (unsigned)h,
                    (unsigned)vm_rd32(vm, p), (unsigned)(hd >> 16 & 0xFF), (double)rad, (double)vigia_f(vm, p + 0x30),
                    (double)vigia_f(vm, p + 0x34), (double)vigia_f(vm, p + 0x38), (double)vigia_f(vm, p + 0x140),
                    (double)vel, keep ? " · NO se borró (parche)" : "");
            fprintf(f, " registros");
            for (unsigned k = 0; k < 8; k++) {
                fprintf(f, " %08X", (unsigned)c->r[k]);
            }
            /* lo que en la pila puede ser una vuelta: código, después de un call */
            fprintf(f, "\n llamado desde %08X", (unsigned)ret);
            for (unsigned k = 1, n = 0; k < 6000 && n < 40; k++) {
                uint32_t v = vm_rd32(vm, esp + k * 4);
                uint8_t q[7];
                if (v < 0x12000u || v >= 0x379000u || !vm_read(vm, v - 7, q, 7)) {
                    continue;
                }
                if (q[2] == 0xE8 || (q[5] == 0xFF && (q[6] & 0x38) == 0x10) || (q[4] == 0xFF && (q[5] & 0x38) == 0x10) ||
                    (q[1] == 0xFF && (q[2] & 0x38) == 0x10)) {
                    fprintf(f, " %X", (unsigned)v);
                    n++;
                }
            }
            fprintf(f, "\n");
            fclose(f);
            g_vigia_lines++;
        }
    }
    if (keep) {
        c->r[R_EAX] = 0;
        c->r[R_ESP] = esp + 4 + g_vigia[i].pop;
        c->eip = ret;
        return true;
    }
    if (i < 2) {
        c->r[R_ECX] = vm_rd32(vm, H2_OBJECTS);
    } else {
        vm_wr32(c->vm, esp - 4, c->r[R_EBX]);
        vm_wr32(c->vm, esp - 8, c->r[R_EBP]);
        c->r[R_EBP] = h;
        c->r[R_ESP] = esp - 8;
    }
    c->eip = g_vigia[i].va + 6;
    return true;
}
