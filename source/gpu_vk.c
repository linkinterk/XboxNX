/*
 * XboxNX — dibujo con Vulkan (etapa 1).
 *
 * Usa el núcleo Vulkan de h2nx (source/vk/vkr.c: de SSX3NX y h2nx, GPL-3.0;
 * ver source/vk/PROVENANCE.md). Recibe los mismos GpuDraw que el dibujo con
 * OpenGL de gpu.c, con los vértices ya transformados por nv2a_sw.c, y:
 *   - las superficies que se muestran (las que llegan a gpu_flush_surface_async
 *     al hacer flip) se dibujan en el destino principal de vkr, que se lee a
 *     la RAM del Xbox para la pantalla;
 *   - las demás (sombras, reflejos, lo que el juego usa luego como textura)
 *     son destinos de vkr por dirección, y se usan directo como textura;
 *   - el Z se comparte por la dirección del zeta.
 * Solo con XBOXNX_VULKAN (XboxNX_vulkan.nro) y si existe
 * sdmc:/switch/XboxNX/vulkan_render.txt.
 */
#if defined(XBOXNX_VULKAN)

#include "gpu_vk.h"
#include "vk/vkr.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static VkrContext *V;
static uint8_t *g_ram;
static uint32_t g_ram_size;
static GpuStats *g_st;

/* las superficies que se mostraron alguna vez (van al destino principal) */
static uint32_t s_front[8];
static int s_nfront;
static uint32_t s_w, s_h, s_pitch; /* el destino principal */
static float s_zmax;
static uint32_t s_frame;
static uint8_t *s_pix;
static size_t s_pix_n;

static bool is_front(uint32_t pa)
{
    for (int i = 0; i < s_nfront; i++) {
        if (s_front[i] == pa) {
            return true;
        }
    }
    return false;
}

static void note_front(uint32_t pa)
{
    if (is_front(pa)) {
        return;
    }
    if (s_nfront < 8) {
        s_front[s_nfront++] = pa;
    } else {
        memmove(s_front, s_front + 1, 7 * sizeof s_front[0]);
        s_front[7] = pa;
    }
    fprintf(stderr, "[VK] superficie de pantalla %08X\n", pa);
}

bool gvk_wanted(void)
{
    FILE *f = fopen("sdmc:/switch/XboxNX/vulkan_render.txt", "r");
    if (!f) {
        return getenv("XBOXNX_VULKAN_RENDER") != NULL;
    }
    fclose(f);
    return true;
}

bool gvk_init(GpuStats *st)
{
    g_st = st;
    /* sin swapchain: la pantalla de la app sigue siendo el framebuffer */
    setenv("RECOMP_VK_PRESENT", "0", 1);
    /* la caché de pipelines, en la carpeta de XboxNX (no en la de h2nx) */
    if (!getenv("H2NX_VK_PIPECACHE")) {
        setenv("H2NX_VK_PIPECACHE", "sdmc:/switch/XboxNX/vk_pipeline.cache", 1);
    }
    V = vkr_create();
    if (!V) {
        return false;
    }
    fprintf(stderr, "[VK] vkr listo\n");
    return true;
}

void gvk_set_ram(uint8_t *ram, uint32_t size)
{
    g_ram = ram;
    g_ram_size = size;
}

/* ------------------------------------------------------------ destino */

