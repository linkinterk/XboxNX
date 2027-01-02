/* Vulkan renderer for the NV2A executor: context, render targets, draws. */
#ifndef SSX3_VKR_H
#define SSX3_VKR_H

#include <stddef.h>
#include <stdint.h>

/* One vertex after the vertex program (mirrors Nv2aVshOutput). */
typedef struct {
    float pos[4];           /* x, y pixels; z depth-buffer units; w clip w */
    float d0[4], d1[4];
    float fog[4];
    float tex[4][4];
} VkrVertex;

typedef struct VkrContext VkrContext;
typedef struct VkrTex VkrTex;

/* Combiner + fog + per-stage state, uploaded as a uniform buffer. Layout is
 * std140: eight-dword arrays are two uvec4s. Mirrors Nv2aCombiner. */
typedef struct {
    uint32_t color_icw[8], alpha_icw[8], color_ocw[8], alpha_ocw[8];
    uint32_t factor0[8], factor1[8];
    uint32_t final0, final1, final_c0, final_c1;
    uint32_t control, stage_program, rc_seen, fog_enable;
    float    fog_color[4];          /* r, g, b already in order */
    float    tex_scale[4][4];       /* per stage: xy multiplier to normalised coords */
    float    fog_param[4];          /* x, y; z = mode (as float), w unused */
    /* h2nx: bump-environment stages (texture modes 6 and 7) */
    float    bump_mat[4][4];        /* per stage: m00 m01 m10 m11 */
    float    bump_so[4][4];         /* per stage: x scale, y offset */
    uint32_t other_input;           /* SET_SHADER_OTHER_STAGE_INPUT */
    uint32_t alpha_kill;            /* h2nx: bit k: stage k's SET_TEXTURE_CONTROL0 ALPHA_KILL_ENABLE */
    uint32_t tex_sgn;               /* XboxNX: signed components, 4 bits a stage (R G B A), stored + 128; VOL and EYE */
    uint32_t pad_;
} VkrUniforms;

/* Per-draw state. GL enums as the NV2A takes them. */
typedef struct {
    int      depth_test, depth_write;
    uint32_t depth_func;            /* 0x200 NEVER .. 0x207 ALWAYS */
    int      w_buffer;              /* depth = clip w (W-buffering), not z */
    float    wclip_min;             /* XboxNX: SET_CLIP_MIN with w_buffer (near_draw) */
    /* h2nx: SET_CLIP_MIN/MAX as clip planes (SET_ZMIN_MAX_CONTROL CULL):
     * clip_mode 0 none, 1 in clip w (the title w-buffers), 2 in screen z */
    int      clip_mode;
    float    clip_min, clip_max;
    uint64_t vs_id;                 /* XboxNX: not 0: the same number, the same vertices (vkr_draw_vsh) */
    int no_spec;                    /* XboxNX v0.20.27: its own pipeline is being compiled: the interpreting one, and do not compile another */
    int vs_keep;                    /* XboxNX v0.20.26: in later frames too: worth keeping (vc_by_id) */
    int      vs_flags;              /* XboxNX: xnx_vsh.vert: 1 no specular colour, 2 its alpha is 1 */
    int      near_open;             /* h2nx: ZCLAMP: nothing is cut at the near plane (vertex programs) */
    /* h2nx: polygon offset (SET_POLY_OFFSET_FILL_ENABLE, SET_POLYGON_OFFSET_SCALE_FACTOR
     * and _BIAS) as Vulkan's depth bias: zbias_units in the depth buffer's least
     * step, zbias_slope times the depth slope. Halo 2's decals rely on it. */
    int      zbias;
    float    zbias_units, zbias_slope;
    int      cull;                  /* h2nx: VkCullModeFlags (SET_CULL_FACE_ENABLE / SET_CULL_FACE) */
    int      front_ccw;             /* h2nx: SET_FRONT_FACE, as Vulkan winding */
    int      blend_enable;
    uint32_t blend_src, blend_dst;  /* GL blend factors */
    uint32_t blend_eq;              /* 0x8006 ADD, 0x800A SUB, 0x800B RSUB, 0x8007 MIN, 0x8008 MAX */
    float    blend_color[4];
    uint32_t write_mask;            /* bit0 R, bit1 G, bit2 B, bit3 A */
    uint32_t alpha_func;            /* 0 = alpha test off, else 0x200..0x207 */
    uint32_t alpha_ref;             /* 0..255 */
    int      vol;                   /* XboxNX: 1 a volume texture (VOL), 2 DOT_RFLCT_SPEC_CONST (EYE) */
    int      sbump;                 /* h2nx: the bump-environment stages' input is signed bytes + 128 */
    VkrUniforms u;
    VkrTex  *tex[4];                /* NULL = white */
    uint8_t  tex_one[4];            /* XboxNX v0.20.71: a drawn surface read in a format without alpha: 1 */
    uint32_t addr_w[4];             /* XboxNX: volumes */
    uint32_t addr_u[4], addr_v[4];  /* 1 wrap 2 mirror 3 clamp 4 border 5 clamp-to-edge */
    uint32_t border[4];             /* h2nx: border mode's colour, 0xAARRGGBB (SET_TEXTURE_BORDER_COLOR) */
    int      linear[4];             /* 0 nearest, 1 linear; h2nx: 2 linear, never anisotropic */
    uint32_t topology;              /* VKR_TOPO_*: what the index list holds */
    float    point_size;            /* pixels, when !point_params */
    int      point_params;          /* size from the program's oPts.x */
    int      point_sprite;          /* stage 3 coordinates = gl_PointCoord */
    float    hud_shift;             /* NDC x offset of 2D vertices (HUD anchored to an edge) */
    int      keep_edges;            /* 2D vertices on the screen edges stay there (full-width passes);
                                       2: the pass is stretched across the frame as a whole */
    int      clip2d;                /* discard outside the guest screen (2D, widescreen) */
    float    squeeze, squeeze_cx;   /* h2nx: > 0: the picture's width times this, about guest x squeeze_cx
                                       (a viewport; the HUD on a picture the screen stretches, nx_wide.c) */
    float    squeeze_all;           /* h2nx: > 0: every vertex's x, about the middle, times this */
    /* Stencil (NV2A STENCIL_*; func GL enum 0x200..0x207, ops GL enums) */
    int      stencil_test;
    uint32_t stencil_func, stencil_ref, stencil_read_mask, stencil_write_mask;
    uint32_t stencil_fail, stencil_zfail, stencil_zpass;
    float    aa_x, aa_y;            /* XboxNX v0.20.61: an antialiased surface has this many samples a pixel each
                                       way (0: one), and the vertices are in pixels */
    int      rider;                 /* RECOMP_MBLUR tag: 255 player 1 (sharp), 1..7 another rider's slot, 0 none */
} VkrDrawState;

