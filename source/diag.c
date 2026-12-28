/*
 * XboxNX — v0.20.12: diagnostico.txt (ver diag.h).
 */
#include "diag.h"

#include <stdio.h>
#include <string.h>

#include "apu/apu.h"
#include "dump.h"
#include "gpu.h"
#include "hw.h"
#include "nv2a_sw.h"

#define MAX_FULL 4
#define STUCK_NS 20000000000ull

static struct {
    bool on;
    char path[200];
    uint64_t t0, next, moved; /* el arranque, la próxima línea, el último cuadro nuevo */
    unsigned flips, full, lines;
    bool stuck;
    uint64_t calls, instr;
    uint32_t reads, sim;
} D;

bool diag_on(void) { return D.on; }

/* las que hace runner.c por su cuenta: HalReturnToFirmware, KeBugCheck, KeBugCheckEx */
static bool by_runner(unsigned ord) { return ord == 49 || ord == 95 || ord == 96 || ord == 360; }

void diag_start(const char *path, const char *version, const Game *g, const LoadReport *load)
{
    memset(&D, 0, sizeof(D));
    uint32_t tid = g && g->xbe_rc == XBE_OK ? g->xbe.title_id : 0;
    D.on = tid != 0x4D530064; /* Halo 2 ya se conoce: nada que cueste tiempo */
    hw_count_methods(D.on);
    sw_materials_track(D.on); /* v0.20.16 */
    if (!D.on) {
        return;
    }
    snprintf(D.path, sizeof(D.path), "%s", path);
    /* el juego pasó a otro de sus ejecutables: sigue en el mismo archivo */
    bool more = g && g->other;
    if (!more) {
        remove(D.path);
    }
    FILE *f = fopen(D.path, more ? "a" : "w");
    if (!f) {
        D.on = false;
        return;
    }
    fprintf(f, "XboxNX v%s: diagnóstico de %s (%08X versión %u)\n", version, g && g->xbe_rc == XBE_OK ? g->xbe.title_name : "?",
            (unsigned)tid, g && g->xbe_rc == XBE_OK ? (unsigned)g->xbe.version : 0);
    if (load) {
        fprintf(f, "carga: %s%s · base %08X, %u KB, entrada %08X · secciones %u de %u, %u para después, SHA-1 mal %u\n",
                load->ok ? "bien" : "FALLÓ ", load->ok ? "" : load->error, (unsigned)load->base, (unsigned)(load->span >> 10),
                (unsigned)load->entry, load->sections_loaded, load->sections_total, load->sections_later, load->sha_bad);
        fprintf(f, "pide %u funciones del kernel; sin hacer (vuelven 0):", load->nimports);
        unsigned n = 0;
        for (unsigned i = 0; i < load->nimports; i++) {
            const LoadImport *m = &load->imports[i];
            if (m->kind == KX_TODO && !by_runner(m->ordinal)) {
                fprintf(f, " %u %s", m->ordinal, m->name ? m->name : "?");
                n++;
            }
        }
        fprintf(f, "%s\nparciales:", n ? "" : " ninguna");
        for (unsigned i = 0; i < load->nimports; i++) {
            const LoadImport *m = &load->imports[i];
            if (m->kind != KX_DATA && kernel_is_partial(m->ordinal)) {
                fprintf(f, " %s", m->name ? m->name : "?");
            }
        }
        fprintf(f, "\n");
    }
    fprintf(f, "\n");
    fclose(f);
}

static void line(FILE *f, const Runner *r, uint64_t now)
{
    const HwStats *h = hw_stats();
    const SwStats *s = sw_stats();
    const GpuStats *g = gpu_stats();
    const Kernel *k = r->k;
    uint64_t calls = 0;
    for (unsigned i = 0; i < K_ORDINAL_MAX; i++) {
        calls += r->counts[i];
    }
    fprintf(f, "%4u s · juego %.1f s · cuadros %u (PCRTC %u) · dibujos %llu (GPU %u, función fija %u, sin destino %u, shader mal %u, sin traducir %u) · "
               "llamadas %llu (sin hacer %u) · lecturas %u · archivos que no abrieron %u · push buffer %u · vblank %llu · eip %08X hilo %d\n",
            (unsigned)((now - D.t0) / 1000000000ull), (double)k->now_ns / 1e9, h->flips, h->frames, (unsigned long long)h->total_draws,
            g->draws, s->ff_draws, s->no_target, s->vs_errors, g->vs_bad, (unsigned long long)(calls - D.calls),
            (unsigned)(r->simulated - D.sim), (unsigned)(k->reads - D.reads), k->open_fails, h->pb_stall, (unsigned long long)h->vblanks,
            (unsigned)r->cpu.eip, k->cur);
    D.calls = calls;
    D.sim = (uint32_t)r->simulated;
    D.reads = k->reads;
}