static bool use_target(uint32_t pa, uint32_t pitch, bool swz, int w, int h, uint32_t zeta, float zmax)
{
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        return false;
    }
    if (is_front(pa) && !swz && w >= 320 && h >= 240) {
        vkr_offscreen_done(V);
        if ((uint32_t)w > s_w || (uint32_t)h > s_h) {
            uint32_t nw = (uint32_t)w > s_w ? (uint32_t)w : s_w, nh = (uint32_t)h > s_h ? (uint32_t)h : s_h;
            if (!vkr_set_target(V, nw, nh, zmax)) {
                return false;
            }
            s_w = nw;
            s_h = nh;
            s_zmax = zmax;
            fprintf(stderr, "[VK] destino principal %ux%u\n", nw, nh);
        } else if (zmax != s_zmax) {
            vkr_set_main_zmax(V, zmax);
            s_zmax = zmax;
        }
        s_pitch = pitch;
    } else {
        uint32_t full_w = swz ? 0 : pitch / 4;
        if (full_w < (uint32_t)w || full_w > 4096) {
            full_w = 0;
        }
        if (!vkr_offscreen_use(V, pa, (uint32_t)w, (uint32_t)h, full_w, 1.0f, zmax)) {
            return false;
        }
    }
    vkr_use_zeta(V, zeta);
    return true;
}

/* ------------------------------------------------------------ texturas */

static uint64_t hash64(const uint8_t *p, size_t n, uint64_t h)
{
    h ^= 0x9E3779B97F4A7C15ull * (n + 1);
    while (n >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
        p += 8;
        n -= 8;
    }
    while (n--) {
        h = (h ^ *p++) * 0x100000001B3ull;
    }
    return h;
}

typedef struct {
    uint32_t addr, fmt, w, h, bytes, frame, gen;
    bool cube;
    uint64_t key;
    VkrTex *vt;
} TexMemo;
#define TEX_MEMO 512
static TexMemo s_memo[TEX_MEMO];
static uint32_t *s_texbuf;
static size_t s_texbuf_n;

static uint32_t *texbuf(size_t n)
{
    if (n > s_texbuf_n) {
        free(s_texbuf);
        s_texbuf = (uint32_t *)malloc(n * 4);
        s_texbuf_n = s_texbuf ? n : 0;
    }
    return s_texbuf;
}

static VkrTex *texture_for(const GpuTex *t)
{
    if (!t->w || !t->h || t->w > 4096 || t->h > 4096) {
        return NULL;
    }
    /* una superficie dibujada por la GPU: su imagen directo */
    {
        uint32_t ow, oh;
        if (!t->cube && vkr_offscreen_size(V, t->addr, &ow, &oh)) {
            VkrTex *ot = vkr_offscreen_tex(V, t->addr);
            if (ot) {
                g_st->swz_direct++;
                return ot;
            }
        }
    }
    uint32_t gen = vkr_tex_gen(V);
    uint32_t slot = (t->addr * 2654435761u ^ t->fmt * 40503u ^ t->w ^ t->h << 12) % TEX_MEMO;
    TexMemo *m = &s_memo[slot];
    bool same_id = m->vt && m->addr == t->addr && m->fmt == t->fmt && m->w == t->w && m->h == t->h &&
                   m->cube == t->cube && m->bytes == t->bytes && m->gen == gen;
    if (same_id && m->frame == s_frame) {
        return m->vt; /* ya se miró en este cuadro */
    }
    uint64_t key = 0xC0FFEEull ^ (uint64_t)t->fmt << 40 ^ (uint64_t)t->w << 20 ^ t->h ^ (uint64_t)t->cube << 63;
    if (t->data && t->bytes) {
        key = hash64(t->data, t->bytes, key);
    }
    if (t->pal && t->pal_bytes) {
        key = hash64(t->pal, t->pal_bytes, key);
    }
    VkrTex *vt = NULL;
    if (same_id && m->key == key) {
        vt = m->vt;
    } else {
        vt = vkr_tex_find(V, key);
    }
    if (!vt && t->decode) {
        size_t texels = (size_t)t->w * t->h;
        if (t->cube) {
            uint32_t *px = texbuf(texels * 6);
            if (!px || t->w != t->h) {
                return NULL;
            }
            for (int f = 0; f < 6; f++) {
                t->decode(t->ctx, f, px + texels * f);
            }
            vt = vkr_tex_create_cube(V, key, t->w, px);
        } else {
            uint32_t *px = texbuf(texels);
            if (!px) {
                return NULL;
            }
            t->decode(t->ctx, 0, px);
            vt = vkr_tex_create_ex(V, key, t->w, t->h, px, t->mip != 0);
        }
        g_st->uploads++;
        g_st->upload_bytes += texels * 4 * (t->cube ? 6 : 1);
        gen = vkr_tex_gen(V);
    }
    m->addr = t->addr;
    m->fmt = t->fmt;
    m->w = t->w;
    m->h = t->h;
    m->cube = t->cube;
    m->bytes = t->bytes;
    m->frame = s_frame;
    m->gen = gen;
    m->key = key;
    m->vt = vt;
    return vt;
}

