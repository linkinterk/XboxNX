/*
 * XboxNX — volcado del estado (botón − en el registro de la ejecución).
 */
#include "dump.h"
#include "apu/apu.h"
#include "gpu.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifdef __SWITCH__
#include "crash.h"
#else
#define crash_step(s) ((void)0)
#endif
#include "kernel.h"

static bool write_file(const char *dir, const char *name, const void *p, size_t len)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    remove(path); /* el de un volcado anterior (en la Switch, escribir encima cerraba el programa) */
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    bool ok = fwrite(p, 1, len, f) == len;
    return fclose(f) == 0 && ok;
}

static const char *state_name(KtState s)
{
    switch (s) {
    case KT_FREE: return "libre";
    case KT_READY: return "listo";
    case KT_RUNNING: return "corre";
    case KT_WAITING: return "espera";
    case KT_DEAD: return "terminado";
    default: return "?";
    }
}

static void text(FILE *f, const Runner *r)
{
    const Kernel *k = r->k;
    const Cpu *c = &r->cpu;
    Vm *vm = c->vm;
    fprintf(f, "XboxNX volcado\nfin: %s\nicount %llu  now_ns %llu  ns/instr %u\n", r->end,
            (unsigned long long)c->icount, (unsigned long long)k->now_ns, k->ns_per_instr);
    fprintf(f, "CPU eip %08X flags %08X fs %08X\n", c->eip, c->flags, c->fs_base);
    if (c->stop == CPU_BREAK || c->stop == CPU_UNIMPL || c->stop == CPU_FAULT || c->stop == CPU_DIVIDE) { /* v0.18.89 */
        fprintf(f, "CPU stop %u (%s) instrucción %08X bytes", (unsigned)c->stop, cpu_stop_text(c->stop), c->stop_eip);
        for (int i = 0; i < 8; i++) {
            fprintf(f, " %02X", c->stop_bytes[i]);
        }
        if (c->stop == CPU_FAULT) {
            fprintf(f, " dirección %08X %s", c->fault_addr, c->fault_write ? "escritura" : "lectura");
        }
        fprintf(f, "\n");
    }
    static const char *rn[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    for (int i = 0; i < 8; i++) {
        fprintf(f, "  %s %08X\n", rn[i], c->r[i]);
    }
    fprintf(f, "trace:");
    for (unsigned i = 0; i < CPU_TRACE; i++) {
        fprintf(f, " %08X", c->trace[(c->trace_pos + i) % CPU_TRACE]);
    }
    fprintf(f, "\nIRQL %u  in_isr %d in_dpc %d  ndpc %u  isr %u dpc %u  cur %d\n", *vm_host(vm, K_KPCR_VA + 0x24),
            k->in_isr, k->in_dpc, k->ndpc, k->isrs_run, k->dpcs_run, k->cur);
    {
        static char ap[16384]; /* v0.20.55 */
        apu_diag(ap, sizeof(ap));
        fprintf(f, "SONIDO %s\n", ap);
        kmm_diag(k, ap, sizeof(ap)); /* v0.20.56 */
        fprintf(f, "MEMORIA %s\n", ap);
        if (k->voces_nulas) {
            fprintf(f, "avisos de una voz que el juego no tiene: %u\n", k->voces_nulas);
        }
    }
    fprintf(f, "archivos: %u lecturas %llu bytes, %u escrituras, %u abiertos; fallidas %u, última %s\n", k->reads,
            (unsigned long long)k->bytes_read, k->writes, k->files_open, k->open_fails, k->last_fail);
    fprintf(f, "\nFIRMAS\n%s\n", k->sigs[0] ? k->sigs : "(ninguna)\n");
    fprintf(f, "APC: %u encolados %u corridos\n\nHILOS\n", k->apcs_queued, k->apcs_run);
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const KThread *t = &k->threads[i];
        if (t->state == KT_FREE) {
            continue;
        }
        fprintf(f, "[%d] h%u %s%s prio %d susp %u irql %u ethread %08X start %08X pila %08X-%08X instr %llu exit %08X\n",
                i, t->id / 4, state_name(t->state), t->system ? " (sistema)" : "", t->priority, t->suspend,
                t->ctx.irql, t->ethread, t->start, t->stack_limit, t->stack_base,
                (unsigned long long)t->instructions, t->exit_status);
        const uint32_t *rr = t->state == KT_RUNNING ? c->r : t->ctx.r;
        uint32_t eip = t->state == KT_RUNNING ? c->eip : t->ctx.eip;
        fprintf(f, "   eip %08X", eip);
        for (int j = 0; j < 8; j++) {
            fprintf(f, " %s %08X", rn[j], rr[j]);
        }
        fprintf(f, "\n");
        if (t->state == KT_WAITING) {
            fprintf(f, "   espera (%s)%s%s plazo %llu:", t->wait_what ? t->wait_what : "?", t->wait_all ? " todos" : "",
                    t->has_deadline ? " con" : " sin", (unsigned long long)t->deadline_ns);
            for (unsigned j = 0; j < t->nwait; j++) {
                fprintf(f, " %08X", t->wait_obj[j]);
            }
            fprintf(f, "\n");
        }
        /* la pila: 64 palabras */
        uint32_t esp = rr[R_ESP];
        fprintf(f, "   pila %08X:", esp);
        for (int j = 0; j < 64; j++) {
            if (!(j % 8)) {
                fprintf(f, "\n    ");
            }
            uint32_t a = esp + 4 * (uint32_t)j;
            fprintf(f, " %08X", vm_host(vm, a) ? vm_rd32(vm, a) : 0xDEADDEADu);
        }
        fprintf(f, "\n");
    }
    {
        CpuProfile pf;
        cpu_profile((Cpu *)&r->cpu, &pf);
        fprintf(f, "\nPERFIL DEL CPU: %llu instrucciones en %llu bloques, %llu lentas (fuera del JIT)\n",
                (unsigned long long)pf.insns, (unsigned long long)pf.blocks, (unsigned long long)pf.slow);
        for (unsigned t = 0; t < pf.n; t++) {
            char nm[48];
            cpu_profile_name(pf.op[t], nm, sizeof(nm));
            fprintf(f, "  %-14s %llu\n", nm, (unsigned long long)pf.count[t]);
        }
    }
    fprintf(f, "\nLLAMADAS AL KERNEL (cuenta)\n");
    for (unsigned o = 0; o < K_ORDINAL_MAX; o++) {
        if (r->counts[o]) {
            const KExport *x = kernel_export(o);
            fprintf(f, "  %4u %-36s %u  %.3f s\n", o, x ? x->name : "?", r->counts[o], r->kns[o] / 1e9);
        }
    }
    fprintf(f, "\nARCHIVOS ABIERTOS\n");
    kio_dump(r->k, f);
    fprintf(f, "\nE/S DE ARCHIVOS (últimas %u)\n", runner_io_len());
    for (unsigned j = 0; j < runner_io_len(); j++) {
        const RunIoRec *x = runner_io_at(j);
        const KExport *e = kernel_export(x->ordinal);
        fprintf(f, "%u h%u %s(%08X %08X %08X %08X %08X %08X %08X %08X) = %08X iosb %08X %08X info %08X %08X %08X %08X desde %08X %s\n",
                x->num, x->thread, e ? e->name : "?", x->a[0], x->a[1], x->a[2], x->a[3], x->a[4], x->a[5], x->a[6],
                x->a[7], x->ret, x->iosb[0], x->iosb[1], x->buf[0], x->buf[1], x->buf[2], x->buf[3], x->caller,
                x->note);
    }
    fprintf(f, "\nÚLTIMAS LLAMADAS\n");
    unsigned n = runner_log_len(r);
    for (unsigned j = n > 250 ? n - 250 : 0; j < n; j++) {
        unsigned num;
        const KCallRec *x = runner_log_at(r, j, &num);
        if (!x) {
            continue;
        }
        fprintf(f, "%u h%u %s(%08X, %08X, %08X, %08X) = %08X desde %08X @%llu %s\n", num, x->thread / 4,
                x->name ? x->name : "?", x->args[0], x->args[1], x->args[2], x->args[3], x->ret, x->caller,
                (unsigned long long)x->icount, x->note);
    }
}

