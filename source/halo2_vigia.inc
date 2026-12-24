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
#define VIGIA_ORD 0x3E8u /* v0.22.11: 0x3FC en adelante son del núcleo (kernel.h) */
#define VIGIA_N 5u
_Static_assert(VIGIA_ORD >= 512u && VIGIA_ORD + VIGIA_N <= 0x3FCu, "los ganchos chocan con el núcleo");
#define H2_OBJECTS 0x4E0300u
#define H2_TIME    0x510C54u
static const struct {
    uint32_t va, pop;
    uint8_t was[6];
} g_vigia[VIGIA_N] = {
    {0xB8540u, 4, {0x8B, 0x0D, 0x00, 0x03, 0x4E, 0x00}},  /* object_delete(obj): mov ecx, [objects] */
    {0xB83B0u, 8, {0x8B, 0x0D, 0x00, 0x03, 0x4E, 0x00}},  /* borrar ya (obj, 1): igual */
    {0xB8460u, 8, {0x53, 0x55, 0x8B, 0x6C, 0x24, 0x0C}},  /* soltar su memoria (obj, 1): push ebx; push ebp; mov ebp, [esp+12] */
    {0x137FE0u, 0, {0xB8, 0x48, 0x40, 0x00, 0x00, 0xE8}}, /* v0.22.8: cada paso del juego: mov eax, 0x4048 */
    {0x37DEF9u, 0x20, {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C}}, /* v0.22.11: DirectSound, el ángulo de un sonido: push ebp; mov ebp, esp; sub esp, 12 */
};
static unsigned g_vigia_lines, g_vigia_n;
static uint32_t g_vigia_tick;
/* v0.22.8: el tranvía de Cairo Station (01a) no lo borra ningún guion, así que
 * no se borra nunca (la v0.22.3 solo lo cuidaba con velocidad distinta de 0: si
 * lo borraban justo antes de arrancar, se iba igual). Y una caja negra: qué le
 * pasa paso a paso, en vagon.txt. */
#define H2_TRAM_TAG 0xE47B0306u
static struct {
    uint32_t h, hd, fl, zone, last_tick;
    float pos, vel, xyz[3];
    unsigned lines;
} g_vagon;
static struct { uint32_t tick, h, ret; uint8_t how, type; } g_vagon_del[16];
static unsigned g_vagon_ndel;
static unsigned g_snd_lines; /* v0.22.11: sonido.txt */