/* ------------------------------------------------------------ dibujo */

static float b8(uint32_t v, int sh) { return (float)((v >> sh) & 0xFF) / 255.0f; }

static VkrVertex *s_v;
static uint32_t s_vn;
static uint32_t *s_idx;
static uint32_t s_idxn;

static bool grow(void **p, uint32_t *have, uint32_t need, size_t sz)
{
    if (need <= *have) {
        return true;
    }
    uint32_t n = need + need / 2 + 64;
    void *q = realloc(*p, (size_t)n * sz);
    if (!q) {
        return false;
    }
    *p = q;
    *have = n;
    return true;
}

/* los índices de cada primitiva del NV2A como lista (triángulos, líneas o puntos) */
static uint32_t make_indices(unsigned prim, uint32_t n, uint32_t *topo)
{
    uint32_t k = 0, i;
    if (!grow((void **)&s_idx, &s_idxn, n * 3 + 6, 4)) {
        return 0;
    }
    switch (prim) {
    case 1: /* puntos */
        *topo = VKR_TOPO_POINTS;
        for (i = 0; i < n; i++) s_idx[k++] = i;
        break;
    case 2: /* líneas */
        *topo = VKR_TOPO_LINES;
        for (i = 0; i + 1 < n; i += 2) { s_idx[k++] = i; s_idx[k++] = i + 1; }
        break;
    case 3: /* lazo */
    case 4: /* tira de líneas */
        *topo = VKR_TOPO_LINES;
        for (i = 0; i + 1 < n; i++) { s_idx[k++] = i; s_idx[k++] = i + 1; }
        if (prim == 3 && n > 2) { s_idx[k++] = n - 1; s_idx[k++] = 0; }
        break;
    case 5: /* triángulos */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 0; i + 2 < n; i += 3) { s_idx[k++] = i; s_idx[k++] = i + 1; s_idx[k++] = i + 2; }
        break;
    case 6: /* tira */
    case 9: /* tira de quads (es una tira con los mismos vértices) */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) { s_idx[k++] = i + 1; s_idx[k++] = i; s_idx[k++] = i + 2; }
            else { s_idx[k++] = i; s_idx[k++] = i + 1; s_idx[k++] = i + 2; }
        }
        break;
    case 7:  /* abanico */
    case 10: /* polígono */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 1; i + 1 < n; i++) { s_idx[k++] = 0; s_idx[k++] = i; s_idx[k++] = i + 1; }
        break;
    case 8: /* quads */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 0; i + 3 < n; i += 4) {
            s_idx[k++] = i; s_idx[k++] = i + 1; s_idx[k++] = i + 2;
            s_idx[k++] = i; s_idx[k++] = i + 2; s_idx[k++] = i + 3;
        }
        break;
    default:
        return 0;
    }
    return k;
}