bool dump_text(const Runner *r, const char *path)
{
    remove(path);
    FILE *f = fopen(path, "w");
    if (!f) {
        return false;
    }
    dump_text_to(r, f);
    return fclose(f) == 0;
}

/* Las zonas de código ya escritas (3 KB cada una), sin repetir. */
typedef struct {
    uint32_t lo, hi, done[48];
    unsigned n;
} Zonas;
static void codigo(FILE *f, Vm *vm, Zonas *z, uint32_t a, bool vuelta)
{
    if (z->n >= sizeof(z->done) / sizeof(z->done[0]) || a < z->lo + 0x1000 || a >= z->hi || !vm_host(vm, a) || !vm_host(vm, a - 6)) {
        return;
    }
    /* en la pila, solo lo que parece una vuelta: detrás hay un call */
    const uint8_t *p = vm_host(vm, a - 6);
    if (vuelta && !((a & 0xFFF) < 6 || p[1] == 0xE8 || (p[0] == 0xFF && p[1] == 0x15) ||
                    (p[4] == 0xFF && (p[5] & 0x38) == 0x10) || (p[3] == 0xFF && (p[4] & 0x38) == 0x10))) {
        return;
    }
    for (unsigned i = 0; i < z->n; i++) {
        if (a - z->done[i] + 1024 < 2048) {
            return;
        }
    }
    z->done[z->n++] = a;
    for (uint32_t b = (a & ~31u) - 2048; b < a + 1024; b += 32) {
        if (b < z->lo || !vm_host(vm, b)) {
            continue;
        }
        fprintf(f, "%08X", b);
        for (uint32_t i = 0; i < 32; i++) {
            fprintf(f, "%s%02X", i & 3 ? "" : " ", *vm_host(vm, b + i));
        }
        fprintf(f, "\n");
    }
    fprintf(f, "--\n");
}