static bool vigia_install(Vm *vm)
{
    g_vigia_lines = g_vigia_n = 0;
    g_vigia_tick = 0;
    g_vagon_ndel = 0;
    g_snd_lines = 0;
    memset(&g_vagon, 0, sizeof g_vagon);
    for (unsigned i = 0; i < VIGIA_N; i++) {
        uint8_t b[6];
        if (!vm_read(vm, g_vigia[i].va, b, 6) || memcmp(b, g_vigia[i].was, 6)) {
            return false;
        }
    }
    for (unsigned i = 0; i < VIGIA_N; i++) {
        uint8_t b[6] = {0xCD, 0x3F, (uint8_t)(VIGIA_ORD + i), (uint8_t)((VIGIA_ORD + i) >> 8), 0x90, 0x90};
        vm_write(vm, g_vigia[i].va, b, i == 3 ? 5 : 6);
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

static void vagon_line(const char *what)
{
    if (g_vagon.lines >= 400) {
        return;
    }
#ifdef __SWITCH__
    FILE *f = fopen("sdmc:/switch/XboxNX/vagon.txt", g_vagon.lines ? "a" : "w");
#else
    const char *n = getenv("XBOXNX_VAGON");
    FILE *f = n ? fopen(n, g_vagon.lines ? "a" : "w") : NULL;
#endif
    if (f) {
        fprintf(f, "paso %u %s: objeto %08X cabecera %08X marcas %08X zona %08X en %.2f %.2f %.2f · posición %.5f velocidad %.5f\n",
                (unsigned)g_vagon.last_tick, what, (unsigned)g_vagon.h, (unsigned)g_vagon.hd, (unsigned)g_vagon.fl,
                (unsigned)g_vagon.zone, (double)g_vagon.xyz[0], (double)g_vagon.xyz[1], (double)g_vagon.xyz[2],
                (double)g_vagon.pos, (double)g_vagon.vel);
        fclose(f);
    }
    g_vagon.lines++;
}

/* Al empezar cada paso del juego. */
static void vagon_tick(const Vm *vm)
{
    uint32_t objs = vm_rd32(vm, H2_OBJECTS), tm = vm_rd32(vm, H2_TIME);
    if (!objs || !tm) {
        return;
    }
    uint32_t tab = vm_rd32(vm, objs + 0x44), tick = vm_rd32(vm, tm + 8);
    if (!vm_host(vm, tab)) {
        return;
    }
    if (!g_vagon.h) {
        if (tick % 30u) {
            return;
        }
        for (uint32_t k = 0; k < 0x800u; k++) {
            uint32_t hd = vm_rd32(vm, tab + k * 12), p = vm_rd32(vm, tab + k * 12 + 8);
            if ((hd & 0xFFFFu) && (hd >> 24) == 7u && vm_host(vm, p) && vm_rd32(vm, p) == H2_TRAM_TAG &&
                vigia_f(vm, p + 0x3C) == 2.25f) {
                g_vagon.h = hd << 16 | k;
                break;
            }
        }
        if (!g_vagon.h) {
            return;
        }
        g_vagon.hd = 0;
    }
    uint32_t e = tab + (g_vagon.h & 0xFFFFu) * 12u, hd = vm_rd32(vm, e), p = vm_rd32(vm, e + 8);
    uint32_t before = g_vagon.last_tick;
    g_vagon.last_tick = tick;
    if ((hd & 0xFFFFu) != g_vagon.h >> 16 || !vm_host(vm, p)) {
        vagon_line("YA NO ESTÁ");
#ifdef __SWITCH__
        FILE *f = fopen("sdmc:/switch/XboxNX/vagon.txt", "a");
#else
        FILE *f = getenv("XBOXNX_VAGON") ? fopen(getenv("XBOXNX_VAGON"), "a") : NULL;
#endif
        if (f) {
            fprintf(f, " su lugar tiene ahora %08X; últimos borrados del juego:", (unsigned)hd);
            for (unsigned k = g_vagon_ndel > 16 ? g_vagon_ndel - 16 : 0; k < g_vagon_ndel; k++) {
                fprintf(f, " %u:%08X/%u/%u de %X", (unsigned)g_vagon_del[k & 15].tick, (unsigned)g_vagon_del[k & 15].h,
                        g_vagon_del[k & 15].type, g_vagon_del[k & 15].how, (unsigned)g_vagon_del[k & 15].ret);
            }
            fprintf(f, "\n");
            fclose(f);
        }
        g_vagon.h = 0;
        return;
    }
    float pos = vigia_f(vm, p + 0x140), vel = vigia_f(vm, p + 0x144);
    uint32_t fl = vm_rd32(vm, p + 4), zone = vm_rd32(vm, p + 0x28);
    bool first = !g_vagon.hd, back = tick + 1 < before;
    bool ev = first || back || hd != g_vagon.hd || fl != g_vagon.fl || (vel != 0.0f) != (g_vagon.vel != 0.0f) ||
              zone != g_vagon.zone || (vel != 0.0f && tick % 60u == 0);
    g_vagon.hd = hd, g_vagon.fl = fl, g_vagon.zone = zone, g_vagon.pos = pos, g_vagon.vel = vel;
    for (unsigned k = 0; k < 3; k++) {
        g_vagon.xyz[k] = vigia_f(vm, p + 0x30 + k * 4);
    }
    if (ev) {
        vagon_line(first ? "encontrado" : back ? "volvió atrás (guardado)" : "cambió");
    }
}

/* lo que en la pila puede ser una vuelta: código, después de un call */
static void vigia_stack(FILE *f, const Vm *vm, uint32_t esp)
{
    for (unsigned k = 1, n = 0; k < 6000 && n < 40; k++) {
        uint32_t v = vm_rd32(vm, esp + k * 4);
        uint8_t q[7];
        if (v < 0x12000u || v >= 0x387000u || !vm_read(vm, v - 7, q, 7)) {
            continue;
        }
        if (q[2] == 0xE8 || (q[5] == 0xFF && (q[6] & 0x38) == 0x10) || (q[4] == 0xFF && (q[5] & 0x38) == 0x10) ||
            (q[1] == 0xFF && (q[2] & 0x38) == 0x10)) {
            fprintf(f, " %X", (unsigned)v);
            n++;
        }
    }
}

/* v0.22.11: ¿número normal? (ni NaN ni infinito ni uno que al multiplicar se salga) */
static bool snd_ok(const Vm *vm, uint32_t va, unsigned n)
{
    for (unsigned k = 0; k < n; k++) {
        float v = vigia_f(vm, va + k * 4);
        if (!(v > -1e15f && v < 1e15f)) {
            return false;
        }
    }
    return true;
}

/* v0.22.11 — un sonido con la posición rota. DirectSound saca de la dirección
 * del sonido un ángulo, y del ángulo el lugar en una tabla de filtros: con NaN
 * lee fuera de la memoria (0x3813C4) y el juego se para (en un Xbox también).
 * Es una RED, no el arreglo: a ese sonido se le da ángulo 0 y, si la distancia
 * también está rota, queda lejos (no se oye). Queda anotado en sonido.txt de
 * dónde venía, para encontrar quién hace la cuenta mala. */
static bool snd_angle(Cpu *c)
{
    Vm *vm = c->vm;
    uint32_t esp = c->r[R_ESP], front = vm_rd32(vm, esp + 8), right = vm_rd32(vm, esp + 0x10), dir = vm_rd32(vm, esp + 0x14);
    uint32_t mode = vm_rd32(vm, esp + 4);
    bool dist_ok = snd_ok(vm, esp + 0x18, 1);
    if (dist_ok && snd_ok(vm, dir, 3) && (mode == 1 || (snd_ok(vm, front, 3) && snd_ok(vm, right, 3)))) {
        vm_wr32(vm, esp - 4, c->r[R_EBP]); /* bien: lo que hacían los 6 bytes pisados */
        c->r[R_EBP] = esp - 4;
        c->r[R_ESP] = esp - 16;
        c->eip = 0x37DEF9u + 6;
        return true;
    }
    bool voice = vm_rd32(vm, c->r[R_EBP] + 4) == 0x37CB52u; /* desde el cálculo de una voz: ebx la voz, esi el oyente */
    if (g_snd_lines < 12) {
#ifdef __SWITCH__
        FILE *f = fopen("sdmc:/switch/XboxNX/sonido.txt", g_snd_lines ? "a" : "w");
#else
        FILE *f = getenv("XBOXNX_SONIDO") ? fopen(getenv("XBOXNX_SONIDO"), g_snd_lines ? "a" : "w") : NULL;
#endif
        if (f) {
            fprintf(f, "paso %u: sonido con la posición rota · modo %u distancia %g dirección %g %g %g\n",
                    (unsigned)vm_rd32(vm, vm_rd32(vm, H2_TIME) + 8), (unsigned)mode, (double)vigia_f(vm, esp + 0x18),
                    (double)vigia_f(vm, dir), (double)vigia_f(vm, dir + 4), (double)vigia_f(vm, dir + 8));
            for (unsigned w = 0; voice && w < 2; w++) {
                uint32_t p = c->r[w ? R_ESI : R_EBX];
                fprintf(f, " %s %08X:", w ? "oyente" : "voz", (unsigned)p);
                for (unsigned k = 0; k < (w ? 0x54u : 0x7Cu); k += 4) {
                    fprintf(f, " %08X", (unsigned)vm_rd32(vm, p + k));
                }
                fprintf(f, "\n");
            }
            fprintf(f, " llamado desde");
            vigia_stack(f, vm, esp);
            fprintf(f, "\n");
            fclose(f);
        }
        g_snd_lines++;
    }
    vm_wr32(vm, vm_rd32(vm, esp + 0x1C), 0); /* ángulo */
    vm_wr32(vm, vm_rd32(vm, esp + 0x20), 0); /* altura */
    if (voice && !dist_ok) {
        vm_wr32(vm, c->r[R_EBX] + 0x68, 0x47C35000u); /* 100000 */
    }
    c->eip = vm_rd32(vm, esp);
    c->r[R_ESP] = esp + 4 + g_vigia[4].pop;
    return true;
}

static bool vigia_call(Cpu *c, unsigned i)
{
    if (i == 4) {
        return snd_angle(c);
    }
    if (i == 3) {
        vagon_tick(c->vm);
        c->r[R_EAX] = 0x4048u;
        c->eip = g_vigia[3].va + 5;
        return true;
    }
    const Vm *vm = c->vm;
    uint32_t esp = c->r[R_ESP], ret = vm_rd32(vm, esp), h = vm_rd32(vm, esp + 4);
    uint32_t e = vm_rd32(vm, vm_rd32(vm, H2_OBJECTS) + 0x44) + (h & 0xFFFFu) * 12u;
    uint32_t hd = vm_rd32(vm, e), p = vm_rd32(vm, e + 8);
    bool keep = false;
    g_vagon_del[g_vagon_ndel & 15].tick = vm_rd32(vm, vm_rd32(vm, H2_TIME) + 8);
    g_vagon_del[g_vagon_ndel & 15].h = h;
    g_vagon_del[g_vagon_ndel & 15].ret = ret;
    g_vagon_del[g_vagon_ndel & 15].how = (uint8_t)i;
    g_vagon_del[g_vagon_ndel++ & 15].type = (uint8_t)(hd >> 24);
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
        keep = (moving || vm_rd32(vm, p) == H2_TRAM_TAG) && rad == 2.25f && !(hd & 0x100000u) && ++g_vigia_n <= 20;
        FILE *f;
        if (g_vigia_lines < 60 && (moving || keep || i == 0) && (f = vigia_file())) {
            fprintf(f, "%s paso %u objeto %08X tag %08X marcas %02X radio %.2f en %.2f %.2f %.2f · posición %.5f velocidad %.5f%s\n",
                    i == 0 ? "borrar" : i == 1 ? "borrar ya" : "soltar", (unsigned)tick, (unsigned)h,
                    (unsigned)vm_rd32(vm, p), (unsigned)(hd >> 16 & 0xFF), (double)rad, (double)vigia_f(vm, p + 0x30),
                    (double)vigia_f(vm, p + 0x34), (double)vigia_f(vm, p + 0x38), (double)vigia_f(vm, p + 0x140),
                    (double)vel, keep ? " · NO se borró (parche)" : "");
            fprintf(f, " registros");
            for (unsigned k = 0; k < 8; k++) {
                fprintf(f, " %08X", (unsigned)c->r[k]);
            }
            fprintf(f, "\n llamado desde %08X", (unsigned)ret);
            vigia_stack(f, vm, esp);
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