static void fill_state(VkrDrawState *st, const GpuDraw *d)
{
    memset(st, 0, sizeof *st);
    st->depth_test = d->dtest && d->zfmt;
    st->depth_write = d->dmask && d->zfmt;
    st->depth_func = d->dfunc >= 0x200 && d->dfunc <= 0x207 ? d->dfunc : 0x207;
    if (d->cull && (d->cull_face == 0x404 || d->cull_face == 0x405 || d->cull_face == 0x408)) {
        st->cull = d->cull_face == 0x404 ? 1 : d->cull_face == 0x408 ? 3 : 2;
    }
    st->front_ccw = d->front_face == 0x901;
    if (d->poff && d->zfmt && isfinite(d->poff_factor) && isfinite(d->poff_bias) &&
        (d->poff_factor != 0.0f || d->poff_bias != 0.0f)) {
        st->zbias = 1;
        st->zbias_slope = d->poff_factor;
        st->zbias_units = d->poff_bias * (16777216.0f / (d->zmax + 1.0f));
    }
    st->blend_enable = d->blend;
    st->blend_src = d->sfac;
    st->blend_dst = d->dfac;
    st->blend_eq = d->beq ? d->beq : 0x8006;
    st->blend_color[0] = b8(d->bcolor, 16);
    st->blend_color[1] = b8(d->bcolor, 8);
    st->blend_color[2] = b8(d->bcolor, 0);
    st->blend_color[3] = b8(d->bcolor, 24);
    st->write_mask = ((d->cmask & 0x00FF0000u) ? 1u : 0u) | ((d->cmask & 0x0000FF00u) ? 2u : 0u) |
                     ((d->cmask & 0x000000FFu) ? 4u : 0u) | ((d->cmask & 0xFF000000u) ? 8u : 0u);
    st->alpha_func = d->atest ? d->afunc : 0;
    st->alpha_ref = d->aref & 0xFF;
    if (d->stest && d->zfmt == 2) {
        st->stencil_test = 1;
        st->stencil_func = d->sfunc;
        st->stencil_ref = d->sref;
        st->stencil_read_mask = d->sfmask;
        st->stencil_write_mask = d->swrite ? d->smask : 0;
        st->stencil_fail = d->sop_fail;
        st->stencil_zfail = d->sop_zfail;
        st->stencil_zpass = d->sop_zpass;
    }
    st->point_size = d->psize > 0 ? d->psize : 1.0f;
    st->point_params = d->psize < 0;
    st->point_sprite = d->prim == 1 && d->psprite;

    VkrUniforms *u = &st->u;
    memcpy(u->color_icw, d->c_icw, sizeof u->color_icw);
    memcpy(u->alpha_icw, d->a_icw, sizeof u->alpha_icw);
    memcpy(u->color_ocw, d->c_ocw, sizeof u->color_ocw);
    memcpy(u->alpha_ocw, d->a_ocw, sizeof u->alpha_ocw);
    memcpy(u->factor0, d->factor0, sizeof u->factor0);
    memcpy(u->factor1, d->factor1, sizeof u->factor1);
    u->final0 = d->fcw0;
    u->final1 = d->fcw1;
    u->final_c0 = d->fc0;
    u->final_c1 = d->fc1;
    u->control = d->cctl;
    u->rc_seen = 1;
    u->fog_enable = d->fog;
    u->fog_color[0] = b8(d->fog_color, 16); /* como argb_vec de gpu.c */
    u->fog_color[1] = b8(d->fog_color, 8);
    u->fog_color[2] = b8(d->fog_color, 0);
    u->fog_color[3] = 1.0f;
    u->fog_param[0] = d->fog_p[0];
    u->fog_param[1] = d->fog_p[1];
    u->fog_param[2] = d->fog ? (float)d->fog_mode : 0.0f;
    uint32_t prog = 0;
    for (int k = 0; k < 4; k++) {
        const GpuTex *t = &d->tex[k];
        u->tex_scale[k][0] = u->tex_scale[k][1] = 1.0f;
        st->addr_u[k] = st->addr_v[k] = 3;
        if (!t->on || !t->mode) {
            continue;
        }
        prog |= (t->mode & 31u) << (5 * k);
        if (t->akill) {
            u->alpha_kill |= 1u << k;
        }
        if (t->mode == 4) {
            continue; /* sin textura: pasa las coordenadas */
        }
        VkrTex *vt = texture_for(t);
        st->tex[k] = vt;
        st->addr_u[k] = t->au ? t->au : 1;
        st->addr_v[k] = t->av ? t->av : 1;
        st->linear[k] = !t->bilinear ? 0 : (t->mip || t->cube) ? 1 : 2;
        if (t->linear && !t->cube) {
            u->tex_scale[k][0] = 1.0f / (float)t->w;
            u->tex_scale[k][1] = 1.0f / (float)t->h;
        }
        u->tex_scale[k][2] = t->cube && vt ? ((vkr_tex_flags(vt) & VKR_TEX_CUBE) ? 2.0f : 1.0f) : 0.0f;
        u->tex_scale[k][3] = (float)t->h;
    }
    u->stage_program = prog;
}