void dump_text_to(const Runner *r, FILE *f)
{
    text(f, r);
    const Cpu *c = &r->cpu;
    Vm *vm = c->vm;
    Zonas z = {.lo = r->k->xbe_base};
    z.hi = z.lo + (z.lo ? vm_rd32(vm, z.lo + 0x10C) : 0);
    fprintf(f, "\nCÓDIGO (XBE %08X-%08X, entrada %08X)\n", z.lo, z.hi, r->entry);
    codigo(f, vm, &z, c->stop == CPU_RUNNING ? c->eip : c->stop_eip, false);
    for (uint32_t j = 0; j < 256 && z.n < 24; j++) {
        codigo(f, vm, &z, vm_rd32(vm, c->r[R_ESP] + 4 * j), true);
    }
    /* v0.20.36: de los otros hilos vivos, dónde van, su rutina y quién los llamó */
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const KThread *t = &r->k->threads[i];
        if (t->state == KT_FREE || t->state == KT_DEAD || t->system) {
            continue;
        }
        codigo(f, vm, &z, t->start + 1024, false);
        for (uint32_t j = 0; j < 48 && i != r->k->cur; j++) {
            codigo(f, vm, &z, j ? vm_rd32(vm, t->ctx.r[R_ESP] + 4 * (j - 1)) : t->ctx.eip, j != 0);
        }
    }
}