#define VKR_TOPO_TRIANGLES 0
#define VKR_TOPO_LINES     1
#define VKR_TOPO_POINTS    2

/* Headless device (no window). Returns NULL and prints why on failure. */
VkrContext *vkr_create(void);
void vkr_destroy(VkrContext *c);

/* Colour (BGRA8) + depth target; replaces any previous one. */
int vkr_set_target(VkrContext *c, uint32_t w, uint32_t h, float zmax);
void vkr_set_main_zmax(VkrContext *c, float zmax);   /* h2nx: the target kept */
void vkr_set_scissor(VkrContext *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void vkr_clear(VkrContext *c, const float rgba[4], int clear_depth, float depth);
/* Depth and/or stencil only (colour untouched). */
void vkr_clear_ds(VkrContext *c, int clear_depth, float depth, int clear_stencil, uint32_t stencil);

/* Textures, keyed by a content hash. pixels: w*h dwords, A8R8G8B8. */
VkrTex *vkr_tex_find(VkrContext *c, uint64_t key);
uint32_t vkr_tex_gen(const VkrContext *c);   /* h2nx: see vkr.c */
VkrTex *vkr_tex_create(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                       const uint32_t *pixels);
/* mips: build the mip chain too (not for textures later vkr_tex_update'd). */
VkrTex *vkr_tex_create_ex(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                          const uint32_t *pixels, int mips);
int vkr_tex_update(VkrContext *c, VkrTex *t, uint64_t key, const uint32_t *pixels);
/* h2nx: one small texture that changes often (Halo 2's glyph cache). Its
 * image now (NULL: none, or freed); and its new contents: `pixels` whole, of
 * which rows y0..y1-1 changed. amend: the change only adds to what the image
 * shows, so draws already recorded with it look the same with it. Returns
 * the image to draw with from now on. */
VkrTex *vkr_dyn_cur(VkrContext *c);
VkrTex *vkr_dyn_set(VkrContext *c, uint32_t w, uint32_t h, const uint32_t *pixels,
                    uint32_t y0, uint32_t y1, int amend);
/* h2nx: a cube map. faces: six size x size faces one after another
 * (+X -X +Y -Y +Z -Z, A8R8G8B8), with its mip chain built on the GPU. */
VkrTex *vkr_tex_create_cube(VkrContext *c, uint64_t key, uint32_t size, const uint32_t *faces);
int vkr_has_bc7(VkrContext *c);
/* Offscreen GPU targets keyed by the guest surface address (shadow maps):
 * make one current (w x h guest pixels, drawn at scale), go back to the
 * main target, or get its image to sample (NULL if never drawn). */
/* full_w: the surface's own width (pitch / bytes a pixel), 0 if unknown: a
 * draw clipped to part of it uses that surface's target (h2nx) */
int     vkr_offscreen_use(VkrContext *c, uint32_t key, uint32_t w, uint32_t h, uint32_t full_w,
                          float scale, float zmax);
void    vkr_offscreen_done(VkrContext *c);
VkrTex *vkr_offscreen_tex(VkrContext *c, uint32_t key);
/* XboxNX: the current offscreen target is an 8-bit surface in the guest (1: B8,
 * 2: G8B8, 0: it is not), and target key as the 8-bit texture read there. */
void    vkr_offscreen_b8(VkrContext *c, uint32_t kind);
VkrTex *vkr_offscreen_tex8(VkrContext *c, uint32_t key, int order);
/* XboxNX: a copy of offscreen target key as it is now, when it is the one being
 * drawn (a draw that reads its own target: Conker's shadow blur); else NULL. */
VkrTex *vkr_offscreen_self(VkrContext *c, uint32_t key);
/* XboxNX v0.20.49: the cube map whose faces are targets key[0..5], size x size, as
 * they are now (the reflections of the cars in Need for Speed: Underground).
 * NULL: none of them is a target. */
VkrTex *vkr_offscreen_cube(VkrContext *c, const uint32_t key[6], uint32_t size);
/* XboxNX: the game wrote its own data over target key: it is a texture again. */
void vkr_offscreen_forget(VkrContext *c, uint32_t key);
/* XboxNX: a volume, w x h x d texels slice after slice, with its mip chain. */
VkrTex *vkr_tex_create_3d(VkrContext *c, uint64_t key, uint32_t w, uint32_t h, uint32_t d, const uint32_t *px, int mips);
int     vkr_offscreen_size(VkrContext *c, uint32_t key, uint32_t *w, uint32_t *h);
/* h2nx: draw the current target with the depth buffer of the guest's zeta
 * address `key`, shared by every target of the same size drawn with it (0: the
 * target's own). Call after choosing the target. 1 on success. */
int     vkr_use_zeta(VkrContext *c, uint32_t key);
/* h2nx: a copy of the main target as it is now, to sample (NULL with MSAA). */
VkrTex *vkr_main_tex(VkrContext *c);
/* BC7 with mips (levels back to back, as in a DDS); NULL if not possible now. */
#define VKR_TEX_3D 4u                    /* XboxNX: a volume */
#define VKR_TEX_ALPHA2 1u
#define VKR_TEX_CUBE 2u                  /* h2nx: a cube image (six layers, a cube view) */                /* alpha on the PS2 scale: x2 when sampled */
VkrTex *vkr_tex_create_bc7(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                           uint32_t mips, const void *data, size_t size, uint32_t flags);
/* The game's DXT1/3/5 (dxt 1/3/5) with its mips, uploaded as BC1/2/3 (no
 * CPU decode); NULL if the device cannot sample it or not possible now. */
VkrTex *vkr_tex_create_dxt(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                           uint32_t mips, const void *data, size_t size, int dxt);
uint32_t vkr_tex_flags(const VkrTex *t);
/* XboxNX v0.20.18: 1 once a call said VK_ERROR_DEVICE_LOST: nothing draws until
 * vkr_destroy and vkr_create. vkr_test_lose: as if it had, for the tests.
 * vkr_say_state: memory, textures and targets, to vulkan.txt. */
int vkr_lost(void);
/* XboxNX v0.20.20: a frame too large for one submit (see vkr.c): 1 with `work`
 * draws or more recorded, or the vertex buffer filling up; and send that part.
 * The caller has no frame submitted and not released. */
/* XboxNX v0.20.21: the depth buffer at key read as a texture (see vkr.c), its
 * bytes from the lowest up as A8B8G8R8, R8G8B8A8, A8R8G8B8, X8R8G8B8, B8G8R8A8. */
enum { ZT_ABGR, ZT_RGBA, ZT_ARGB, ZT_XRGB, ZT_BGRA };
VkrTex *vkr_zeta_tex(VkrContext *c, uint32_t key, uint32_t w, uint32_t h, int order);
int vkr_heavy(const VkrContext *c, uint32_t work);
int vkr_split(VkrContext *c);
void vkr_test_lose(void);
void vkr_say_state(const VkrContext *c, const char *why);
uint32_t vkr_tex_generation(VkrContext *c);   /* changes when all textures were freed */
void     vkr_tex_purge(VkrContext *c);          /* free every texture at the next flip */
/* the main target's size and MSAA samples, the texture cache's bytes */
/* XboxNX v0.20.74: the picture filter of the last pass (shaders/present_hd.frag), each
 * 0..1: sharpness, relief, colour, edges. All 0: none. */
void     vkr_set_filter(VkrContext *c, const float f[4]);
int      vkr_set_aniso(VkrContext *c, int on);
void     vkr_info(VkrContext *c, uint32_t *w, uint32_t *h, uint32_t *msaa, uint64_t *tex_bytes);

/* Draw an indexed triangle, line or point list (st->topology). */
int vkr_draw(VkrContext *c, const VkrVertex *v, uint32_t nverts,
             const uint32_t *idx, uint32_t nidx, const VkrDrawState *st);

/* The same with the NV2A vertex program run on the GPU: in is nverts x nin
 * float4 program inputs, prog nins x 8 words (toolkit nv2a_vsh_export),
 * consts the 192 constants (float[192][4]). */
/* XboxNX v0.21.0: ver vkr.c. Con el índice que da, vkr_draw_vsh(..., prog NULL,
 * nins 0, prog_hash = índice, ...); da 0 mientras su pipeline se compila. */
int vkr_vsh_pending(VkrContext *c);        /* XboxNX v0.20.27: vkr_draw_vsh's last 0 was a pipeline still compiling (and not one that failed) */
uint32_t vkr_vsh_kept(VkrContext *c);      /* draws that found their vertices uploaded (vs_id) */
int vkr_vsh_register(VkrContext *c, uint32_t hash, const uint32_t *spv, size_t bytes, uint32_t consts);
int vkr_draw_vsh(VkrContext *c, const float *in, uint32_t nverts, uint32_t nin,
                 const uint32_t *prog, uint32_t nins, uint32_t prog_hash,
                 const float (*consts)[4], uint32_t consts_gen, const uint32_t *idx, uint32_t nidx,
                 const VkrDrawState *st);
/* The same with the vertices as the guest holds them (the toolkit's
 * Nv2aRawVerts): nstreams blocks, laid one after another on 4-byte
 * boundaries; fmt[16], off[16] and imm[16][4] say how each program input is
 * read; xbox_vsh.vert decodes. idx count from the blocks' first vertex.
 * keep: bit s, block s is guest memory as the title wrote it, which the
 * renderer may keep between frames and check instead of copying again
 * (RECOMP_VKR_VCACHE). */
int vkr_draw_vsh_raw(VkrContext *c, uint32_t nstreams, const uint8_t *const *data, const uint32_t *bytes,
                     uint32_t keep,
                     const uint32_t *fmt, const uint32_t *off, const float (*imm)[4], uint32_t nin,
                     const uint32_t *prog, uint32_t nins, uint32_t prog_hash,
                     const float (*consts)[4], uint32_t consts_gen, const uint32_t *idx, uint32_t nidx,
                     const VkrDrawState *st);

/* The scene camera for the frame being recorded (RECOMP_MBLUR): inv_m maps
 * (guest pixel x, y, depth units - zmax, 1) to eye-relative world positions
 * (homogeneous), prev_m eye-relative positions to last frame's (x w, y w,
 * z w, w); column-major. Valid until the flip. */
typedef struct {
    float inv_m[16], prev_m[16];
    float foe[2];       /* where the camera is heading, guest pixels */
    float speed;        /* the camera's speed, world units per frame (0: no heading) */
    int off;            /* no scene pass this frame (RECOMP_MBLUR_TEST reference shots) */
    float rider_v[8][2];  /* rider slot k's motion on screen, guest pixels (tag k; 0 unused) */
} VkrScene;
void vkr_scene_set(VkrContext *c, const VkrScene *s);
/* Run the scene pass now (before the HUD); once per frame, after vkr_scene_set. */
void vkr_scene_run(VkrContext *c);
/* Speed lines over the frame so far (before the HUD): strength 0..1, time
 * (s), focus as a fraction of the frame. */
void vkr_speedlines(VkrContext *c, float strength, float t, float fx, float fy);
/* 1: the next flip is rendered but not shown (the screen keeps the last). */
void vkr_set_hold(VkrContext *c, int hold);

/* RECOMP_WIDESCREEN target: 1 = show the 4:3 picture pillarboxed (menus). */
void vkr_set_pillarbox(VkrContext *c, int on);
/* h2nx: 1: the picture fills the screen whatever its shape (a 16:9 television) */
void vkr_set_present_fill(VkrContext *c, int on);
/* h2nx: the picture as a tube television shows it, where the window has 720 lines or more (vkr.c tube_record);
 * whether frames go to the screen through a swapchain (vkr_set_display does nothing before); a test's picture of it. */
void vkr_set_tube(VkrContext *c, int on);
int  vkr_presenting(const VkrContext *c);
void vkr_present_release(VkrContext *c);                /* XboxNX: the window back to the app */
int  vkr_present_possible(const VkrContext *c);         /* XboxNX */
int  vkr_warm_progress(VkrContext *c, uint32_t *done, uint32_t *total);   /* h2nx: see vkr.c */
int  vkr_pcache_write_whole(VkrContext *c);   /* h2nx: the shader cache tool, see vkr.c */
void vkr_tube_shot(VkrContext *c, const char *path, uint32_t W, uint32_t H);
double vkr_gpu_ms(VkrContext *c, double *worst, unsigned *frames);
/* XboxNX v0.20.22: where the drawing thread and the GPU spend a frame, summed
 * since the start (read from another thread without a lock: for the log). */
typedef struct VkrPerf {
    uint64_t wait_ns;               /* the thread, waiting for the GPU to finish a frame */
    uint64_t submit_ns, screen_ns;  /* in vkQueueSubmit; getting and handing over a screen image */
    uint64_t gpu_ns;                /* the GPU's own time (timestamps), of gpu_n frames */
    uint32_t gpu_n, gpu_max_us;     /* the longest since the reader put it back to 0 */
    uint32_t interp;                /* draws whose pipeline was not built yet */
    uint32_t dejados;               /* v0.20.76: of those, left out (uber_waits) */
    uint32_t passes, barriers, copies; /* render passes, layout changes, copies of the screen to sample it */
    uint32_t live;                  /* draws that read their own target with no copy (self_live) */
} VkrPerf;
extern VkrPerf g_vkr_perf;
/* Target shape, width / height (> 4:3 = widescreen); applies at the next
 * vkr_set_target. */
void vkr_set_aspect(VkrContext *c, float aspect);
/* Between frames: internal resolution (scale of 480 lines) and, on the
 * Switch, the window / swapchain size (docked 1920x1080, handheld
 * 1280x720). 1 if anything changed. */
int vkr_set_display(VkrContext *c, uint32_t win_w, uint32_t win_h, float scale);
int vkr_set_display_xy(VkrContext *c, uint32_t win_w, uint32_t win_h, float scale_x, float scale);   /* h2nx */
uint32_t vkr_width(const VkrContext *c);
uint32_t vkr_height(const VkrContext *c);

/* Submit, wait, and copy the colour target to out (w*h*4 bytes, B8G8R8A8,
 * i.e. the Xbox's little-endian A8R8G8B8). */
int vkr_read_back(VkrContext *c, uint8_t *out);

/* The same without waiting: end the frame and submit it with a copy of the
 * colour target, and go on recording the next. Returns the frame's slot (-1
 * on failure). vkr_frame_pixels waits for it and returns the copy (w*h*4);
 * vkr_frame_release hands the slot back -- recording blocks until it is. Any
 * thread may wait for and release a slot. */
int vkr_flip_submit(VkrContext *c);
const uint8_t *vkr_frame_pixels(VkrContext *c, int slot);
void vkr_frame_release(VkrContext *c, int slot);

/* h2nx: visibility tests (occlusion queries). op 1 begins counting, 0 ends
 * it, 2 clears the count. vkr_zpass_report queues the report for guest memory
 * at va (0: the caller answers it); vkr_zpass_poll writes the reports whose
 * frames are done through write(va, stamp, count). */
void vkr_zpass(VkrContext *c, int op);
int  vkr_zpass_report(VkrContext *c, uint32_t va, uint64_t stamp);
void vkr_zpass_poll(VkrContext *c, void (*write)(uint32_t va, uint64_t stamp, uint32_t count));
/* With RECOMP_RES above the guest's: the full-resolution image of the frame
 * (after vkr_frame_pixels), else NULL. */
const uint8_t *vkr_frame_pixels_full(VkrContext *c, int slot, uint32_t *w, uint32_t *h);

#endif