bool gvk_draw(const GpuDraw *d)
{
    if (!V || !g_ram || d->fmt < 4 || d->fmt > 8 || d->w <= 0 || d->h <= 0) {
        g_st->fallbacks++;
        return false;
    }
    if (d->vs_in || d->vs_pk || !d->verts) {
        g_st->fallbacks++;
        return false; /* etapa 1: los vértices los transforma la CPU */
    }
    if (d->prim < 1 || d->prim > 10 || !d->nverts) {
        return true;
    }
    int w = d->w, h = d->swz ? d->swz_h : d->h;
    if (!use_target(d->color_pa, d->pitch, d->swz, w, h, d->zfmt ? d->zeta_pa : 0, d->zmax > 0 ? d->zmax : 16777215.0f)) {
        g_st->fallbacks++;
        return false;
    }
    int x0 = d->x0 < 0 ? 0 : d->x0, y0 = d->y0 < 0 ? 0 : d->y0;
    int x1 = d->x1 > w ? w : d->x1, y1 = d->y1 > h ? h : d->y1;
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    vkr_set_scissor(V, (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));

    VkrDrawState st;
    fill_state(&st, d);
    uint32_t n = d->nverts;
    if (!grow((void **)&s_v, &s_vn, n, sizeof(VkrVertex))) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        const float *s = d->verts + (size_t)i * GPU_VERT_FLOATS;
        VkrVertex *v = &s_v[i];
        memcpy(v->pos, s, 4 * sizeof(float));
        memcpy(v->d0, s + 4, 4 * sizeof(float));
        if (d->spec) {
            memcpy(v->d1, s + 8, 4 * sizeof(float));
            if (d->spec_a1) {
                v->d1[3] = 1.0f;
            }
        } else {
            memset(v->d1, 0, sizeof v->d1);
        }
        memcpy(v->tex, s + 12, 16 * sizeof(float));
        v->fog[0] = s[28];
        v->fog[1] = v->fog[2] = 0.0f;
        v->fog[3] = 1.0f;
    }
    uint32_t topo = 0, nidx = make_indices(d->prim, n, &topo);
    if (!nidx) {
        return true;
    }
    st.topology = topo;
    if (d->query) {
        vkr_zpass(V, 1);
    }
    int ok = vkr_draw(V, s_v, n, s_idx, nidx, &st);
    if (d->query) {
        vkr_zpass(V, 0);
    }
    if (ok) {
        g_st->draws++;
    } else {
        g_st->fallbacks++;
    }
    return ok != 0;
}

/* ------------------------------------------------------------ borrados */