bool dump_state(const Runner *r, const XDisc *disc, const char *dir, char *msg, size_t n)
{
    mkdir(dir, 0777);
    const Vm *vm = r->cpu.vm;
    /* primero el texto (lo más útil), sección a sección: si algo falla
     * después, lo escrito queda en la SD */
    char path[512];
    snprintf(path, sizeof(path), "%s/estado.txt", dir);
    remove(path);
    FILE *f = fopen(path, "w");
    if (!f) {
        snprintf(msg, n, "No se pudo crear %s", path);
        return false;
    }
    setvbuf(f, NULL, _IOLBF, 4096);
    crash_step("volcado: el texto");
    text(f, r);
    fclose(f);
    snprintf(path, sizeof(path), "%s/vulkan.txt", dir); /* v0.20.18 */
    gpu_log_save(path);
    crash_step("volcado: la RAM y las páginas");
    if (!write_file(dir, "ram.bin", vm->ram, VM_RAM_SIZE) ||
        !write_file(dir, "paginas.bin", vm->pt, (size_t)(1u << 20) * sizeof(uint32_t))) {
        snprintf(msg, n, "No se pudo escribir en %s (%s)", dir, strerror(errno));
        return false;
    }
    crash_step("volcado: default.xbe");
    /* el default.xbe del disco */
    XDiscFile xf;
    if (disc && xdisc_find(disc, "default.xbe", &xf)) {
        snprintf(path, sizeof(path), "%s/default.xbe", dir);
        remove(path);
        FILE *o = fopen(path, "wb");
        static uint8_t buf[1u << 16];
        for (uint64_t off = 0; o && off < xf.size;) {
            size_t len = xf.size - off < sizeof(buf) ? (size_t)(xf.size - off) : sizeof(buf);
            if (!xdisc_read(disc, &xf, off, buf, len) || fwrite(buf, 1, len, o) != len) {
                break;
            }
            off += len;
        }
        if (o) {
            fclose(o);
        }
    }
    crash_step(NULL);
    snprintf(msg, n, "Volcado guardado en %s", dir);
    return true;
}

/* v0.18.89 (de la 0.18.86.4): cada volcado en su carpeta, con el nombre del
 * juego, su Title ID y un número (los anteriores no se pisan). */
bool dump_game(const Runner *r, const Game *g, const char *image, const char *base, char *out, size_t on, char *msg,
               size_t n)
{
    mkdir(base, 0777);
    char nm[48];
    const char *src = g && g->xbe_rc == XBE_OK && g->xbe.title_name[0] ? g->xbe.title_name : "(sin nombre)";
    size_t j = 0;
    for (size_t i = 0; src[i] && j < sizeof(nm) - 1; i++) {
        char ch = src[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-';
        nm[j++] = ok ? ch : '_';
    }
    nm[j] = 0;
    uint32_t tid = g && g->xbe_rc == XBE_OK ? g->xbe.title_id : 0;
    struct stat st;
    unsigned num = 1;
    for (; num < 10000; num++) {
        snprintf(out, on, "%s/%s_%08X_%04u", base, nm, (unsigned)tid, num);
        if (stat(out, &st) != 0) {
            break;
        }
    }
    if (mkdir(out, 0777) != 0 && errno != EEXIST) {
        snprintf(msg, n, "No se pudo crear la carpeta del volcado (%s)", strerror(errno));
        return false;
    }
    char path[600];
    snprintf(path, sizeof(path), "%s/identificador.txt", out);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "XboxNX — identificador del volcado\nJuego: %s\nTitle ID: %08X\n", src, (unsigned)tid);
        if (g && g->xbe_rc == XBE_OK) {
            fprintf(f, "Versión XBE: %08X\nRegión: %08X\n", (unsigned)g->xbe.version, (unsigned)g->xbe.region);
        }
        fprintf(f, "Imagen: %s\n", image ? image : "?");
        if (g && g->xbe_found) {
            fprintf(f, "XBE: %u bytes\n", (unsigned)g->xbe_file.size);
        }
        if (g && g->xbe_rc == XBE_OK) {
            fprintf(f, "Entrada XBE: %08X\n", (unsigned)g->xbe.entry);
        }
        fprintf(f, "EIP capturado: %08X\nInstrucciones ejecutadas: %llu\n", r->cpu.eip,
                (unsigned long long)r->cpu.icount);
        fclose(f);
    }
    char m2[256];
    bool ok = dump_state(r, g && g->disc_ok ? &g->disc : NULL, out, m2, sizeof(m2));
    if (ok) {
        snprintf(msg, n, "Volcado guardado: %s", out);
    } else {
        snprintf(msg, n, "Volcado incompleto en %s (%s)", out, m2);
    }
    return ok;
}