void diag_full(const Runner *r, const char *why)
{
    if (!D.on || !r || !r->k || !r->cpu.vm || D.full >= MAX_FULL) {
        return;
    }
    FILE *f = fopen(D.path, "a");
    if (!f) {
        return;
    }
    D.full++;
    const HwStats *h = hw_stats();
    const SwStats *s = sw_stats();
    fprintf(f, "\n======== %s ========\n", why);
    fprintf(f, "gráfica: %s · se cayó y se abrió otra vez %u veces\n", gpu_info(), gpu_stats()->lost);
    gpu_log_save(NULL); /* vulkan.txt al día */
    fprintf(f, "funciones del kernel sin hacer que llamó:");
    for (unsigned o = 0; o < K_ORDINAL_MAX; o++) {
        if (r->counts[o] && !r->k->impl[o] && !by_runner(o)) {
            const KExport *x = kernel_export(o);
            fprintf(f, " %s×%u", x ? x->name : "?", (unsigned)r->counts[o]);
        }
    }
    { /* v0.20.56: en qué andaba el sonido, y la memoria */
        static char ap[16384];
        apu_diag(ap, sizeof(ap));
        fprintf(f, "\nSONIDO %s", ap);
        kmm_diag(r->k, ap, sizeof(ap));
        fprintf(f, "\nMEMORIA %s", ap);
    }
    fprintf(f, "\nerrores que lanzó el juego (RtlRaiseException): %u · el último: %s", (unsigned)r->k->excepciones,
            r->k->excepcion[0] ? r->k->excepcion : "ninguno");
    fprintf(f, "\nGPU: %u cuadros, %u borrados, %u trampas, %u semáforos, espera %u, último registro %08X=%08X %s · muestra %08X, dibuja en %08X\n",
            h->flips, h->clears, h->traps, h->sem_releases, h->pb_stall, (unsigned)h->last_addr, (unsigned)h->last_value,
            h->last_write ? "escrito" : "leído", (unsigned)hw_scanout(), (unsigned)hw_last_target());
    fprintf(f, "sin destino: formato %u, pitch %u, swizzle %u (%X), sin color %u, recorte %u, memoria %u · superficie %08X pitch %X recorte %X %X\n",
            s->no_target_n[1], s->no_target_n[2], s->no_target_n[3], (unsigned)s->no_target_swz_fmt, s->no_target_n[4], s->no_target_n[5],
            s->no_target_n[6], (unsigned)s->surf_format, (unsigned)s->surf_pitch, (unsigned)s->clip_h, (unsigned)s->clip_v);
    fprintf(f, "último dibujo: prim %u, %u vértices, destino %08X pitch %u fmt %X, textura %08X fmt %X %ux%u, vértice %.2f %.2f %.4f %.2f, %llu píxeles\n",
            (unsigned)s->last.prim, (unsigned)s->last.nverts, (unsigned)s->last.target_pa, (unsigned)s->last.target_pitch,
            (unsigned)s->last.target_fmt, (unsigned)s->last.tex_pa, (unsigned)s->last.tex_fmt, (unsigned)s->last.tex_w,
            (unsigned)s->last.tex_h, (double)s->last.pos[0], (double)s->last.pos[1], (double)s->last.pos[2], (double)s->last.pos[3],
            (unsigned long long)s->last.pixels);
    fprintf(f, "formatos de textura del último cuadro:");
    for (unsigned i = 0; i < h->last.nformats && i < 8; i++) {
        fprintf(f, " %02X", h->last.formats[i]);
    }
    fprintf(f, "\nmodos de textura (modo×veces):");
    for (unsigned i = 1; i < 32; i++) {
        if (sw_tex_modes()[i]) {
            fprintf(f, " %02X×%u", i, (unsigned)sw_tex_modes()[i]);
        }
    }
    fprintf(f, "\nformatos de textura (formato×veces):");
    for (unsigned i = 0; i < 256; i++) {
        if (sw_tex_formats()[i]) {
            fprintf(f, " %02X×%u", i, (unsigned)sw_tex_formats()[i]);
        }
    }
    fprintf(f, "\n");
    sw_materials_write(f);
    fprintf(f, "registros tocados:");
    for (unsigned i = 0; i < HW_RECENT; i++) {
        if (h->recent[i].count) {
            fprintf(f, " %08X%s%08X×%u", (unsigned)h->recent[i].addr, h->recent[i].write ? "=" : ":", (unsigned)h->recent[i].value,
                    (unsigned)h->recent[i].count);
        }
    }
    const uint32_t *mc = hw_method_counts();
    fprintf(f, "\nmétodos de la GPU:");
    for (unsigned i = 0; i < 2048; i++) {
        if (mc[i]) {
            fprintf(f, " %04X×%u", i * 4, (unsigned)mc[i]);
        }
    }
    fprintf(f, "\n\n");
    dump_text_to(r, f);
    fprintf(f, "======== fin de: %s ========\n\n", why);
    fclose(f);
}

void diag_tick(const Runner *r, uint64_t now)
{
    if (!D.on || !r || !r->k) {
        return;
    }
    if (!D.t0) {
        D.t0 = D.moved = now;
        D.next = now + 5000000000ull;
        return;
    }
    unsigned fl = hw_stats()->flips;
    if (fl != D.flips) {
        D.flips = fl;
        D.moved = now;
        D.stuck = false;
    }
    if (now >= D.next) {
        D.next = now + (D.lines < 24 ? 5000000000ull : 60000000000ull);
        D.lines++;
        FILE *f = fopen(D.path, "a");
        if (f) {
            line(f, r, now);
            fclose(f);
        }
    }
    if (!D.stuck && now - D.moved > STUCK_NS) {
        D.stuck = true; /* otra vez solo si vuelve a mostrar cuadros y se vuelve a parar */
        if (D.full < MAX_FULL - 1) { /* un lugar queda para el final */
            diag_full(r, D.flips ? "20 s sin un cuadro nuevo" : "20 s sin mostrar el primer cuadro");
        }
    }
}