bool gvk_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask)
{
    if (!V || pitch < 4 || h <= 0) {
        return false;
    }
    bool swz = (mask & 0x10u) != 0;
    if (swz) {
        h = 1 << ((mask >> 8) & 0xF);
    }
    mask &= 0xF;
    int w = (int)(pitch / 4);
    if (swz) {
        w = (int)pitch / 4;
    }
    if (!use_target(pa, pitch, swz, w, h, 0, s_zmax > 0 ? s_zmax : 16777215.0f)) {
        return false;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    vkr_set_scissor(V, (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
    float rgba[4] = {b8(argb, 16), b8(argb, 8), b8(argb, 0), b8(argb, 24)};
    if (mask == 0xF) {
        vkr_clear(V, rgba, 0, 0.0f);
    } else if (mask) {
        /* solo algunos canales: un rectángulo con esa máscara */
        VkrDrawState st;
        VkrVertex q[4];
        static const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        memset(&st, 0, sizeof st);
        memset(q, 0, sizeof q);
        st.depth_func = 0x207;
        st.write_mask = ((mask & 4) ? 1u : 0u) | ((mask & 2) ? 2u : 0u) | ((mask & 1) ? 4u : 0u) | ((mask & 8) ? 8u : 0u);
        st.topology = VKR_TOPO_TRIANGLES;
        st.point_size = 1.0f;
        for (int k = 0; k < 4; k++) {
            st.u.tex_scale[k][0] = st.u.tex_scale[k][1] = 1.0f;
            st.addr_u[k] = st.addr_v[k] = 3;
        }
        float xs[4] = {(float)x0, (float)x1, (float)x1, (float)x0}, ys[4] = {(float)y0, (float)y0, (float)y1, (float)y1};
        for (int i = 0; i < 4; i++) {
            q[i].pos[0] = xs[i];
            q[i].pos[1] = ys[i];
            q[i].pos[3] = 1.0f;
            memcpy(q[i].d0, rgba, sizeof rgba);
            q[i].fog[3] = 1.0f;
        }
        vkr_draw(V, q, 4, idx, 6, &st);
    }
    g_st->clears_c++;
    return true;
}

bool gvk_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags)
{
    (void)zpitch;
    if (!V || h <= 0 || !zfmt) {
        return false;
    }
    /* sobre el destino actual, con este Z */
    if (!vkr_use_zeta(V, pa)) {
        return false;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    vkr_set_scissor(V, (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
    float dz = zfmt == 2 ? (float)(value >> 8) / 16777215.0f : (float)(value & 0xFFFF) / 65535.0f;
    vkr_clear_ds(V, (flags & 1) != 0, dz, (flags & 2) != 0 && zfmt == 2, value & 0xFF);
    g_st->clears_z++;
    return true;
}

/* ------------------------------------------------------------ a la RAM */

static void read_main(uint32_t pa)
{
    uint32_t w = vkr_width(V), h = vkr_height(V);
    size_t n = (size_t)w * h * 4;
    if (!w || !h) {
        return;
    }
    if (n > s_pix_n) {
        free(s_pix);
        s_pix = (uint8_t *)malloc(n);
        s_pix_n = s_pix ? n : 0;
        if (!s_pix) {
            return;
        }
    }
    if (!vkr_read_back(V, s_pix)) {
        return;
    }
    g_st->flushes++;
    uint32_t pitch = s_pitch ? s_pitch : w * 4;
    uint32_t rw = w < s_w ? w : s_w, rh = h < s_h ? h : s_h;
    if ((uint64_t)pa + (uint64_t)pitch * rh > g_ram_size) {
        return;
    }
    for (uint32_t y = 0; y < rh; y++) {
        memcpy(g_ram + pa + (size_t)y * pitch, s_pix + (size_t)y * w * 4, (size_t)rw * 4);
    }
}

void gvk_flush_surface(uint32_t pa)
{
    if (V && is_front(pa) && s_w) {
        read_main(pa);
    }
}

void gvk_flush_surface_async(uint32_t pa)
{
    if (!V) {
        return;
    }
    if (!is_front(pa)) {
        note_front(pa); /* desde el cuadro siguiente se dibuja en el principal */
        return;
    }
    if (s_w) {
        read_main(pa);
    }
}

void gvk_end_frame(void)
{
    s_frame++;
}

uint32_t gvk_query_collect(void)
{
    return 0x10000; /* etapa 1: visible (vkr responde las pruebas aparte) */
}

void gvk_reset(void)
{
    if (V) {
        vkr_tex_purge(V);
    }
    memset(s_memo, 0, sizeof s_memo);
}

#endif /* XBOXNX_VULKAN */
