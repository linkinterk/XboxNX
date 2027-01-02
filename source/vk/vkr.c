#include "vkr.h"
#include "log_vkr.h"
#include "vk_log.h"                      /* XboxNX: vk_say */

#include "vkr_thread.h"
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#if defined(__SWITCH__)
/* libnx's default window (declared here: <switch.h> clashes with Vulkan's) */
struct NWindow;
extern struct NWindow *nwindowGetDefault(void);
extern uint32_t nwindowSetDimensions(struct NWindow *nw, uint32_t width, uint32_t height);
extern uint32_t nwindowGetDimensions(struct NWindow *nw, uint32_t *width, uint32_t *height);
#endif
#if defined(__SWITCH__)
#define VK_USE_PLATFORM_VI_NN 1          /* VK_NN_vi_surface: the swapchain on the NWindow */
#endif
#include <vulkan/vulkan.h>

#include "xbox_vert_spv.h"
#include "xbox_frag_spv.h"
#include "xbox_frag_wdepth_spv.h"
#include "xbox_frag_tags_spv.h"
#include "xbox_frag_wdepth_tags_spv.h"
#include "xbox_vsh_vert_spv.h"
/* XboxNX v0.21.0: en vez de la tabla fija de h2nx (vsh_progs_gen.h), los
 * programas del juego se registran mientras corre (vkr_vsh_register), cada uno
 * con su SPIR-V (vsh_spv.c). El índice no cambia; s_dyn_n se publica después
 * de llenar la entrada, porque los hilos que compilan la leen. */
#define VSH_DYN_MAX 8192                /* v0.20.59: VS_MAX (gpu_vk.c); 1024 were nearly full with ten games */
static struct { uint32_t hash, consts; } s_dyn[VSH_DYN_MAX];
static int s_dyn_n;
static int dyn_n(void) { return __atomic_load_n(&s_dyn_n, __ATOMIC_ACQUIRE); }
static int dyn_find(uint32_t hash)
{
    int i, n = dyn_n();
    for (i = 0; i < n; i++)
        if (s_dyn[i].hash == hash)
            return i;
    return -1;
}
#include "pipe_list_gen.h"              /* k_pipe_list, PIPE_LIST_N: pipelines known when this was built */
#include "spec_frag_gen.h"             /* k_spec_frag: their pixel shaders, specialized at build time */
#include "crt_vert_spv.h"
#include "crt_frag_spv.h"
#include "tube_frag_spv.h"            /* h2nx */
#include "tube_hd_frag_spv.h"
#include "tube_sig_frag_spv.h"
#include "tube_down_frag_spv.h"
#include "tube_up_frag_spv.h"
#include "scene_frag_spv.h"
#include "scene_frag_ms_spv.h"
#include "present_frag_spv.h"
#include "present_hd_frag_spv.h" /* XboxNX v0.20.74 */
#include "speedlines_frag_spv.h"
#include "xbox_frag_sbump_spv.h"
#include "xbox_frag_vol_spv.h"          /* XboxNX: shaders/xbox.frag with VOL */
#include "xbox_frag_vol_sbump_spv.h"
#include "xbox_frag_eye_spv.h"          /* with EYE */
#include "zeta_frag_spv.h"              /* shaders/zeta.frag */
#include "xbox_frag_wdepth_sbump_spv.h"
#include "xbox_vsh_open_spv.h"
#ifdef _WIN32
#include <windows.h>
#define strtok_r strtok_s
#else
#include <time.h>
#endif
#include <errno.h>   /* ETIMEDOUT: begin_cmd's logged wait */

static double vkr_now_ms(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e3 / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
#endif
}

/* RECOMP_VKR_PACE=1: where a frame waits between the executor, the GPU and
 * the screen. One [PACE] line every 60 flips, times in ms per frame:
 *   slot      the executor, before a frame's first command, waiting for the
 *             frame slot's previous use to be released (begin_cmd)
 *   acquire / submit / present   those three calls of the flip
 *   copy-wait the executor, in the flip, waiting for this slot's copy to
 *             the screen of two frames ago (RECOMP_VK_SPLIT)
 *   fence     from the submit until the flip thread saw the GPU's fence
 *   in-wait   of that, the flip thread inside vkWaitForFences
 *   release   from the submit until the slot was free again
 * Written by the executor and the flip thread without a lock: a line may be
 * a frame off. */
static int s_pace = -1;
static double s_pc_slot, s_pc_slot_max, s_pc_acq, s_pc_acq_max, s_pc_sub, s_pc_pres, s_pc_pres_max;
static double s_pc_fence, s_pc_fence_max, s_pc_inwait, s_pc_rel, s_pc_rel_max, s_pc_t0;
static double s_pc_submit_at[8];
static unsigned s_pc_nslot, s_pc_flips, s_pc_nfence, s_pc_nrel;
static int pace_on(void)
{
    if (s_pace < 0) {
        const char *e = getenv("RECOMP_VKR_PACE");
        s_pace = e && *e && *e != '0';
    }
    return s_pace;
}
static void pace_max(double *m, double v) { if (v > *m) *m = v; }
/* RECOMP_VK_SPLIT=0: the frame and its copy to the screen in one submit, as
 * before (vkr_flip_submit). */
static int s_split = -1;
static double s_pc_pwait, s_pc_pwait_max;
static int split_on(void)
{
    if (s_split < 0) {
        const char *e = getenv("RECOMP_VK_SPLIT");
        s_split = !(e && *e == '0');
        vk_say("[VKR] the copy to the screen: %s (RECOMP_VK_SPLIT)\n",
                s_split ? "a submit of its own" : "in the frame's submit");
    }
    return s_split;
}
static void pace_report(void)
{
    double n = s_pc_flips ? s_pc_flips : 1, now = vkr_now_ms();
    vk_say("[PACE] %u flips in %.0f ms: slot %.2f (max %.1f, waited %u) acquire %.2f (max %.1f)"
            " submit %.2f present %.2f (max %.1f) copy-wait %.2f (max %.1f) | fence %.2f (max %.1f) in-wait %.2f"
            " release %.2f (max %.1f)\n",
            s_pc_flips, now - s_pc_t0, s_pc_slot / n, s_pc_slot_max, s_pc_nslot, s_pc_acq / n, s_pc_acq_max,
            s_pc_sub / n, s_pc_pres / n, s_pc_pres_max, s_pc_pwait / n, s_pc_pwait_max,
            s_pc_fence / (s_pc_nfence ? s_pc_nfence : 1), s_pc_fence_max,
            s_pc_inwait / (s_pc_nfence ? s_pc_nfence : 1),
            s_pc_rel / (s_pc_nrel ? s_pc_nrel : 1), s_pc_rel_max);
    s_pc_slot = s_pc_slot_max = s_pc_acq = s_pc_acq_max = s_pc_sub = s_pc_pres = s_pc_pres_max = 0;
    s_pc_fence = s_pc_fence_max = s_pc_inwait = s_pc_rel = s_pc_rel_max = 0;
    s_pc_nslot = s_pc_flips = s_pc_nfence = s_pc_nrel = 0;
    s_pc_pwait = s_pc_pwait_max = 0;
    s_pc_t0 = now;
}

#define VKR_BUF_BYTES (64u << 20)       /* vertex+index staging per frame (32 MB overflowed on
                                          * the first frame of a new area: 15.6 MB game
                                          * textures + 7.3 MB HD + 9.9 MB draws, Snow Jam) */
/* HD replacements (BC7, vkr_tex_create_bc7) may fill the frame's staging
 * only up to this reserve: riding into a new area loads dozens at once,
 * and the draws that no longer fit were dropped for that frame ("upload
 * buffer full", a flicker of missing pieces). A replacement that does not
 * fit waits for the next frame; the original texture shows until then. */
#define VKR_DRAW_RESERVE (12u << 20)
#define VKR_FRAMES 2                    /* frames in flight */
/* Offscreen targets kept (vkr_offscreen_use). 8 in SSX3NX; Halo 2 draws into
 * that many in one frame on Outskirts' beach, and has others it uses at times
 * (80008000, 64x64). */
/* XboxNX v0.20.17: 16 to 128. Conker keeps a 32x32 light map for each shiny
 * object, drawn once and read for many frames: over 26 in its bar. */
#define VKR_OFF_MAX 128
#define VKR_SPEC_WORDS 39               /* xbox.frag SPEC + S0..S37 */
#define VKR_PIPE_INDEX 32768            /* XboxNX v0.20.59: 8192 -> 32768 (several games in one run) */

struct VkrTex {
    uint64_t key;
    uint32_t w, h;
    uint64_t bytes;                 /* device memory it counts for */
    uint32_t flags;                 /* VKR_TEX_* */
    uint32_t last_use;              /* flip serial of the last lookup/update */
    VkImage img;
    VkDeviceMemory mem;             /* its own allocation (block < 0), else its block's */
    VkImageView view;
    int32_t block;                  /* texture pool block it lives in, -1 none (tex_mem_alloc) */
    VkDeviceSize mem_off, mem_size;
    uint32_t up_off, up_serial;     /* its upload: where in the staging buffer, upload_serial + 1 then */
    VkImageView one;                /* XboxNX v0.20.71: drawn surfaces, read with alpha 1 (tex_one) */
};

/* h2nx: vertex spans kept in each frame slot's buffer between its uses
 * (RECOMP_VKR_VCACHE, default on). A draw's vertices were copied into the
 * slot's upload buffer at every draw: 6% of the executor on the console in
 * Cairo's cinematic (run 30), mostly level and character geometry that does
 * not change while a level runs. A span of guest memory (the toolkit marks
 * which streams are) that was copied before is drawn from that copy while a
 * fingerprint of it (its first and last 64 bytes and 32 words between) is
 * unchanged, with a full hash at most every VKR_VC_REVERIFY flips; a changed
 * span is copied again, to new space, since a draw recorded earlier in the
 * frame may read the old copy. The region is per slot because the GPU reads
 * a slot's buffer until the slot is free again; when it fills, the slot's
 * spans are dropped the next time the slot is taken. */
#define VKR_VC_BYTES (48u << 20)        /* per slot, after VKR_BUF_BYTES (XboxNX: 24 -> 48, vc_by_id) */
#define VKR_VI_ENTRIES 8192u            /* XboxNX: vc_by_id, a power of two */
#define VKR_VC_ENTRIES 8192u            /* a power of two */
#define VKR_VC_MIN 1024u                /* smaller spans are copied at each draw */
#define VKR_VC_REVERIFY 32u             /* flips at most between full hashes of a kept span */
#define PCACHE_DMAX 64                  /* pipeline cache chunk files at most (pcache_new_chunk) */
struct VkrVSpan {
    const uint8_t *src;                 /* the span in guest memory (host address) */
    uint32_t bytes, off;                /* off: in the slot's buffer */
    uint32_t verified;                  /* flip_serial of its last full hash */
    uint64_t sample, full;
};

/* What one frame in flight owns: recorded while the previous one renders. */
typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkCommandBuffer pcmd;           /* the copy to the screen, its own submit (RECOMP_VK_SPLIT) */
    VkFence pfence;                 /* ... and when the GPU has run it */
    int pfence_used;
    VkBuffer buf, rb;
    VkDeviceMemory buf_mem, rb_mem;
    uint8_t *buf_map, *rb_map;
    int rb_noncoherent;             /* cached but not coherent: invalidate before reading */
    VkBuffer rbh;                   /* the full-resolution image (scale != 1) */
    VkDeviceMemory rbh_mem;
    uint8_t *rbh_map;
    int rbh_noncoherent;
    int busy;                       /* submitted, read-back not released yet */
    int split;                      /* XboxNX: part of a frame (vkr_split): nobody reads it back */
    /* RECOMP_VKR_GPUPROF: a timestamp after every draw of the frame */
    VkQueryPool qp;
    uint32_t nq;
    int qreset;
    uint32_t npass;                 /* render passes begun in the frame */
    int pskip;                      /* RECOMP_VKR_GPUPROF_EVERY: not this frame */
    struct VkrProfDraw *meta;
    /* h2nx: visibility tests (vkr_zpass): occlusion queries of this use */
    VkQueryPool oq;
    uint64_t oq_serial;             /* which use of the slot recorded them */
    uint64_t oq_done;               /* the use whose fence is known to have signalled */
    double oq_checked_ms;           /* zp_try's last fence check of an unfinished use */
    /* h2nx: new textures' uploads, submitted ahead of cmd (upload_begin) */
    VkCommandBuffer ucmd;
    int urec;                       /* ucmd is recording */
    uint32_t nup;                   /* uploads moved there this frame */
    struct VkrVSpan *vc;            /* h2nx: kept vertex spans (VKR_VC_ENTRIES) */
    struct VkrVId { uint64_t id; uint32_t off; } *vi;   /* XboxNX: the ones with a number (VKR_VI_ENTRIES) */
    uint32_t vc_next;               /* their region's next free byte */
    int vc_full;                    /* the region ran out: emptied when the slot is next taken */
} VkrFrame;

/* h2nx: visibility tests. A test is the draws between ZPASS begin and end;
 * it becomes one occlusion query per render pass it spans (segments), and its
 * report is written to guest memory once the frame that drew it is done. */
#define VKR_OQ_MAX   1024           /* queries per frame */
#define VKR_ZP_SEGS  16             /* render passes one test may span */
#define VKR_ZP_REPS  512            /* reports waiting for their frame */
struct VkrZSeg { int slot; uint32_t idx; uint64_t serial; float area; };
struct VkrZRep { uint32_t va; uint64_t stamp; double t0; int nseg, over; struct VkrZSeg seg[VKR_ZP_SEGS]; };

/* What a profiled draw was (RECOMP_VKR_GPUPROF). */
typedef struct VkrProfDraw {
    uint32_t nidx, topo, vsh, blend, src, dst, eq, mask, stages, final0, alpha;
    uint32_t tw[2], th[2], scw, sch;
    uint32_t rtw, rth;  /* the render target's size (0: a pass end or copy, no draw) */
    float psize;
    uint32_t pk;        /* the pipeline it drew with: 0 specialized, 1 interpreting (still compiling) */
} VkrProfDraw;
#define VKR_PROF_MAX 8192

enum { ZT_N = 5 };                      /* component orders: ZT_* in vkr.h */
struct VkrContext {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkCommandPool pool;
    VkrFrame fr[VKR_FRAMES];
    int cur;                        /* the frame being recorded */
    pthread_mutex_t lock;           /* fr[].busy */
    pthread_cond_t freed;
    uint32_t tex_gen;               /* bumped when every texture is freed */
    volatile int purge_req;         /* vkr_tex_purge: free them all at the next flip */
    uint32_t up_tex, up_hd, up_draw;  /* this frame's staging bytes by kind (overflow report) */
    int up_full_said;
    /* aliases of fr[cur] */
    VkCommandBuffer cmd;
    VkFence fence;
    VkPhysicalDeviceMemoryProperties mem;

    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkShaderModule vs, fs, fs_wdepth, vs_vsh;  /* fs_wdepth: W-buffered draws */
    /* The game's vertex programs compiled one by one (vsh_progs_gen.h):
     * modules made on first use; RECOMP_VSH_COMPILED=0 keeps the interpreter. */
    VkShaderModule vs_prog[VSH_DYN_MAX];
    VkShaderModule vs_vsh_open;     /* h2nx: without the near plane (near_open) */
    uint64_t vs_prog_draws, vs_interp_draws;
    /* XboxNX v0.22.0: vertices already in this recording's buffer (vs_id) */
    struct { uint64_t id; uint32_t serial, off; } vs_kept[2048];
    uint32_t vs_kept_hits;
    int vc_on;                      /* RECOMP_VKR_VCACHE: vertex spans kept between frames */
    uint64_t vc_hits, vc_copies, vc_saved, vc_copied, vc_checked;   /* per report: spans, bytes */
    VkShaderModule fs_tags[2];                 /* fs, fs_wdepth with rider tags (TAGS) */
    VkShaderModule fs_vol[3];                  /* XboxNX: with volume textures: plain, SBUMP; EYE */
    VkShaderModule fs_sbump[2];                /* h2nx: fs, fs_wdepth with signed bump textures (SBUMP) */
    VkShaderModule *fs_spec;                   /* h2nx: k_spec_frag's, one each (spec_frag_module) */
    int dual_src;                              /* dualSrcBlend enabled */
    int custom_border;                         /* h2nx: VK_EXT_custom_border_color: 1, 2 = also without a format */
    int depth_clamp;                           /* h2nx: depthClamp enabled */
    /* h2nx: visibility tests (vkr_zpass) */
    int oq_on, oq_precise, zp_active, zp_open, zp_nseg, zp_over, zp_nrep;
    uint32_t zp_open_idx, oq_next;
    float zp_open_area;
    uint64_t oq_serial_ctr;
    struct VkrZSeg zp_seg[VKR_ZP_SEGS];
    struct VkrZRep *zp_rep;
    void (*zp_write)(uint32_t va, uint64_t stamp, uint32_t count);
    int tags;                                  /* rider tags on: main-target draws write theirs to alpha */

    /* Pipelines by key: blend/topology/... (8 words) + the fragment
     * shader's specialization (VKR_SPEC_WORDS, see spec_words). A
     * specialized one is compiled by the worker (pipe_worker) while draws
     * use the interpreting one; pipe stays VK_NULL_HANDLE until then. */
    struct PipeEntry {
        uint32_t key[8 + VKR_SPEC_WORDS];
        VkPipeline pipe;                /* render thread */
        VkPipeline built;               /* the worker's result, under pj_lock */
        struct PipeEntry *next_job;
        int pending;                    /* queued or compiling (render thread) */
    } **pipes;
    int npipes, cappipes;
    int pipe_index[VKR_PIPE_INDEX];     /* open addressing: pipes[] index + 1, 0 = empty */
    int spec, spec_sync;                /* RECOMP_VKR_SPEC (default 1), RECOMP_VKR_SPEC_SYNC */
    pthread_mutex_t pj_lock;
    pthread_cond_t pj_cond;
    struct PipeEntry *pj_head, *pj_tail;
    int pj_started, pj_quit, pj_done;
    pthread_t pj_th2;           /* XboxNX v0.20.27: a second compile thread (pipe_worker2) */
    int pj_two;
    pthread_t pj_th, warm_th;   /* XboxNX: joined in vkr_destroy (see there) */
    int warm_join;
    /* The driver's pipeline cache (Switch: on the SD card, see pcache_load):
     * pcache holds what earlier runs saved and is only looked in; new
     * pipelines go to the current chunk, pdelta[pdelta_cur], whose own file
     * (<cache>.dNN) is quick to write. */
    VkPipelineCache pcache;
    struct PcacheChunk { VkPipelineCache h; unsigned made, saved; } pdelta[PCACHE_DMAX];
    int pdelta_cur;                 /* -1: no chunk (no cache file): new pipelines go to pcache */
    unsigned char pdelta_old[PCACHE_DMAX];  /* chunk files of earlier runs, merged into pcache */
    int pcache_compact;             /* write pcache whole once, then remove those files */
    int warm_started, warm_quit, warm_done;
    int warm_cold;                       /* no cache from an earlier run: vkr_warm_progress */
    uint32_t warm_i, warm_n;   /* the pipeline list's warm-up thread (pcache_warm): done, listed */
    uint32_t warm_next, warm_hit, warm_built, warm_failed, warm_slow;  /* its workers' (warm_work) */
    double pcache_saved_ms;         /* when it was last written (vkr_now_ms) */
    struct SamplerEntry { uint32_t key, border; VkSampler s; } samplers[64];
    int nsamplers;

    VkrTex *white;                  /* 1x1 fallback for unbound stages */
    VkrTex *white_cube;             /* h2nx: the same for the cube bindings (texc) */
    VkrTex *white_vol;              /* XboxNX: and for the volume shader's (texv) */
    VkrTex **texs;                  /* every texture, for lookup and teardown */
    uint32_t ntexs, captexs;
    uint64_t tex_bytes;
    struct VkrBlock *blocks;        /* texture memory pool (tex_mem_alloc) */
    uint32_t nblocks;
    int tex_pool;                   /* RECOMP_VKR_TEX_POOL: -1 not read yet */
    uint32_t pool_allocs, pool_blocks_made;
    int bc7;                        /* BC7 sampling: -1 not asked yet */
    float aniso;                    /* RECOMP_ANISO: max anisotropy, 0 = off */
    float aniso_max;                /* XboxNX v0.20.56: with vkr_set_aniso(1) */
    int tex_mips;                   /* RECOMP_TEX_MIPS: -1 not read yet */
    /* Lookup by key: open addressing over indices into texs (-1 empty),
     * a power of two at least twice ntexs. The linear search it replaces
     * scanned every texture ever made, for every stage of every draw --
     * after ~6 minutes of play the cache held tens of thousands and the
     * race fell from 60 to ~23 FPS. */
    int32_t *hidx;
    uint32_t hcap;
    uint32_t flip_serial;

    /* Internal resolution (RECOMP_RES): the target is sw x sh = w x h times
     * scale; positions, the guest's copy and the clip rectangle stay in guest
     * pixels (w x h). */
    float scale, scale_x;           /* scale_x = scale x 4/3 in widescreen */
    float squeeze2d;                /* widescreen: 2D (w == 1) narrowed to 4:3 */
    float squeeze_all;              /* 1: pillarbox -- every vertex narrowed to 4:3 */
    int present_fill;               /* h2nx: vkr_set_present_fill */
    uint32_t gsc[4];                /* the clip rectangle in guest pixels */
    uint32_t sw, sh;
    int wide_lines;
    float max_line;
    VkImage down;                   /* scale != 1: w x h copy for guest memory */
    VkDeviceMemory down_mem;
    VkImageView down_view;

    /* target */
    uint32_t w, h;
    float zmax;
    VkRect2D sc;                    /* current scissor (the NV2A clip rect) */
    VkImage color, depth;           /* what draws go to (multisampled with MSAA) */
    VkDeviceMemory color_mem, depth_mem;
    VkImageView color_view, depth_view;
    /* RECOMP_MSAA: samples per pixel of color/depth (1 = off); the frame is
     * resolved into `resolved` at the flip, and everything that reads the
     * frame (window, guest copy, CRT) reads that. */
    VkSampleCountFlagBits samples;
    /* Offscreen GPU targets (vkr_offscreen_use): the guest surface's address
     * as key; while one is current, the target fields above are its own and
     * the main target's are kept in `main`. */
    struct VkrOff {
        uint32_t key, w, h, sw, sh, valid, in_rt;
        uint32_t last_use;              /* flip_serial when last drawn or sampled */
        float scale, scale_x;
        VkImage color, depth;
        VkDeviceMemory color_mem, depth_mem;
        VkImageView color_view, depth_view;
        struct VkrTex *tex;
        uint32_t b8;                    /* XboxNX v0.20.39: in the guest, 1: B8, 2: G8B8, 3: 16-bit linear, 0: the rest */
        struct VkrTex *tex8[6];         /* and how the title reads it (vkr_offscreen_tex8) */
        uint32_t gen;                   /* XboxNX v0.20.49: times it has been drawn into (vkr_offscreen_cube) */
        int zfresh;                     /* see depth_fresh */
    } off[VKR_OFF_MAX];
    uint32_t off_bits[32];              /* XboxNX: which keys may be in off (off_may) */
    int noff, cur_off;
    struct {
        VkImage color, depth; VkImageView color_view, depth_view;
        uint32_t w, h, sw, sh; float scale, scale_x, squeeze2d, squeeze_all, zmax;
        VkRect2D sc; uint32_t gsc[4]; int color_valid; VkSampleCountFlagBits samples; int zfresh;
    } main;
    /* h2nx: depth buffers keyed by the guest's depth (zeta) address, shared by
     * every colour target drawn with it (vkr_use_zeta). Halo 2 writes depth while
     * drawing an offscreen surface and then draws the frame with depth EQUAL
     * against the same zeta. While one is bound, depth/depth_view above are its
     * own; the target's own depth image is kept in main_own_* / off[].depth. */
    struct VkrZeta {
        uint32_t key, sw, sh, valid, last_use;
        VkSampleCountFlagBits samples;
        VkImage img;
        VkDeviceMemory mem;
        VkImageView view;
        /* XboxNX: read as a texture (vkr_zeta_tex): its guest size, whether the
         * image can be sampled, what has been drawn into it, and the copy */
        uint32_t gw, gh, gen, copied;
        float wk, wk_near;              /* v0.20.27: W-buffered draws in it: their K (1 - K/w), and near_draw's; 0: Z */
        int samp;
        VkImageView zview, sview;       /* its depth and its stencil */
        VkImage ci;
        VkDeviceMemory cmem;
        VkImageView cview;
        VkrTex *tex[ZT_N];
    } zeta[8];
    int zeta_samp;                      /* a depth buffer was asked for as a texture: from then on they can be */
    VkDescriptorSetLayout zt_dsl;
    VkPipelineLayout zt_layout;
    VkPipeline zt_pipe;
    VkSampler zt_near;
    int nzeta, zeta_cur;
    VkDebugUtilsMessengerEXT dbg;       /* XboxNX: see dbg_start */
    VkImage main_own_depth;
    VkImageView main_own_depth_view;
    /* h2nx: a copy of the main target for draws that sample the frame being
     * built (vkr_main_tex) */
    /* XboxNX: copies of offscreen targets (vkr_offscreen_self), one a size */
    struct { VkImage img; VkDeviceMemory mem; VkImageView view; uint32_t w, h; struct VkrTex *tex; } ocopy[8];
    /* XboxNX v0.20.49: cube maps whose faces are drawn (vkr_offscreen_cube) */
    struct VkrCubo { uint32_t key, size, last_use; VkImage img; VkDeviceMemory mem; VkImageView view; struct VkrTex *tex;
                     struct { uint32_t key, gen; } f[6]; } cubo[4];
    VkImage mcopy;
    VkDeviceMemory mcopy_mem;
    VkImageView mcopy_view;
    uint32_t mcopy_w, mcopy_h;
    struct VkrTex *mcopy_tex;
    /* h2nx: main_gen counts passes begun on the main target (every write
     * to it starts one after a copy has ended the pass); mcopy_gen is the
     * count when mcopy was taken, so the copy stands until main is written */
    uint32_t main_gen, mcopy_gen;
    int mcopy_ok;
    uint32_t mcopy_n, mcopy_reused;
    /* XboxNX v0.20.25: see self_live */
    struct VkrTex *live_tex;
    struct VkrTex main_one;         /* the main target's view with alpha 1, for live_tex */
    int live;                       /* the target's image is in GENERAL: drawn into and sampled */
    uint32_t live_flip, live_n;     /* copies taken in this frame */
    VkImage resolved;
    VkDeviceMemory resolved_mem;
    VkImageView resolved_view;
    VkFormat depth_fmt;             /* D32_SFLOAT_S8_UINT (or D24S8; D32 = no stencil) */
    int has_stencil;
    VkImageView depth_sview;        /* depth only, for sampling (the scene pass) */
    int recording, in_pass;
    int color_valid;
    int depth_fresh;                    /* XboxNX: the colour is good, the depth is a new image: cleared by its first pass */

    /* per-frame upload buffer (alias of fr[cur]) */
    VkBuffer buf;
    uint8_t *buf_map;
    uint32_t buf_used;
    uint32_t upload_serial;         /* bumped whenever buf_used restarts */
    uint32_t work;                  /* XboxNX: draws and passes recorded since the last submit (vkr_heavy) */
    uint64_t dyn_key;               /* h2nx: vkr_dyn_set's texture now (0: none) */
    uint32_t dyn_next, dyn_extra;

    /* vkr_draw_vsh: the constants and program last uploaded in this
     * recording, reused while unchanged. */
    uint32_t vsh_serial, vsh_const_off, vsh_prog_off, vsh_prog_hash, vsh_prog_n;
    uint32_t vsh_hdr_off, vsh_hdr[100];
    uint32_t vsh_consts_gen;            /* the constants' change count at their upload */
    uint32_t vsh_consts_n;              /* ... and how many of the 192 were uploaded */
    struct { uint32_t hash, n; } vsh_cn[64];    /* per program: constants it can read (vsh_const_count) */  /* vkr_draw_vsh_raw: the last format header uploaded */
    /* What the draws of the current rendering pass last set (VkrBound):
     * a draw only records the commands whose state changed. Reset at every
     * vkCmdBeginRendering (begin_pass); RECOMP_VKR_NO_DEDUP=1 turns it off. */
    struct VkrBound {
        int valid, bufs;            /* bufs: vertex + index buffer bound at 0 */
        VkPipeline pipe;
        float pcv[8], sq[4], pcz[4];
        uint32_t pcf[5], pcu[4];
        int have_pcv, have_sq, have_pcf, have_pcu, have_pcz;
        int have_vp;                /* h2nx: the viewport's x and width (VkrDrawState.squeeze) */
        float vp_x, vp_w, vp_z;
        VkDescriptorImageInfo di[4];
        VkDescriptorImageInfo dc[4];        /* h2nx: the cube bindings (texc) */
        uint32_t ub, ds_n;          /* uniform offset and descriptor count last pushed */
        int have_ds;
        int depth_test, depth_write;
        VkCompareOp depth_op;
        int have_depth;
        uint32_t stencil[8];
        int have_stencil;
        int cull, front, have_cull;
        float blend[4];
        int have_blend;
    } bnd;
    /* The combiner uniforms last uploaded in this recording, and where:
     * an unchanged block is not uploaded again (nor the descriptor pushed). */
    uint32_t ubo_serial, ubo_off;
    VkrUniforms ubo_last;
    int dedup;                      /* -1 unread, 0 off, 1 on */
    /* RECOMP_VKR_GPUPROF=<ms> */
    double prof_thr, ts_period;
    unsigned prof_said, prof_slow;
    uint32_t pipe_cache_hits;           /* pipelines made at once from the cache (pipe_entry) */
    int pipe_pend;                      /* XboxNX: get_pipeline's last compiled program is still compiling */
    uint32_t pipe_kind;                 /* get_pipeline's last: 0 specialized, 1 interpreter fallback */
    uint32_t n_draw_spec, n_draw_interp; /* draws per kind, for the stats line */
    uint32_t n_draw_waits;               /* h2nx: of the last, left out (light_waits) */
    uint32_t img_gen;                    /* h2nx: vkr_tex_gen */
    int prof_frame;                 /* RECOMP_VKR_GPUPROF_FRAME=1: frame start/end only */
    int prof_every;                 /* RECOMP_VKR_GPUPROF_EVERY=<n>: one frame in n timed */
    unsigned prof_count;
    float vsh_consts[192][4];

    /* RECOMP_CRT=1: CRT post-process of the full-resolution image (crt.frag).
     * crt_in: the frame with mips, crt_out: what the window gets. */
    int crt;
    float crt_p[10];                /* curv scan mask vig ab glow bright mpitch flicker noise;
                                     * mpitch 0 = auto */
    VkDescriptorSetLayout crt_dsl;
    VkPipelineLayout crt_layout;
    VkShaderModule crt_vs, crt_fs;
    VkPipeline crt_pipe;
    VkSampler crt_samp;
    VkImage crt_in, crt_out;
    VkDeviceMemory crt_in_mem, crt_out_mem;
    VkImageView crt_in_view, crt_out_view;
    uint32_t crt_levels;

    /* The scene pass (scene.frag): RECOMP_MBLUR, on frames with a camera
     * (vkr_scene_set). sc_in: a copy of the frame for it to read. */
    int scene;
    float sc_p[9];                  /* mblur | near mindist edge cap speed s0 s1 reach */
    VkrScene cam;
    int cam_valid;
    VkDescriptorSetLayout sc_dsl;
    VkPipelineLayout sc_layout;
    VkShaderModule sc_fs;
    VkPipeline sc_pipe;
    int scene_done;                 /* ran this frame (before the HUD, vkr_scene_run) */
    VkSampler sc_near, sc_lin;
    VkImage sc_in;
    VkDeviceMemory sc_in_mem;
    VkImageView sc_in_view;

    /* Switch: frames straight to the screen (RECOMP_VK_PRESENT, default on).
     * A swapchain on the default NWindow (NVK's VK_NN_vi_surface) instead of
     * reading every frame back for the CPU presenter (fb_present_nx.c): no
     * 3.7 MB full-resolution copy to host memory, no CPU copy of it, no blit.
     * present.frag draws the frame into the swapchain image with the gamma
     * ramp and the FPS overlay. The window passes from the CPU presenter to
     * the swapchain at the first flip (xbox_FramebufferHandOver); a failure
     * hands it back and the read-back path carries on. */
    int present;                    /* wanted, and the surface exists */
    volatile int pr_on;             /* the swapchain is live */
    int pr_stop;                    /* failing: back to the CPU presenter at the next flip */
    int pr_recreate;                /* out of date: rebuild the swapchain */
    unsigned pr_fails, pr_frames;
    VkSurfaceKHR surf;
    VkSwapchainKHR swap;
    VkFormat swap_fmt;
    VkExtent2D swap_ext;
    uint32_t swap_n;
    VkImage swap_img[8];
    VkImageView swap_view[8];
    VkSemaphore swap_done[8];       /* rendered: presentation may start (per image) */
    VkSemaphore acq[VKR_FRAMES];    /* image acquired (per frame slot) */
    VkDescriptorSetLayout pr_dsl;
    VkPipelineLayout pr_layout;
    VkPipeline pr_pipe, pr_pipe_hd;     /* XboxNX v0.20.74: _hd, with the picture filter */
    float pr_filter[4];                 /* sharpness, relief, colour, edges (all 0: no filter) */
    VkFormat pr_pipe_fmt;
    VkSampler pr_lin, pr_near;
    VkImage pr_ramp, pr_ov;         /* 256 x 1 gamma ramp, the overlay's corner */
    VkDeviceMemory pr_ramp_mem, pr_ov_mem;
    VkImageView pr_ramp_view, pr_ov_view;
    unsigned pr_ramp_serial, pr_ov_serial;
    int pr_ramp_valid, pr_ov_valid, pr_ov_on;
    int pr_hold;                    /* this flip is not shown: the screen keeps the last one */

    /* h2nx: each frame's time on the GPU (vkr_gpu_ms) */
    struct {
        VkQueryPool qp[VKR_FRAMES];
        int tried, on, open[VKR_FRAMES], used[VKR_FRAMES];
        float period;
        double sum, worst;
        unsigned n;
    } gt;
    /* h2nx: the picture as a tube television shows it (tube_record) */
    struct {
        int on;                     /* asked for */
        int ok;                     /* 0 not tried, 1 there, -1 it could not be made */
        VkImage img[6];             /* the signal, then the glow's five sizes */
        VkDeviceMemory mem[6];
        VkImageView view[6];
        VkDescriptorSetLayout dsl;
        VkPipelineLayout layout;
        VkPipeline sig, down, up, fin, hd;
        VkFormat fin_fmt;
        VkSampler lin;
        float par[16];
        VkQueryPool qp[VKR_FRAMES]; /* its time on the GPU */
        int q_used[VKR_FRAMES];
        float ts_period;
        double ms;
        unsigned frames;
        double sum; unsigned n;     /* since vkr_gpu_ms's last */
        /* tests: the next frame as the tube shows it, W x H, into a file */
        const char *shot;
        uint32_t sw, sh;
        VkImage simg; VkDeviceMemory smem; VkImageView sview;
        VkBuffer sbuf; VkDeviceMemory sbmem; void *smap;
    } tube;

    /* SSX3NX_BOOST_LINES: speed lines at the screen edges while boosting
     * (speedlines.frag, vkr_speedlines), before the HUD. */
    VkPipelineLayout sl_layout;
    VkPipeline sl_pipe;
    VkDescriptorSetLayout sl_dsl;   /* binding 0: the frame copy (sc_in), for the edge blur */
    VkSampler sl_lin;
    int sl_tried, sl_want, sl_noblur;
    int sl_half_ok;                 /* BGRA8 blits with a linear filter (SSX3NX_BOOST_BLUR_HALF) */
    VkImage sl_half;                /* the frame at half size, for the edge blur */
    VkDeviceMemory sl_half_mem;
    VkImageView sl_half_view;
};

/* ── Pipeline cache ───────────────────────────────────────────────
 *
 * NVK compiles every pipeline from NIR on the CPU, and the uber fragment
 * shader takes seconds on the console's A57 (2.7 s and 5.9 s for the first
 * two in SSX3NX.log), every boot -- Mesa's own disk cache does not run
 * there. The driver's VkPipelineCache is kept on the SD card instead:
 * H2NX_VK_PIPECACHE (or SSX3NX_VK_PIPECACHE)=<path>, on the Switch by default
 * vk_pipeline.cache beside the .nro (RECOMP_SYSTEM_DIR, which nx_switch.c
 * sets), "0" for none; elsewhere only with a path (desktop drivers keep their
 * own). h2nx: the fallback was SSX3NX's own folder, and h2nx's first
 * runs on the console read and added to SSX3NX's cache. Written at exit too
 * (there may be no clean exit: HOME, power). After OpenTrickyNX's
 * d3d8_vk_core.c pcache_load/save.
 *
 * Written in pieces (2026-12-08). The whole cache was 118-130 MB, and each
 * write took 4.4-6.5 s every 90 s while new pipelines came, with compiles
 * held up behind it and the SD card busy under the game's own reads. Now the
 * file holds what earlier runs made and is only looked in (cache-only
 * creates, pipe_create); new pipelines go to a chunk cache whose own file,
 * <cache>.dNN, is written every 30 s while it grows, and once it reaches
 * PCACHE_CHUNK it is left as it is and the next new pipeline starts another.
 * At start every chunk file is merged into the cache; from 16 of them on, the
 * merged cache is written whole once (on the compile thread, when idle: in
 * the menus) and those chunk files removed. */
#define PCACHE_CHUNK (8u << 20)
static size_t pcache_chunk_bytes(void)  /* H2NX_PCACHE_CHUNK_KB: another size (tests) */
{
    static size_t n;
    if (!n) {
        const char *e = getenv("H2NX_PCACHE_CHUNK_KB");
        n = e && atoi(e) > 0 ? (size_t)atoi(e) << 10 : PCACHE_CHUNK;
    }
    return n;
}
#if defined(__SWITCH__)
uint32_t svcGetThreadPriority(int32_t *priority, uint32_t handle);    /* libnx */
uint32_t svcSetThreadPriority(uint32_t handle, uint32_t priority);
#endif
static char s_pcache_path[512];
static pthread_mutex_t s_pcache_lock = PTHREAD_MUTEX_INITIALIZER;

/* The shaders every pipeline is built from (xbox.frag in its four builds,
 * the two vertex shaders), hashed. The driver keys each cached pipeline on
 * its shaders, so a change to these makes every entry in the file dead: run 25
 * and run 26 each found 2-4 of 300-odd pipelines there after xbox.frag
 * changed, compiled the rest again (225 s of compiling in run 26), and the
 * dead entries stayed in the file (99 MB, all read into memory at start).
 * The hash is kept in <cache>.id; a file written for other shaders is not
 * loaded. A cache with no .id file (written before this) is loaded as it is. */
static unsigned long long s_pcache_id;
static unsigned long long pcache_shader_id(void)
{
    static const struct { const unsigned char *p; unsigned long n; } s[] = {
        {xbox_vert_spv, sizeof xbox_vert_spv}, {xbox_frag_spv, sizeof xbox_frag_spv},
        {xbox_frag_wdepth_spv, sizeof xbox_frag_wdepth_spv},
        {xbox_frag_tags_spv, sizeof xbox_frag_tags_spv},
        {xbox_frag_wdepth_tags_spv, sizeof xbox_frag_wdepth_tags_spv},
        {xbox_vsh_vert_spv, sizeof xbox_vsh_vert_spv},
    };
    unsigned long long h = 1469598103934665603ull;      /* FNV-1a */
    unsigned i;
    unsigned long j;
    for (i = 0; i < sizeof s / sizeof s[0]; i++)
        for (j = 0; j < s[i].n; j++)
            h = (h ^ s[i].p[j]) * 1099511628211ull;
    if (SPEC_FRAG_N)                    /* h2nx: and the shaders specialized at build time */
        for (j = 0; j < sizeof k_spec_frag_code / sizeof k_spec_frag_code[0]; j++)
            h = (h ^ k_spec_frag_code[j]) * 1099511628211ull;
    return h;
}

static void pcache_write_id(void)
{
    char path[600];
    FILE *f;
    snprintf(path, sizeof path, "%s.id", s_pcache_path);
    if ((f = fopen(path, "wb"))) {
        fprintf(f, "%016llx\n", s_pcache_id);
        fclose(f);
    }
}

static void pcache_chunk_path(char *out, size_t n, int i)
{
    snprintf(out, n, "%s.d%02d", s_pcache_path, i);
}

static void *pcache_read(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    void *data = NULL;
    *n = 0;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (*n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0 &&
        (data = malloc((size_t)*n)) && fread(data, 1, (size_t)*n, f) != (size_t)*n) {
        free(data);
        data = NULL;
    }
    fclose(f);
    return data;
}

/* data to path through <path>.part: an interrupted write leaves the old file */
static int pcache_write(const char *path, const void *data, size_t n)
{
    char tmp[640];
    FILE *f;
    int ok;
    snprintf(tmp, sizeof tmp, "%s.part", path);
    if (!(f = fopen(tmp, "wb")))
        return 0;
    ok = fwrite(data, 1, n, f) == n;
    if (fclose(f) != 0)
        ok = 0;
    if (ok) {
        remove(path);
        ok = rename(tmp, path) == 0;
    }
    if (!ok)
        remove(tmp);
    return ok;
}

/* A new, empty chunk at the first index with neither a chunk of this run nor
 * a file of an earlier one; 0 when there is none. */
/* XboxNX: every VkDeviceMemory still held, so that vkr_destroy gives all of it
 * back (the offscreen targets and a few buffers live as long as the context). */
static pthread_mutex_t s_mem_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { VkDeviceMemory m; VkDeviceSize size; } *s_mem;
static size_t s_mem_n, s_mem_cap;
static VkDeviceSize s_mem_bytes, s_mem_peak;
static unsigned s_mem_fails;
static VkResult mem_alloc(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *cb, VkDeviceMemory *m)
{
    VkResult r = vkAllocateMemory(d, ai, cb, m);
    if (r != VK_SUCCESS) {
        if (s_mem_fails++ < 8 || s_mem_fails % 1000 == 0)
            vk_say_error("[VKR] no GPU memory: %u KB asked (%d); %u MB in %u pieces held, %u MB at most\n",
                         (unsigned)(ai->allocationSize >> 10), (int)r, (unsigned)(s_mem_bytes >> 20), (unsigned)s_mem_n,
                         (unsigned)(s_mem_peak >> 20));
        return r;
    }
    pthread_mutex_lock(&s_mem_lock);
    if (s_mem_n == s_mem_cap) {
        size_t nc = s_mem_cap ? s_mem_cap * 2 : 256;
        void *p = realloc(s_mem, nc * sizeof *s_mem);
        if (p)
            s_mem = p, s_mem_cap = nc;
    }
    if (s_mem_n < s_mem_cap) {
        s_mem[s_mem_n].m = *m;
        s_mem[s_mem_n++].size = ai->allocationSize;
        s_mem_bytes += ai->allocationSize;
        if (s_mem_bytes > s_mem_peak)
            s_mem_peak = s_mem_bytes;
    }
    pthread_mutex_unlock(&s_mem_lock);
    return r;
}
static void mem_free(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *cb)
{
    if (!m)
        return;
    pthread_mutex_lock(&s_mem_lock);
    for (size_t i = s_mem_n; i-- > 0;)
        if (s_mem[i].m == m) {
            s_mem_bytes -= s_mem[i].size;
            s_mem[i] = s_mem[--s_mem_n];
            break;
        }
    pthread_mutex_unlock(&s_mem_lock);
    vkFreeMemory(d, m, cb);
}
static void mem_free_rest(VkDevice d)
{
    for (size_t i = 0; i < s_mem_n; i++)
        vkFreeMemory(d, s_mem[i].m, NULL);
    free(s_mem);
    s_mem = NULL;
    s_mem_n = s_mem_cap = 0;
    s_mem_bytes = 0;
}
#define vkAllocateMemory mem_alloc
#define vkFreeMemory mem_free

#if defined(__SWITCH__)
static void pr_destroy_swap(VkrContext *c);
#endif

static int pcache_new_chunk(VkrContext *c)
{
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    int i;
    for (i = 0; i < PCACHE_DMAX; i++)
        if (!c->pdelta[i].h && !c->pdelta_old[i])
            break;
    if (i == PCACHE_DMAX || vkCreatePipelineCache(c->dev, &ci, NULL, &c->pdelta[i].h) != VK_SUCCESS)
        return 0;
    c->pdelta[i].made = c->pdelta[i].saved = 0;
    __atomic_store_n(&c->pdelta_cur, i, __ATOMIC_RELEASE);
    return 1;
}

/* ── The pipeline list (h2nx, 2026-12-08) ─────────────────────────
 * Every pipeline the renderer makes is noted by its key in <cache>.keys;
 * at start a background thread (pcache_warm: VKWARM, lowest priority, core
 * 2) builds those the cache does not hold, in time the other threads leave
 * free. A level played before on this console -- or a list shipped with a
 * build -- then does not compile while it is played, and the list outlives
 * the cache: a build with new shaders drops the cache, and the list rebuilds
 * it unattended. A record is the key with a compiled vertex program's index
 * (key[5] >= 2) as 2 and the program's hash beside it, which survives a
 * rebuilt program set. PCACHE_KEYS_VERSION changes when a key word does. */
#define PCACHE_KEY_WORDS (8 + VKR_SPEC_WORDS)
#define PCACHE_REC_WORDS (PCACHE_KEY_WORDS + 1)
#define PCACHE_KEYS_VERSION 1u
#define PCACHE_KEYS_MAGIC 0x4B503248u               /* "H2PK" */
static pthread_mutex_t s_mf_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t (*s_mf)[PCACHE_REC_WORDS];
static uint32_t s_mf_n, s_mf_cap, s_mf_written, s_mf_loaded;
static uint32_t s_mf_warm;                          /* the warm-up's: the file's, then the build's own (mf_ship) */
static uint32_t *s_mf_idx, s_mf_icap;               /* record index + 1, 0 empty */
static int s_mf_fresh = 1;                          /* no valid file yet: write one whole */

static uint64_t mf_hash(const uint32_t *r)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    int i;
    for (i = 0; i < PCACHE_REC_WORDS; i++) {
        h = (h ^ r[i]) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

/* s_mf_lock held; 1 if r is new */
static int mf_add(const uint32_t *r)
{
    uint32_t i, k;
    if (s_mf_icap)
        for (i = (uint32_t)mf_hash(r) & (s_mf_icap - 1); s_mf_idx[i]; i = (i + 1) & (s_mf_icap - 1))
            if (!memcmp(s_mf[s_mf_idx[i] - 1], r, sizeof s_mf[0]))
                return 0;
    if (s_mf_n == s_mf_cap) {
        uint32_t cap = s_mf_cap ? s_mf_cap * 2 : 512;
        void *np = realloc(s_mf, (size_t)cap * sizeof s_mf[0]);
        if (!np)
            return 0;
        s_mf = (uint32_t (*)[PCACHE_REC_WORDS])np;
        s_mf_cap = cap;
    }
    if ((s_mf_n + 1) * 2 > s_mf_icap) {
        uint32_t icap = s_mf_icap ? s_mf_icap * 2 : 1024, *ni = (uint32_t *)calloc(icap, sizeof *ni);
        if (!ni)
            return 0;
        for (k = 0; k < s_mf_n; k++) {
            for (i = (uint32_t)mf_hash(s_mf[k]) & (icap - 1); ni[i]; i = (i + 1) & (icap - 1))
                ;
            ni[i] = k + 1;
        }
        free(s_mf_idx);
        s_mf_idx = ni;
        s_mf_icap = icap;
    }
    memcpy(s_mf[s_mf_n], r, sizeof s_mf[0]);
    for (i = (uint32_t)mf_hash(r) & (s_mf_icap - 1); s_mf_idx[i]; i = (i + 1) & (s_mf_icap - 1))
        ;
    s_mf_idx[i] = ++s_mf_n;
    return 1;
}

/* A pipeline made (pipe_entry): onto the list. */
static void mf_note(const uint32_t *key)
{
    uint32_t r[PCACHE_REC_WORDS];
    if (!s_pcache_path[0])
        return;
    memcpy(r + 1, key, PCACHE_KEY_WORDS * sizeof *key);
    r[0] = 0;
    if (key[5] >= 2 && key[5] - 2 < (uint32_t)dyn_n()) {
        r[0] = s_dyn[key[5] - 2].hash;
        r[1 + 5] = 2;
    }
    pthread_mutex_lock(&s_mf_lock);
    mf_add(r);
    pthread_mutex_unlock(&s_mf_lock);
}

/* The warm-up thread (pcache_warm): its compiles say so in the log. */
static __thread int t_warm;

/* Whether the pipeline list loaded at start holds this key (the log). */
static int mf_listed(const uint32_t *key)
{
    uint32_t r[PCACHE_REC_WORDS], i;
    int found = 0;
    memcpy(r + 1, key, PCACHE_KEY_WORDS * sizeof *key);
    r[0] = 0;
    if (key[5] >= 2 && key[5] - 2 < (uint32_t)dyn_n()) {
        r[0] = s_dyn[key[5] - 2].hash;
        r[1 + 5] = 2;
    }
    pthread_mutex_lock(&s_mf_lock);
    if (s_mf_icap)
        for (i = (uint32_t)mf_hash(r) & (s_mf_icap - 1); s_mf_idx[i]; i = (i + 1) & (s_mf_icap - 1))
            if (s_mf_idx[i] <= s_mf_loaded && !memcmp(s_mf[s_mf_idx[i] - 1], r, sizeof s_mf[0])) {
                found = 1;
                break;
            }
    pthread_mutex_unlock(&s_mf_lock);
    return found;
}

/* A record as this build's key: the vertex program's index from its hash,
 * or the interpreter (1) when this build did not compile that program. */
static void mf_key(const VkrContext *c, const uint32_t *r, uint32_t *key)
{
    memcpy(key, r + 1, PCACHE_KEY_WORDS * sizeof *key);
    if (key[5] >= 2) {
        int i = dyn_find(r[0]);
        (void)c;
        key[5] = i >= 0 ? 2u + (uint32_t)i : 1u;
    }
}

static void mf_load(void)
{
    char path[640];
    uint32_t hdr[4], r[PCACHE_REC_WORDS];
    FILE *f;
    snprintf(path, sizeof path, "%s.keys", s_pcache_path);
    if (!(f = fopen(path, "rb")))
        return;
    if (fread(hdr, sizeof hdr, 1, f) == 1 && hdr[0] == PCACHE_KEYS_MAGIC && hdr[1] == PCACHE_KEYS_VERSION
        && hdr[2] == PCACHE_REC_WORDS) {
        pthread_mutex_lock(&s_mf_lock);
        while (fread(r, sizeof r, 1, f) == 1)
            mf_add(r);
        s_mf_written = s_mf_loaded = s_mf_n;
        pthread_mutex_unlock(&s_mf_lock);
        s_mf_fresh = 0;
    } else
        vk_say("[VKR] pipeline list %s: another format, started again\n", path);
    fclose(f);
    vk_say("[VKR] pipeline list: %u pipelines\n", s_mf_loaded);
}

/* h2nx: the list shipped with the build (pipe_list_gen.h,
 * tools/gen_pipe_list.py), behind the card's: the warm-up builds those too,
 * so a level not played on this console yet has most of its pipelines. */
static void mf_ship(void)
{
    uint32_t i;
    _Static_assert(sizeof k_pipe_list[0] == PCACHE_REC_WORDS * 4, "tools/gen_pipe_list.py: another record size");
    pthread_mutex_lock(&s_mf_lock);
    for (i = 0; i < PIPE_LIST_N; i++)
        mf_add(k_pipe_list[i]);
    s_mf_warm = s_mf_n;
    pthread_mutex_unlock(&s_mf_lock);
    if (s_mf_warm > s_mf_loaded)
        vk_say("[VKR] pipeline list: %u more from this build\n", s_mf_warm - s_mf_loaded);
}

/* The records not yet on the card, appended (s_pcache_lock held). */
static void mf_write(void)
{
    char path[640];
    uint32_t n, w, hdr[4] = {PCACHE_KEYS_MAGIC, PCACHE_KEYS_VERSION, PCACHE_REC_WORDS, 0};
    uint32_t (*copy)[PCACHE_REC_WORDS];
    FILE *f;
    pthread_mutex_lock(&s_mf_lock);
    n = s_mf_n;
    w = s_mf_fresh ? 0 : s_mf_written;
    copy = n > w ? (uint32_t (*)[PCACHE_REC_WORDS])malloc((size_t)(n - w) * sizeof s_mf[0]) : NULL;
    if (copy)
        memcpy(copy, s_mf[w], (size_t)(n - w) * sizeof s_mf[0]);
    pthread_mutex_unlock(&s_mf_lock);
    if (!copy)
        return;
    snprintf(path, sizeof path, "%s.keys", s_pcache_path);
    if ((f = fopen(path, s_mf_fresh ? "wb" : "ab"))) {
        int ok = (!s_mf_fresh || fwrite(hdr, sizeof hdr, 1, f) == 1)
              && fwrite(copy, sizeof copy[0], n - w, f) == n - w;
        if (fclose(f) != 0)
            ok = 0;
        if (ok) {
            s_mf_written = n;
            s_mf_fresh = 0;
        }
    }
    free(copy);
}

static void pcache_load(VkrContext *c)
{
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    const char *e = getenv("H2NX_VK_PIPECACHE");
    char cp[640];
    void *data = NULL;
    long n = 0, dbytes = 0;
    int stale = 0, i, nd = 0;
    FILE *f;
    c->pdelta_cur = -1;
    if (!e || !*e)
        e = getenv("SSX3NX_VK_PIPECACHE");
    if (e && !strcmp(e, "0"))
        s_pcache_path[0] = 0;
    else if (e && *e)
        snprintf(s_pcache_path, sizeof s_pcache_path, "%s", e);
    else {
#if defined(__SWITCH__)
        const char *d = getenv("RECOMP_SYSTEM_DIR");
        snprintf(s_pcache_path, sizeof s_pcache_path, "%s/vk_pipeline.cache",
                 d && *d ? d : "sdmc:/switch/h2nx");
#else
        s_pcache_path[0] = 0;
#endif
    }
    s_pcache_id = pcache_shader_id();
    if (s_pcache_path[0]) {
        char idpath[600];
        unsigned long long was;
        snprintf(idpath, sizeof idpath, "%s.id", s_pcache_path);
        if ((f = fopen(idpath, "rb"))) {
            if (fscanf(f, "%llx", &was) == 1 && was != s_pcache_id)
                stale = 1;
            fclose(f);
        }
    }
    if (stale) {
        /* every entry is dead: the files go, or a chunk written this run (which
         * writes the new .id) would bring the old cache back next time */
        vk_say("[VKR] pipeline cache %s: written for other shaders, removed"
                " (every pipeline is compiled again this run)\n", s_pcache_path);
        remove(s_pcache_path);
        for (i = 0; i < PCACHE_DMAX; i++) {
            pcache_chunk_path(cp, sizeof cp, i);
            remove(cp);
        }
    } else if (s_pcache_path[0])
        data = pcache_read(s_pcache_path, &n);
    ci.initialDataSize = data ? (size_t)n : 0;
    ci.pInitialData = data;
    if (vkCreatePipelineCache(c->dev, &ci, NULL, &c->pcache) != VK_SUCCESS) {
        /* a cache from another driver build: start empty */
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        if (vkCreatePipelineCache(c->dev, &ci, NULL, &c->pcache) != VK_SUCCESS)
            c->pcache = VK_NULL_HANDLE;
    }
    free(data);
    if (c->pcache && s_pcache_path[0] && !stale) {
        for (i = 0; i < PCACHE_DMAX; i++) {        /* the chunks earlier runs wrote */
            VkPipelineCache t;
            long m;
            void *d;
            pcache_chunk_path(cp, sizeof cp, i);
            if (!(d = pcache_read(cp, &m)))
                continue;
            ci.initialDataSize = (size_t)m;
            ci.pInitialData = d;
            if (vkCreatePipelineCache(c->dev, &ci, NULL, &t) == VK_SUCCESS) {
                if (vkMergePipelineCaches(c->dev, c->pcache, 1, &t) == VK_SUCCESS) {
                    nd++;
                    dbytes += m;
                }
                vkDestroyPipelineCache(c->dev, t, NULL);
            }
            c->pdelta_old[i] = 1;      /* its index stays taken until the cache is written whole */
            free(d);
        }
        c->pcache_compact = nd >= 16;
    }
    if (s_pcache_path[0]) {
        mf_load();                      /* the list outlives the cache (shaders changed) */
        mf_ship();
    }
    if (c->pcache && s_pcache_path[0] && !pcache_new_chunk(c))
        c->pcache_compact = 1;          /* no index free: new pipelines go to the cache, written whole */
    c->warm_cold = c->pcache && s_pcache_path[0] && n <= 0 && dbytes <= 0;
    vk_say("[VKR] pipeline cache %s: %ld bytes loaded, %d chunk files merged (%ld bytes)%s%s\n",
            s_pcache_path[0] ? s_pcache_path : "(off)", n, nd, dbytes,
            c->pcache ? "" : " -- no cache", c->pcache_compact ? ", to be written whole" : "");
    c->pcache_saved_ms = vkr_now_ms();  /* the first write 30 s on at the earliest */
}

static void pcache_save(VkrContext *c, int force)
{
    double t0 = vkr_now_ms();
    char cp[640];
    int i, any = 0;
    if (!c->pcache || !s_pcache_path[0])
        return;
    for (i = 0; i < PCACHE_DMAX; i++)
        if (c->pdelta[i].h && __atomic_load_n(&c->pdelta[i].made, __ATOMIC_RELAXED) != c->pdelta[i].saved)
            any = 1;
    if (__atomic_load_n(&s_mf_n, __ATOMIC_RELAXED) != s_mf_written || (s_mf_fresh && s_mf_n))
        any = 1;
    if (!any && !c->pcache_compact)
        return;
    /* force: 1 now (exit), 2 the compile thread idle for 5 s (what a burst
     * of compiles made is saved once it ends, not up to 30 s later: a run
     * ended by the system or a kill keeps it), 0 at most every 30 s */
    if (force != 1 && !c->pcache_compact && t0 - c->pcache_saved_ms < (force == 2 ? 5000.0 : 30000.0))
        return;
#if defined(__SWITCH__)
    /* On the compile thread, which shares core 1 with the audio thread (up
     * to 90% of the core in Outskirts): background priority, behind audio
     * and the flips. */
    int32_t prio0 = -1;
    if (svcGetThreadPriority(&prio0, 0xFFFF8000u) != 0)
        prio0 = -1;
    svcSetThreadPriority(0xFFFF8000u, 0x3B);
#endif
    pthread_mutex_lock(&s_pcache_lock);
    c->pcache_saved_ms = t0;
    mf_write();
    if (c->pcache_compact) {
        size_t n = 0;
        void *data;
        int ok = 0;
        c->pcache_compact = 0;          /* once a run, even if it fails */
        if (vkGetPipelineCacheData(c->dev, c->pcache, &n, NULL) == VK_SUCCESS && n && (data = malloc(n))) {
            if (vkGetPipelineCacheData(c->dev, c->pcache, &n, data) == VK_SUCCESS)
                ok = pcache_write(s_pcache_path, data, n);
            free(data);
        }
        if (ok) {
            pcache_write_id();
            for (i = 0; i < PCACHE_DMAX; i++)
                if (c->pdelta_old[i]) {
                    pcache_chunk_path(cp, sizeof cp, i);
                    remove(cp);
                    c->pdelta_old[i] = 0;
                }
            if (c->pdelta_cur < 0)
                pcache_new_chunk(c);
        }
        vk_say("[VKR] pipeline cache %s whole: %lu bytes in %.0f ms\n", ok ? "written" : "NOT written",
                (unsigned long)n, vkr_now_ms() - t0);
    }
    for (i = 0; i < PCACHE_DMAX; i++) {
        struct PcacheChunk *k = &c->pdelta[i];
        unsigned made = k->h ? __atomic_load_n(&k->made, __ATOMIC_RELAXED) : 0;
        double t1 = vkr_now_ms();
        size_t n = 0;
        void *data;
        int ok = 0;
        if (!k->h || made == k->saved)
            continue;
        if (vkGetPipelineCacheData(c->dev, k->h, &n, NULL) == VK_SUCCESS && n && (data = malloc(n))) {
            if (vkGetPipelineCacheData(c->dev, k->h, &n, data) == VK_SUCCESS) {
                pcache_chunk_path(cp, sizeof cp, i);
                ok = pcache_write(cp, data, n);
            }
            free(data);
        }
        if (ok) {
            k->saved = made;
            pcache_write_id();
        }
        vk_say("[VKR] pipeline cache: %u new pipelines %s in chunk %02d, %lu bytes in %.0f ms\n",
                made, ok ? "saved" : "NOT saved", i, (unsigned long)n, vkr_now_ms() - t1);
        if (ok && i == c->pdelta_cur && n >= pcache_chunk_bytes())
            pcache_new_chunk(c);        /* this one is on the card: the next pipelines start another */
    }
    pthread_mutex_unlock(&s_pcache_lock);
#if defined(__SWITCH__)
    if (prio0 >= 0)
        svcSetThreadPriority(0xFFFF8000u, (uint32_t)prio0);
#endif
}

/* h2nx: for the shader cache tool (vkr_make_cache.c), after the warm-up: what
 * this run built (in the chunk caches) merged into the cache, and the cache
 * written whole with its .id, the file a console would have after its own
 * first start. 1 if written. */
int vkr_pcache_write_whole(VkrContext *c)
{
    FILE *f;
    long n = 0;
    int i;
    if (!c->pcache || !s_pcache_path[0])
        return 0;
    for (i = 0; i < PCACHE_DMAX; i++)
        if (c->pdelta[i].h && vkMergePipelineCaches(c->dev, c->pcache, 1, &c->pdelta[i].h) != VK_SUCCESS)
            return 0;
    remove(s_pcache_path);
    c->pcache_compact = 1;
    pcache_save(c, 1);
    if ((f = fopen(s_pcache_path, "rb"))) {
        if (fseek(f, 0, SEEK_END) == 0)
            n = ftell(f);
        fclose(f);
    }
    return n > 0;
}

static VkrContext *s_pcache_ctx;
static void pcache_at_exit(void)
{
    if (s_pcache_ctx)
        pcache_save(s_pcache_ctx, 1);
}

#if defined(__SWITCH__)
/* h2nx: the system closing the program (HOME, then close) ends it with
 * svcExitProcess, no atexit (fb_present_nx.c): what is not saved yet is
 * saved here first. */
void xbox_nx_before_close(void)
{
    pcache_at_exit();
}
#endif

/* A graphics pipeline through the pipeline cache: from what earlier runs
 * saved (pcache, only looked in), else -- unless cache_only, which then
 * answers VK_PIPELINE_COMPILE_REQUIRED -- compiled into the current chunk.
 * With no chunk (no cache file), straight into pcache as before. */
static VkResult pipe_create(VkrContext *c, const VkGraphicsPipelineCreateInfo *pi0, int cache_only, VkPipeline *pipe)
{
    VkGraphicsPipelineCreateInfo pi = *pi0;
    int d = __atomic_load_n(&c->pdelta_cur, __ATOMIC_ACQUIRE);
    VkPipelineCache k = d >= 0 ? c->pdelta[d].h : VK_NULL_HANDLE;
    VkResult vr;
    *pipe = VK_NULL_HANDLE;
    if (!k) {
        if (cache_only)
            pi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        vr = vkCreateGraphicsPipelines(c->dev, c->pcache, 1, &pi, NULL, pipe);
        return vr == VK_SUCCESS && !*pipe ? VK_PIPELINE_COMPILE_REQUIRED : vr;
    }
    pi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    vr = vkCreateGraphicsPipelines(c->dev, c->pcache, 1, &pi, NULL, pipe);
    if (vr == VK_SUCCESS && *pipe)
        return VK_SUCCESS;
    *pipe = VK_NULL_HANDLE;
    {   /* built this run (the warm-up thread, pcache_warm): in a chunk */
        int i;
        for (i = 0; i < PCACHE_DMAX; i++) {
            VkPipelineCache h = c->pdelta[i].h;
            if (!h || !__atomic_load_n(&c->pdelta[i].made, __ATOMIC_RELAXED))
                continue;
            vr = vkCreateGraphicsPipelines(c->dev, h, 1, &pi, NULL, pipe);
            if (vr == VK_SUCCESS && *pipe)
                return VK_SUCCESS;
            *pipe = VK_NULL_HANDLE;
        }
    }
    if (cache_only)
        return VK_PIPELINE_COMPILE_REQUIRED;
    pi.flags = pi0->flags;
    vr = vkCreateGraphicsPipelines(c->dev, k, 1, &pi, NULL, pipe);
    if (vr == VK_SUCCESS)
        __atomic_add_fetch(&c->pdelta[d].made, 1, __ATOMIC_RELAXED);
    return vr;
}


static VkImageAspectFlags ds_aspect(const VkrContext *c)
{
    return VK_IMAGE_ASPECT_DEPTH_BIT | (c->has_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}

static void use_frame(VkrContext *c, int i)
{
    if (c->fr[i].vc_full && (c->fr[i].vc || c->fr[i].vi)) {     /* nothing recorded into the slot yet */
        if (c->fr[i].vc)
            memset(c->fr[i].vc, 0, VKR_VC_ENTRIES * sizeof *c->fr[i].vc);
        if (c->fr[i].vi)
            memset(c->fr[i].vi, 0, VKR_VI_ENTRIES * sizeof *c->fr[i].vi);
        c->fr[i].vc_next = 0;
        c->fr[i].vc_full = 0;
    }
    c->cur = i;
    c->cmd = c->fr[i].cmd;
    c->fence = c->fr[i].fence;
    c->buf = c->fr[i].buf;
    c->buf_map = c->fr[i].buf_map;
}

/* Until no frame is in flight or waiting to be read. */
static void wait_all_free(VkrContext *c)
{
    int i;
    pthread_mutex_lock(&c->lock);
    for (i = 0; i < VKR_FRAMES; i++)
        while (c->fr[i].busy)
            pthread_cond_wait(&c->freed, &c->lock);
    pthread_mutex_unlock(&c->lock);
}

/* A Vulkan call that failed: ERROR, CRITICAL when the device is lost (the
 * driver reset or crashed; nothing renders after it). Once per call site
 * and result. */
/* XboxNX v0.20.18: s_dev_lost, that the next flip asks for (vkr_lost); and not
 * the same call every draw. */
static volatile int s_dev_lost;
static void vk_failed(const char *call, VkResult r, const char *file, int line)
{
    static unsigned seen[128];
    unsigned k = ((unsigned)line * 31u + (unsigned)-(int)r) & 127, n = __atomic_fetch_add(&seen[k], 1, __ATOMIC_RELAXED);
    if (r == VK_ERROR_DEVICE_LOST)
        s_dev_lost = 1;
    if (n >= 4 && n % 5000)
        return;
    if (strrchr(file, '/'))
        file = strrchr(file, '/') + 1;
    log_msg(r == VK_ERROR_DEVICE_LOST ? LOG_CRITICAL : LOG_ERROR, "VKR", "%s failed: %d%s (%s:%d)", call,
            (int)r, r == VK_ERROR_DEVICE_LOST ? ", device lost (GPU driver reset or crashed)"
                    : r == VK_ERROR_OUT_OF_DEVICE_MEMORY ? ", out of GPU memory"
                    : r == VK_ERROR_OUT_OF_HOST_MEMORY ? ", out of memory" : "", file, line);
}

/* "upload buffer full": what filled this frame's staging, once a frame */
static void up_full(VkrContext *c, uint32_t want)
{
    if (c->up_full_said)
        return;
    c->up_full_said = 1;
    log_msg(LOG_ERROR, "VKR", "upload buffer full: %u KB game textures, %u KB HD textures, %u KB draws this "
            "frame; a request of %u KB did not fit", c->up_tex >> 10, c->up_hd >> 10, c->up_draw >> 10,
            want >> 10);
}

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    vk_failed(#x, r_, __FILE__, __LINE__); \
    return 0; } } while (0)

/* the same for the per-frame calls: the first failure, then every 600th */
#define CK_FRAME(x, fail) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    static unsigned n_; if (n_++ % 600 == 0) vk_failed(#x, r_, __FILE__, __LINE__); \
    fail; } } while (0)

/* vkWaitForFences without end, in 2 s steps that say so in the log: a GPU
 * that stops completing work (a hung shader, a fault the driver does not
 * report as device lost) otherwise leaves the flip thread and the executor
 * waiting silently while the game spins on the NV2A going idle -- the second
 * console run's freeze in the tutorial. */
VkrPerf g_vkr_perf;                         /* XboxNX, see vkr.h */
static uint64_t perf_ns(void) { return (uint64_t)(vkr_now_ms() * 1e6); }
static VkResult perf_submit(VkQueue q, const VkSubmitInfo *si, VkFence f)
{
    uint64_t t0 = perf_ns();
    VkResult r = vkQueueSubmit(q, 1, si, f);
    g_vkr_perf.submit_ns += perf_ns() - t0;
    return r;
}

static VkResult wait_fence_logged(VkrContext *c, VkFence f, const char *what, int slot)
{
    unsigned waited = 0;
    uint64_t t0 = perf_ns();
    for (;;) {
        VkResult r = vkWaitForFences(c->dev, 1, &f, VK_TRUE, 2000000000ull);
        if (r != VK_TIMEOUT) {
            g_vkr_perf.wait_ns += perf_ns() - t0;
            if (waited)
                vk_say("[VKR] GPU: %s (slot %d) done after %u s\n", what, slot, waited);
            return r;
        }
        waited += 2;
        if (waited <= 10 || waited % 30 == 0)
            vk_say_error("[VKR] GPU: %s (slot %d) not done after %u s -- the GPU has stopped completing work\n",
                    what, slot, waited);
    }
}

static int find_mem(VkrContext *c, uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < c->mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (c->mem.memoryTypes[i].propertyFlags & want) == want)
            return (int)i;
    return -1;
}

/* readback: the CPU reads it back. Host-visible coherent memory is write-
 * combined (or the GPU's own BAR) on discrete GPUs -- fine for uploads, but
 * reading 1.2 MB of it took ~10 ms per flip (240 ms/s in a race). A readback
 * buffer takes HOST_CACHED memory, coherent if there is such a type, else
 * non-coherent (*noncoherent = 1: invalidate before reading). */
static int make_buffer_ex(VkrContext *c, VkDeviceSize size, VkBufferUsageFlags usage,
                          VkBuffer *b, VkDeviceMemory *m, void **map, int readback,
                          int *noncoherent);

static int make_buffer(VkrContext *c, VkDeviceSize size, VkBufferUsageFlags usage,
                       VkBuffer *b, VkDeviceMemory *m, void **map)
{
    return make_buffer_ex(c, size, usage, b, m, map, 0, NULL);
}

static int make_buffer_ex(VkrContext *c, VkDeviceSize size, VkBufferUsageFlags usage,
                          VkBuffer *b, VkDeviceMemory *m, void **map, int readback,
                          int *noncoherent)
{
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    int t;
    bi.size = size; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CK(vkCreateBuffer(c->dev, &bi, NULL, b));
    vkGetBufferMemoryRequirements(c->dev, *b, &mr);
    t = -1;
    if (noncoherent) *noncoherent = 0;
    if (readback) {
        t = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                           | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (t < 0) {
            t = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                               | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            if (t >= 0 && noncoherent) *noncoherent = 1;
        }
    }
    if (t < 0)
        t = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t < 0) { vk_say("[VKR] no host-visible memory\n"); return 0; }
    ai.allocationSize = mr.size; ai.memoryTypeIndex = (uint32_t)t;
    CK(vkAllocateMemory(c->dev, &ai, NULL, m));
    CK(vkBindBufferMemory(c->dev, *b, *m, 0));
    CK(vkMapMemory(c->dev, *m, 0, VK_WHOLE_SIZE, 0, map));
    return 1;
}

static int make_image_l(VkrContext *c, VkFormat fmt, VkImageUsageFlags usage,
                         VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem,
                         VkImageView *view, uint32_t width, uint32_t height, uint32_t levels,
                         VkSampleCountFlagBits samples, uint32_t layers)
{
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    int t;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt;
    ii.extent.width = width; ii.extent.height = height; ii.extent.depth = 1;
    ii.flags = layers == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ii.mipLevels = levels; ii.arrayLayers = layers; ii.samples = samples;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CK(vkCreateImage(c->dev, &ii, NULL, img));
    vkGetImageMemoryRequirements(c->dev, *img, &mr);
    t = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0) return 0;
    ai.allocationSize = mr.size; ai.memoryTypeIndex = (uint32_t)t;
    CK(vkAllocateMemory(c->dev, &ai, NULL, mem));
    CK(vkBindImageMemory(c->dev, *img, *mem, 0));
    vi.image = *img; vi.viewType = layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = levels; vi.subresourceRange.layerCount = layers;
    CK(vkCreateImageView(c->dev, &vi, NULL, view));
    return 1;
}

static int make_image_ms(VkrContext *c, VkFormat fmt, VkImageUsageFlags usage,
                         VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem,
                         VkImageView *view, uint32_t width, uint32_t height, uint32_t levels,
                         VkSampleCountFlagBits samples)
{
    return make_image_l(c, fmt, usage, aspect, img, mem, view, width, height, levels, samples, 1);
}

static int make_image_ex(VkrContext *c, VkFormat fmt, VkImageUsageFlags usage,
                         VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem,
                         VkImageView *view, uint32_t width, uint32_t height, uint32_t levels)
{
    return make_image_ms(c, fmt, usage, aspect, img, mem, view, width, height, levels,
                         VK_SAMPLE_COUNT_1_BIT);
}

static int make_image(VkrContext *c, VkFormat fmt, VkImageUsageFlags usage,
                      VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem,
                      VkImageView *view, uint32_t width, uint32_t height)
{
    return make_image_ex(c, fmt, usage, aspect, img, mem, view, width, height, 1);
}

/* Colour mip levels [base, base + n) of img. */
static void barrier_mips_layers(VkrContext *c, VkImage img, uint32_t base, uint32_t n, uint32_t layers,
                                VkImageLayout from, VkImageLayout to,
                                VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                                VkPipelineStageFlags2 ds, VkAccessFlags2 da);

static void barrier_mips(VkrContext *c, VkImage img, uint32_t base, uint32_t n,
                         VkImageLayout from, VkImageLayout to,
                         VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                         VkPipelineStageFlags2 ds, VkAccessFlags2 da)
{
    barrier_mips_layers(c, img, base, n, 1, from, to, ss, sa, ds, da);
}

static void barrier_mips_layers(VkrContext *c, VkImage img, uint32_t base, uint32_t n, uint32_t layers,
                                VkImageLayout from, VkImageLayout to,
                                VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                                VkPipelineStageFlags2 ds, VkAccessFlags2 da)
{
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    b.srcStageMask = ss; b.srcAccessMask = sa; b.dstStageMask = ds; b.dstAccessMask = da;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = base;
    b.subresourceRange.levelCount = n; b.subresourceRange.layerCount = layers;
    d.imageMemoryBarrierCount = 1; d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(c->cmd, &d);
}

static void barrier(VkrContext *c, VkImage img, VkImageAspectFlags aspect,
                    VkImageLayout from, VkImageLayout to,
                    VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                    VkPipelineStageFlags2 ds, VkAccessFlags2 da)
{
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    g_vkr_perf.barriers++;
    b.srcStageMask = ss; b.srcAccessMask = sa; b.dstStageMask = ds; b.dstAccessMask = da;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    d.imageMemoryBarrierCount = 1; d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(c->cmd, &d);
}

/* h2nx: the wait at a target's change of use, drawn into <-> sampled. By
 * the specification the stage that reads (FRAGMENT_SHADER) is enough. Mesa's
 * NVK, the Switch's driver, makes a barrier wait for the GPU only when its
 * source stages are ALL_COMMANDS (nvk_barrier_flushes_waits, read in a mirror
 * of Mesa's main branch, not in the SDK's own 26.2.4): one that says "after
 * these reads" waits for nothing. Halo 2 draws each character's shadow into
 * the same 128x128 target, right after the floor was drawn with the last
 * one's: the next clear can land while the floor's pixels still read it, and
 * the shadow drops out by rows of raster tiles. That is the theory for what
 * was seen on the Switch (2026-12-10: "flickering with lines", then in and
 * out with the view); RADV shows nothing with the wait left out, so only the
 * console can tell. RECOMP_VKR_TARGET_WAIT=0: as before. */
static VkPipelineStageFlags2 target_wait(VkPipelineStageFlags2 stage)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_VKR_TARGET_WAIT");
        on = !(e && e[0] == '0');
        vk_say("[VKR] full waits between drawing into a target and sampling it %s (RECOMP_VKR_TARGET_WAIT)\n",
                on ? "on" : "off");
    }
    return on ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : stage;
}

static VkShaderModule shader(VkrContext *c, const unsigned char *code, size_t n)
{
    VkShaderModuleCreateInfo si = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    VkShaderModule m = VK_NULL_HANDLE;
    si.codeSize = n; si.pCode = (const uint32_t *)code;
    if (vkCreateShaderModule(c->dev, &si, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

static VkBlendFactor blend_factor(uint32_t f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}

/* Rider tags: the alpha the game blends with is the second source's */
static VkBlendFactor src1_factor(VkBlendFactor f)
{
    return f == VK_BLEND_FACTOR_SRC_ALPHA ? VK_BLEND_FACTOR_SRC1_ALPHA
         : f == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA
         : f;
}

static VkBlendOp blend_op(uint32_t e)
{
    switch (e) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

static int make_layout(VkrContext *c)
{
    VkDescriptorSetLayoutBinding b[4] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        /* the upload buffer, for the GPU vertex program (xbox_vsh.vert) */
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
        /* h2nx: the stages' cube maps (xbox.frag texc), beside their 2D ones */
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    /* vertex 0-79 (xbox_vsh.vert: 64-79 the depth clip), fragment 80-99 (xbox.frag) */
    VkPushConstantRange pcr[2] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 80},
                                  {VK_SHADER_STAGE_FRAGMENT_BIT, 80, 20}};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};

    c->vs = shader(c, xbox_vert_spv, xbox_vert_spv_len);
    {
        /* RECOMP_VKR_SPEC=0: one fragment pipeline per blend state that
         * interprets the combiners (spec_words) */
        const char *e = getenv("RECOMP_VKR_SPEC");
        c->spec = !(e && *e == '0');
        /* RECOMP_VKR_SPEC_SYNC=1: compile them on the spot (the draw waits) */
        c->spec_sync = getenv("RECOMP_VKR_SPEC_SYNC") != NULL;
    }
    c->fs = shader(c, xbox_frag_spv, xbox_frag_spv_len);
    c->fs_wdepth = shader(c, xbox_frag_wdepth_spv, xbox_frag_wdepth_spv_len);
    c->vs_vsh = shader(c, xbox_vsh_vert_spv, xbox_vsh_vert_spv_len);
    c->vs_vsh_open = shader(c, xbox_vsh_open_spv, xbox_vsh_open_spv_len);
    c->fs_sbump[0] = shader(c, xbox_frag_sbump_spv, xbox_frag_sbump_spv_len);
    c->fs_sbump[1] = shader(c, xbox_frag_wdepth_sbump_spv, xbox_frag_wdepth_sbump_spv_len);
    c->fs_vol[0] = shader(c, xbox_frag_vol_spv, xbox_frag_vol_spv_len);
    c->fs_vol[1] = shader(c, xbox_frag_vol_sbump_spv, xbox_frag_vol_sbump_spv_len);
    c->fs_vol[2] = shader(c, xbox_frag_eye_spv, xbox_frag_eye_spv_len);
    if (!c->fs_vol[0] || !c->fs_vol[1] || !c->fs_vol[2] || !c->vs || !c->fs || !c->fs_wdepth || !c->vs_vsh || !c->vs_vsh_open || !c->fs_sbump[0] || !c->fs_sbump[1]) { vk_say("[VKR] shader module failed\n"); return 0; }
    if (c->dual_src) {
        c->fs_tags[0] = shader(c, xbox_frag_tags_spv, xbox_frag_tags_spv_len);
        c->fs_tags[1] = shader(c, xbox_frag_wdepth_tags_spv, xbox_frag_wdepth_tags_spv_len);
        if (!c->fs_tags[0] || !c->fs_tags[1]) c->dual_src = 0;
    }
    {   /* h2nx: the pixel shaders of the pipelines known in advance, specialized
         * at build time (tools/gen_spec_frag.py). The driver compiles these many
         * times faster than the large shader with specialization: a first start
         * on the Switch took 15 to 25 minutes without them.
         * H2NX_SPEC_PREBUILT=0: not used. */
        const char *e = getenv("H2NX_SPEC_PREBUILT");
        volatile uint32_t nspec = SPEC_FRAG_N;   /* volatile: no constant-operand warning */
        uint32_t i, n = 0;
        if (c->spec && nspec && !(e && e[0] == '0') &&
            (c->fs_spec = calloc(nspec, sizeof *c->fs_spec))) {
            for (i = 0; i < nspec; i++) {
                c->fs_spec[i] = shader(c, (const unsigned char *)(k_spec_frag_code + k_spec_frag[i].off),
                                       k_spec_frag[i].len * 4u);
                n += c->fs_spec[i] != VK_NULL_HANDLE;
            }
        }
        vk_say("[VKR] pixel shaders specialized at build time: %u of %u%s\n", n,
                (unsigned)SPEC_FRAG_N, e && e[0] == '0' ? " (off: H2NX_SPEC_PREBUILT=0)" : "");
    }
    di.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
    di.bindingCount = 4; di.pBindings = b;
    CK(vkCreateDescriptorSetLayout(c->dev, &di, NULL, &c->dsl));
    li.setLayoutCount = 1; li.pSetLayouts = &c->dsl;
    li.pushConstantRangeCount = 2; li.pPushConstantRanges = pcr;
    CK(vkCreatePipelineLayout(c->dev, &li, NULL, &c->layout));
    return 1;
}

/* RECOMP_CRT=1 [RECOMP_CRT_PARAMS=name=value,...]: the CRT post-pass. */
static const char *const crt_names[10] = {
    "curv", "scan", "mask", "vig", "ab", "glow", "bright", "mpitch", "flicker", "noise"};

static void crt_config(VkrContext *c)
{
    static const float def[10] = {0.18f, 0.6f, 0.35f, 0.35f, 0.8f, 0.4f, 1.1f, 0.0f, 0.0f, 0.25f};
    const char *e = getenv("RECOMP_CRT");
    char buf[512], *tok, *save = NULL;
    int i;
    c->crt = e && *e && *e != '0';
    memcpy(c->crt_p, def, sizeof def);
    e = getenv("RECOMP_CRT_PARAMS");
    if (!c->crt || !e)
        return;
    snprintf(buf, sizeof buf, "%s", e);
    for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        for (i = 0; i < 10; i++)
            if (!strcmp(tok, crt_names[i]))
                c->crt_p[i] = (float)atof(eq + 1);
    }
}

static int make_crt(VkrContext *c)
{
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                      VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 72};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkPipelineShaderStageCreateInfo stg[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, 0, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "main", 0},
    };
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};

    c->crt_vs = shader(c, crt_vert_spv, crt_vert_spv_len);
    c->crt_fs = shader(c, crt_frag_spv, crt_frag_spv_len);
    if (!c->crt_vs || !c->crt_fs) { vk_say("[VKR] CRT shader module failed\n"); return 0; }
    di.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
    di.bindingCount = 1; di.pBindings = &b;
    CK(vkCreateDescriptorSetLayout(c->dev, &di, NULL, &c->crt_dsl));
    li.setLayoutCount = 1; li.pSetLayouts = &c->crt_dsl;
    li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pcr;
    CK(vkCreatePipelineLayout(c->dev, &li, NULL, &c->crt_layout));
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    CK(vkCreateSampler(c->dev, &si, NULL, &c->crt_samp));

    stg[0].module = c->crt_vs; stg[1].module = c->crt_fs;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    cba.colorWriteMask = 0xF;
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &cf;
    pi.pNext = &ri; pi.stageCount = 2; pi.pStages = stg;
    pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
    pi.pRasterizationState = &rs; pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = c->crt_layout;
    CK(pipe_create(c, &pi, 0, &c->crt_pipe));
    vk_say("[VKR] CRT on: curv %.2f scan %.2f mask %.2f vig %.2f ab %.2f glow %.2f "
            "bright %.2f mpitch %.1f (0 = auto) flicker %.3f noise %.2f\n",
            c->crt_p[0], c->crt_p[1], c->crt_p[2], c->crt_p[3], c->crt_p[4],
            c->crt_p[5], c->crt_p[6], c->crt_p[7], c->crt_p[8], c->crt_p[9]);
    return 1;
}

/* The scene pass's knobs: RECOMP_MBLUR=<strength, 1 = the full
 * frame-to-frame motion, 0 = off>; RECOMP_SCENE_PARAMS=name=value,...: near
 * (motion blur starts, world units, 0) mindist (nearer = HUD models, 120)
 * edge (extra blur towards the screen edges: x (1 + edge) in the corners, 1)
 * cap (longest blur, pixels at 1080 lines, 160) speed (radial speed blur at
 * full speed: this fraction of the distance from the focus of expansion,
 * 0.05) s0 s1 (camera speed where it starts / is full, world units per
 * frame: 15 / 45, ~30 / ~100 km/h at 60 Hz) reach (the speed blur is full up
 * to this distance and falls off as reach / distance beyond it, to 15% on
 * the backdrop: 2500). World units are SSX 3's (cm). */
static void scene_config(VkrContext *c)
{
    static const char *const names[8] = {"near", "mindist", "edge", "cap", "speed", "s0", "s1", "reach"};
    const char *e = getenv("RECOMP_MBLUR");
    char buf[512], *tok, *save = NULL;
    int i;
    c->sc_p[0] = e && *e ? (float)atof(e) : 0.0f;
    c->sc_p[1] = 0.0f; c->sc_p[2] = 120.0f; c->sc_p[3] = 1.0f; c->sc_p[4] = 160.0f;
    c->sc_p[5] = 0.05f; c->sc_p[6] = 15.0f; c->sc_p[7] = 45.0f; c->sc_p[8] = 2500.0f;
    e = getenv("RECOMP_SCENE_PARAMS");
    if (e) {
        snprintf(buf, sizeof buf, "%s", e);
        for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            char *eq = strchr(tok, '=');
            if (!eq) continue;
            *eq = 0;
            for (i = 0; i < 8; i++)
                if (!strcmp(tok, names[i]))
                    c->sc_p[1 + i] = (float)atof(eq + 1);
        }
    }
    c->scene = c->sc_p[0] > 0.0f;
}

/* scene.frag as a fullscreen triangle (crt.vert) into the colour target. */
static int make_scene(VkrContext *c)
{
    VkDescriptorSetLayoutBinding b[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkPipelineShaderStageCreateInfo stg[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, 0, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "main", 0},
    };
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkShaderModule vs = shader(c, crt_vert_spv, crt_vert_spv_len);

    c->sc_fs = c->samples != VK_SAMPLE_COUNT_1_BIT
              ? shader(c, scene_frag_ms_spv, scene_frag_ms_spv_len)   /* MSAA depth */
              : shader(c, scene_frag_spv, scene_frag_spv_len);
    if (!vs || !c->sc_fs) { vk_say("[VKR] scene shader modules failed\n"); return 0; }
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    CK(vkCreateSampler(c->dev, &si, NULL, &c->sc_near));
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    CK(vkCreateSampler(c->dev, &si, NULL, &c->sc_lin));
    di.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
    di.bindingCount = 3; di.pBindings = b;
    CK(vkCreateDescriptorSetLayout(c->dev, &di, NULL, &c->sc_dsl));
    li.setLayoutCount = 1; li.pSetLayouts = &c->sc_dsl;
    CK(vkCreatePipelineLayout(c->dev, &li, NULL, &c->sc_layout));
    stg[0].module = vs; stg[1].module = c->sc_fs;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = c->samples;   /* draws into the (MSAA) colour target */
    cba.colorWriteMask = 0xF;
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &cf;
    pi.pNext = &ri; pi.stageCount = 2; pi.pStages = stg;
    pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
    pi.pRasterizationState = &rs; pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = c->sc_layout;
    CK(pipe_create(c, &pi, 0, &c->sc_pipe));
    vkDestroyShaderModule(c->dev, vs, NULL);
    vk_say("[VKR] scene pass on: mblur %.2f (near %.0f, mindist %.0f, edge %.2f, cap %.0f,"
            " speed %.3f from %.0f to %.0f, reach %.0f)\n", c->sc_p[0], c->sc_p[1], c->sc_p[2], c->sc_p[3],
            c->sc_p[4], c->sc_p[5], c->sc_p[6], c->sc_p[7], c->sc_p[8]);
    return 1;
}

void vkr_scene_set(VkrContext *c, const VkrScene *s)
{
    c->cam = *s;
    c->cam_valid = 1;
}

/* The fragment shader's specialization constants (xbox.frag SPEC, S0..S37):
 * the combiner words that shape the program, so the compiler folds the
 * interpreter away. Words the shader does not read for this state are 0, so
 * they do not make extra pipelines. All 0 = the interpreter (RECOMP_VKR_SPEC=0). */
static void spec_words(const VkrContext *c, const VkrDrawState *st, uint32_t *w)
{
    const VkrUniforms *u = &st->u;
    uint32_t n = u->control & 255u, s;
    memset(w, 0, VKR_SPEC_WORDS * sizeof *w);
    if (!c->spec)
        return;
    w[0] = 1;
    w[38] = st->alpha_func | (st->u.alpha_kill & 15u) << 16;   /* h2nx: + the alpha-kill stages */
    if (!u->rc_seen) {
        w[36] = u->stage_program & 31u;
        return;
    }
    if (n > 8) n = 8;
    for (s = 0; s < n; s++) {
        w[1 + s] = u->color_icw[s];  w[9 + s] = u->alpha_icw[s];
        w[17 + s] = u->color_ocw[s]; w[25 + s] = u->alpha_ocw[s];
    }
    w[33] = u->final0; w[34] = u->final1;
    w[35] = u->control; w[36] = u->stage_program; w[37] = u->rc_seen;
}

#define KEY_VOL (1u << 20)              /* XboxNX: key[7]: the VOL shader */
#define KEY_EYE (1u << 21)              /* and the EYE one */
/* XboxNX v0.20.76: key[8]: no fragment shader at all. A draw that writes no colour and
 * cannot drop a pixel: the shadow volumes (Doom 3: hundreds a frame, one over another,
 * the whole screen), the depth passes. It ran the game's combiners on every pixel for
 * nothing; and nothing to compile but the vertices. */
#define SPEC_NADA 2u
static int sin_color(const VkrContext *c, const VkrDrawState *st, const uint32_t *key)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XBOXNX_SIN_COLOR"); /* tests: 0: as before */
        on = !(e && *e == '0');
    }
    /* nothing written: no mask, or added zero times (RenderWare's shadow volumes) */
    const int nada = !st->write_mask || (st->blend_enable && !st->blend_src && st->blend_dst == 1 && st->blend_eq == 0x8006);
    return on && nada && (!st->alpha_func || st->alpha_func == 0x207u) && !(st->u.alpha_kill & 15u)
           && !st->clip2d && !(key[7] & (1u | 16u)) && !c->squeeze_all && (c->squeeze2d == 1.0f || c->squeeze2d == 0.0f);
}
static uint32_t pipe_hash(const uint32_t *key)
{
    uint32_t h = 2166136261u, i;
    for (i = 0; i < 8 + VKR_SPEC_WORDS; i++)
        h = (h ^ key[i]) * 16777619u;
    return h;
}

/* The pipeline for a key (get_pipeline). */
/* cache_only: only if the pipeline cache already has it (no compile); NULL
 * without a word otherwise. */
static VkPipeline create_pipeline_ex(VkrContext *c, const uint32_t *key, int cache_only)
{
    VkSpecializationMapEntry sme[VKR_SPEC_WORDS];
    VkSpecializationInfo spi;
    VkPipelineShaderStageCreateInfo stg[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, 0, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "main", 0},
    };
    VkVertexInputBindingDescription bind = {0, sizeof(VkrVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription at[8];
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                            VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,   /* h2nx */
                            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
                            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                            VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                            VK_DYNAMIC_STATE_DEPTH_BIAS};   /* last: only with key[7] & 4 */
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkPipeline pipe;
    int blend = (int)key[0], gpu_vsh = (int)key[5], w_buffer = (int)(key[7] & 1u), i;
    uint32_t topology = key[6], write_mask = key[4];

    stg[0].module = gpu_vsh ? c->vs_vsh : c->vs; stg[1].module = w_buffer ? c->fs_wdepth : c->fs;
    if (gpu_vsh >= 2)                   /* a compiled program (get_pipeline) */
        stg[0].module = c->vs_prog[gpu_vsh - 2];
    if ((key[7] & 128u) && gpu_vsh)     /* h2nx: no near plane (get_pipeline) */
        stg[0].module = gpu_vsh >= 2 ? c->vs_prog[gpu_vsh - 2] : c->vs_vsh_open;
    if (key[7] & 64u)                   /* h2nx: a signed bump texture (get_pipeline) */
        stg[1].module = c->fs_sbump[w_buffer];
    if (key[7] & KEY_VOL)               /* XboxNX */
        stg[1].module = c->fs_vol[(key[7] & 64u) != 0];
    if (key[7] & KEY_EYE)
        stg[1].module = c->fs_vol[2];
    if (key[7] & 16u)
        stg[1].module = c->fs_tags[w_buffer];
    for (i = 0; i < VKR_SPEC_WORDS; i++) {
        sme[i].constantID = (uint32_t)i;
        sme[i].offset = (uint32_t)(i * 4);
        sme[i].size = 4;
    }
    spi.mapEntryCount = VKR_SPEC_WORDS; spi.pMapEntries = sme;
    spi.dataSize = VKR_SPEC_WORDS * sizeof key[0]; spi.pData = key + 8;
    stg[1].pSpecializationInfo = &spi;
    if (key[8] == SPEC_NADA) stg[1].pSpecializationInfo = NULL;
    if (c->fs_spec && key[8] == 1u && !(key[7] & (KEY_VOL | KEY_EYE))) {   /* h2nx: specialized at build time (gen_spec_frag.py) */
        uint32_t m = (key[7] & 16u) ? 4u + (uint32_t)w_buffer : (key[7] & 64u) ? 2u + (uint32_t)w_buffer
                                                                               : (uint32_t)w_buffer;
        for (i = 0; i < (int)SPEC_FRAG_N; i++)
            if (k_spec_frag[i].module == m && c->fs_spec[i] &&
                !memcmp(k_spec_frag[i].spec, key + 8, VKR_SPEC_WORDS * sizeof key[0])) {
                stg[1].module = c->fs_spec[i];
                stg[1].pSpecializationInfo = NULL;
                break;
            }
    }
    for (i = 0; i < 8; i++) {
        at[i].location = (uint32_t)i; at[i].binding = 0;
        at[i].format = VK_FORMAT_R32G32B32A32_SFLOAT;
        at[i].offset = (uint32_t)i * 16;
    }
    if (!gpu_vsh) {             /* the GPU program pulls its inputs from binding 5 */
        vin.vertexBindingDescriptionCount = 1; vin.pVertexBindingDescriptions = &bind;
        vin.vertexAttributeDescriptionCount = 8; vin.pVertexAttributeDescriptions = at;
    }
    ia.topology = topology == VKR_TOPO_LINES  ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                : topology == VKR_TOPO_POINTS ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
    rs.depthClampEnable = c->depth_clamp ? VK_TRUE : VK_FALSE;   /* h2nx: NV2A depth clamp */
    rs.depthBiasEnable = (key[7] & 4u) ? VK_TRUE : VK_FALSE;     /* h2nx: polygon offset */
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = c->wide_lines ? (c->scale < c->max_line ? c->scale : c->max_line) : 1.0f;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(key[7] >> 8 & 255u ? key[7] >> 8 & 255u : 1);  /* MSAA (get_pipeline) */
    ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    cba.colorWriteMask = write_mask & 0xF;
    if (key[7] & 16u) {
        /* rider tags: colour blends with the real alpha (second source),
         * alpha takes the tag; a draw that writes no colour leaves both alone */
        cba.blendEnable = VK_TRUE;
        if (blend) {
            cba.srcColorBlendFactor = src1_factor(blend_factor(key[1]));
            cba.dstColorBlendFactor = src1_factor(blend_factor(key[2]));
            cba.colorBlendOp = blend_op(key[3]);
        } else {
            cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            cba.colorBlendOp = VK_BLEND_OP_ADD;
        }
        cba.srcAlphaBlendFactor = (key[7] & 32u) ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
        cba.dstAlphaBlendFactor = (key[7] & 32u) ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
        if (cba.colorWriteMask & 7u)
            cba.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    } else if (blend) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = blend_factor(key[1]);
        cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = blend_factor(key[2]);
        cba.colorBlendOp = cba.alphaBlendOp = blend_op(key[3]);
    }
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    /* without depth bias the list (and so the cached pipelines) is what it was */
    dy.dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]) - ((key[7] & 4u) ? 0u : 1u);
    dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &cf;
    ri.depthAttachmentFormat = c->depth_fmt;
    if (c->has_stencil)
        ri.stencilAttachmentFormat = c->depth_fmt;
    pi.pNext = &ri; pi.stageCount = key[8] == SPEC_NADA ? 1 : 2; pi.pStages = stg;
    pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
    pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = c->layout;
    {
        double t0 = vkr_now_ms();
        VkResult vr = pipe_create(c, &pi, cache_only, &pipe);
        if (cache_only) {
            if (vr != VK_SUCCESS || !pipe)
                return VK_NULL_HANDLE;
            c->pipe_cache_hits++;
            return pipe;
        }
        if (vr != VK_SUCCESS) {
            vk_say_error("[VKR] pipeline creation failed (%d)\n", (int)vr);
            return VK_NULL_HANDLE;
        }
#if defined(__SWITCH__)
        /* XboxNX: hundreds in the warm-up: they would push everything else out of vulkan.txt */
        static unsigned npipe_said;
        if (!t_warm && __atomic_fetch_add(&npipe_said, 1, __ATOMIC_RELAXED) < 40)
#endif
        vk_say("[VKR] pipeline: %.1f ms (blend %u %u/%u eq %u mask %X vsh %u topo %u wdepth %u"
                " rc %u stages %u)%s\n", vkr_now_ms() - t0,
                key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
                key[8], key[8 + 35] & 255u,
                t_warm ? " warm-up" : mf_listed(key) ? " listed" : "");
    }
    return pipe;
}

static VkPipeline create_pipeline(VkrContext *c, const uint32_t *key)
{
    return create_pipeline_ex(c, key, 0);
}

static void warm_start(VkrContext *c);
/* h2nx: a first start (no cache from an earlier run) with a list to build: 1 while the warm-up runs, with
 * how far it is, for a screen to wait behind (nx_vk_backend.c first_start_screen); 0 otherwise. */
int vkr_warm_progress(VkrContext *c, uint32_t *done, uint32_t *total)
{
    if (!c->warm_cold)
        return 0;
    if (!c->warm_started)
        warm_start(c);
    if (__atomic_load_n(&c->warm_done, __ATOMIC_ACQUIRE))
        return 0;
    *done = __atomic_load_n(&c->warm_i, __ATOMIC_ACQUIRE);
    *total = __atomic_load_n(&c->warm_n, __ATOMIC_ACQUIRE);
    return 1;
}

/* Compiles specialized pipelines in the background: one took ~90 ms on
 * Honeykrisp (once; Mesa's disk cache has it after that). */
/* RECOMP_VKR_PJ_MS (tests): what each compile takes, at least. */
static void pj_slow(void)
{
    const char *e = getenv("RECOMP_VKR_PJ_MS");
    if (e && atoi(e) > 0) {
        struct timespec ts = {atoi(e) / 1000, (long)(atoi(e) % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
}

/* XboxNX v0.20.27: the second compile thread. A new part of a game brings 20
 * or more pipelines at once, 100 to 500 ms each: four seconds in one thread.
 * It only takes work; the cache file is pipe_worker's. */
static void *pipe_worker2(void *arg)
{
    VkrContext *c = (VkrContext *)arg;
    vkr_thread_place(2, 0);
#if defined(__SWITCH__)
    extern void xbox_nx_thread_name(const char *name);
    extern void xbox_nx_game_first(int on);
    xbox_nx_thread_name("VKCOMPILE2");
#endif
    pthread_mutex_lock(&c->pj_lock);
    for (;;) {
        struct PipeEntry *e;
        VkPipeline p;
        while (!c->pj_head && !c->pj_quit)
            pthread_cond_wait(&c->pj_cond, &c->pj_lock);
        if (c->pj_quit)
            break;
        e = c->pj_head;
        c->pj_head = e->next_job;
        if (!c->pj_head)
            c->pj_tail = NULL;
        pthread_mutex_unlock(&c->pj_lock);
        pj_slow();
#if defined(__SWITCH__)
        xbox_nx_game_first(1);
#endif
        p = create_pipeline(c, e->key);
#if defined(__SWITCH__)
        xbox_nx_game_first(0);
#endif
        pthread_mutex_lock(&c->pj_lock);
        e->built = p;
        e->next_job = e;                /* done, even if it failed */
    }
    pthread_mutex_unlock(&c->pj_lock);
    return NULL;
}

static void *pipe_worker(void *arg)
{
    VkrContext *c = (VkrContext *)arg;
    /* Switch: any of cores 0-2, core 2 preferred, background priority -- on
     * core 0 alone it compiled only while the game thread slept (2.7 s for
     * one pipeline in SSX3NX.log). */
    /* h2nx: core 1 (audio and the flip thread; the executor has core 2).
     * It ran above the default priority (run 20: at 0x3B behind a busy
     * executor it built a pipeline every few seconds, every draw waiting on
     * one interpreted meanwhile). But audio pushed it off core 1 onto the
     * game's or the executor's, ahead of them: 15-24 fps for the length of
     * every compile, 11 of run 55's 25 slow spots. Now at the default, the
     * game's threads above it while it compiles (xbox_nx_game_first), and
     * the three cores have a core's worth of idle time between them.
     * RECOMP_VKR_COMPILE_FIRST=1: as before. */
    const char *cf = getenv("RECOMP_VKR_COMPILE_FIRST");
    int yield = !(cf && *cf == '1');
    (void)yield;
    vkr_thread_place(1, yield ? 0 : 1 /* THREAD_PRIORITY_ABOVE_NORMAL */);
#if defined(__SWITCH__)
    {
        extern void xbox_nx_thread_name(const char *name);   /* SSX3NX_CPU_STATS */
        xbox_nx_thread_name("VKCOMPILE");
    }
#endif
    pthread_mutex_lock(&c->pj_lock);
    for (;;) {
        struct PipeEntry *e;
        VkPipeline p;
        while (!c->pj_head && !c->pj_quit) {
            /* The pipeline cache is written from here (pcache_save), never
             * from the executor's thread: the SD card takes its time. */
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 5;
            pthread_cond_timedwait(&c->pj_cond, &c->pj_lock, &ts);
            if (!c->pj_head && !c->pj_quit) {
                pthread_mutex_unlock(&c->pj_lock);
                pcache_save(c, 2);
                pthread_mutex_lock(&c->pj_lock);
            }
        }
        if (c->pj_quit)
            break;
        e = c->pj_head;
        c->pj_head = e->next_job;
        if (!c->pj_head)
            c->pj_tail = NULL;
        pthread_mutex_unlock(&c->pj_lock);
        pj_slow();
#if defined(__SWITCH__)
        extern void xbox_nx_game_first(int on);              /* fb_present_nx.c */
        if (yield)
            xbox_nx_game_first(1);
#endif
        p = create_pipeline(c, e->key);
#if defined(__SWITCH__)
        if (yield)
            xbox_nx_game_first(0);
#endif
        pcache_save(c, 0);              /* a long run of compiles is saved as it goes */
        pthread_mutex_lock(&c->pj_lock);
        e->built = p;
        e->next_job = e;                /* done, even if it failed */
    }
    c->pj_done = 1;
    pthread_cond_broadcast(&c->pj_cond);
    pthread_mutex_unlock(&c->pj_lock);
    return NULL;
}

/* The entry for a key, made (and its pipeline created or queued) on a miss. */

/* The compile thread (pipe_worker), started once: the first specialized
 * pipeline, or at start when the pipeline cache is to be written whole. */
static int pj_start(VkrContext *c)
{
    if (c->pj_started)
        return 1;
    pthread_mutex_init(&c->pj_lock, NULL);
    pthread_cond_init(&c->pj_cond, NULL);
    if (pthread_create(&c->pj_th, NULL, pipe_worker, c) != 0)
        return 0;
    c->pj_started = 1;
    c->pj_two = !getenv("RECOMP_VKR_PJ_ONE") && pthread_create(&c->pj_th2, NULL, pipe_worker2, c) == 0;
    return 1;
}

/* h2nx: the pipeline list's warm-up (see mf_note): each pipeline noted in
 * an earlier run, from the cache if it is there (no compile) or compiled
 * into this run's chunk, then destroyed -- the draw that needs it later
 * finds it in the cache. Lowest priority on core 2 (the executor's): it
 * takes only time the other threads leave. */
/* One warm-up worker: takes the next pipeline of the list until none is
 * left. On a first start (the screen up, the game waiting) pcache_warm runs
 * one on each of the three cores, otherwise only itself. */
static void warm_work(VkrContext *c, uint32_t n)
{
    uint32_t i;
    while (!__atomic_load_n(&c->warm_quit, __ATOMIC_ACQUIRE) &&
           (i = __atomic_fetch_add(&c->warm_next, 1, __ATOMIC_ACQ_REL)) < n) {
        uint32_t r[PCACHE_REC_WORDS], key[PCACHE_KEY_WORDS];
        VkPipeline p;
        pthread_mutex_lock(&s_mf_lock);
        memcpy(r, s_mf[i], sizeof r);
        pthread_mutex_unlock(&s_mf_lock);
        mf_key(c, r, key);
        if (key[5] == 1)                /* XboxNX: un programa que no está: el intérprete no se usa */
            continue;
        {
            /* Run 89, an empty cache on the console: all 908 came back as "in the cache" at 40 ms each
             * and nothing was written. NVK compiles there whatever the flag says, so one that took as long
             * as a compile counts for the save below. */
            double t1 = vkr_now_ms();
            p = create_pipeline_ex(c, key, 1);
            if (p != VK_NULL_HANDLE && vkr_now_ms() - t1 > 5.0)
                __atomic_add_fetch(&c->warm_slow, 1, __ATOMIC_RELAXED);
        }
        if (p != VK_NULL_HANDLE)
            __atomic_add_fetch(&c->warm_hit, 1, __ATOMIC_RELAXED);
        else {
#if defined(__SWITCH__)
            extern void xbox_nx_game_first(int on);          /* fb_present_nx.c, see pipe_worker */
            xbox_nx_game_first(1);
#endif
            p = create_pipeline_ex(c, key, 0);
#if defined(__SWITCH__)
            xbox_nx_game_first(0);
#endif
            if (p == VK_NULL_HANDLE)
                __atomic_add_fetch(&c->warm_failed, 1, __ATOMIC_RELAXED);
            else {
                __atomic_add_fetch(&c->warm_built, 1, __ATOMIC_RELAXED);
                pcache_save(c, 0);      /* also with no compile thread yet */
            }
        }
        if (p != VK_NULL_HANDLE)
            vkDestroyPipeline(c->dev, p, NULL);
        __atomic_add_fetch(&c->warm_i, 1, __ATOMIC_ACQ_REL);
    }
}

struct WarmHelper { VkrContext *c; uint32_t n; int core; };

/* the console's three cores; on a PC, the shader cache tool's (vkr_make_cache.c) */
#if defined(__SWITCH__)
#define WARM_MAX 3
#else
#define WARM_MAX 64
#endif

static void *warm_helper(void *arg)
{
    struct WarmHelper *h = (struct WarmHelper *)arg;
    t_warm = 1;
#if defined(__SWITCH__)
    {
        extern void xbox_switch_thread_core(int ideal);      /* win32_compat.c */
        extern void xbox_nx_thread_name(const char *name);
        xbox_switch_thread_core(h->core);
        svcSetThreadPriority(0xFFFF8000u, 0x3F);
        xbox_nx_thread_name("VKWARM");
    }
#endif
    warm_work(h->c, h->n);
    return NULL;
}

static void *pcache_warm(void *arg)
{
    VkrContext *c = (VkrContext *)arg;
    uint32_t n, hit, built, failed, slow;
    double t0 = vkr_now_ms();
    pthread_t th[WARM_MAX - 1];
    struct WarmHelper hp[WARM_MAX - 1];
    int nth = 0, want, k;
    t_warm = 1;
#if defined(__SWITCH__)
    {
        extern void xbox_switch_thread_core(int ideal);      /* win32_compat.c */
        extern void xbox_nx_thread_name(const char *name);
        xbox_switch_thread_core(2);
        svcSetThreadPriority(0xFFFF8000u, 0x3F);           /* below everything */
        xbox_nx_thread_name("VKWARM");
    }
#endif
    pthread_mutex_lock(&s_mf_lock);
    n = s_mf_warm;
    pthread_mutex_unlock(&s_mf_lock);
    __atomic_store_n(&c->warm_n, n, __ATOMIC_RELEASE);
    {   /* H2NX_WARM_THREADS=1..3 (WARM_MAX): how many on a first start (default 3) */
        const char *e = getenv("H2NX_WARM_THREADS");
        want = e && *e ? atoi(e) : 3;
        if (want < 1) want = 1;
        if (want > WARM_MAX) want = WARM_MAX;
        if (!c->warm_cold) want = 1;    /* in play: one, below everything */
    }
    for (k = 0; k + 1 < want; k++) {
        hp[nth].c = c; hp[nth].n = n; hp[nth].core = k;     /* cores 0 and 1; this one is on 2 */
        if (pthread_create(&th[nth], NULL, warm_helper, &hp[nth]) == 0)
            nth++;
    }
    warm_work(c, n);
    for (k = 0; k < nth; k++)
        pthread_join(th[k], NULL);
    hit = c->warm_hit; built = c->warm_built; failed = c->warm_failed; slow = c->warm_slow;
    vk_say("[VKR] pipeline warm-up: %u listed, %u already in the cache (%u of them slowly), %u built, %u failed, in %.1f s, %d thread(s)\n",
            n, hit, slow, built, failed, (vkr_now_ms() - t0) / 1000.0, nth + 1);
    if (slow && c->warm_cold && !__atomic_load_n(&c->warm_quit, __ATOMIC_ACQUIRE)) {
        /* (only on a first start: run 94's second start had 2 slow ones and wrote all 53 MB again, 5.5 s) */
        /* Run 92: those went into the cache itself, not a chunk, and the save found nothing new: the cache
         * whole, now. */
        c->pcache_compact = 1;
        pcache_save(c, 1);
    } else if (built && !__atomic_load_n(&c->warm_quit, __ATOMIC_ACQUIRE))
        pcache_save(c, 2);
    __atomic_store_n(&c->warm_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* At the first pipeline: everything a pipeline needs exists by then. The
 * compiled vertex programs' modules are made here, once, so the warm-up
 * thread never makes one (vsh_prog_index makes them as draws need them). */
static void warm_start(VkrContext *c)
{
    c->warm_started = 1;
    if (!s_pcache_path[0] || !s_mf_warm || !c->pcache) {
        c->warm_done = 1;
        return;
    }
    if (pthread_create(&c->warm_th, NULL, pcache_warm, c) != 0) {
        c->warm_done = 1;
        return;
    }
    c->warm_join = 1;
}

static struct PipeEntry *pipe_entry(VkrContext *c, const uint32_t *key)
{
    struct PipeEntry *e;
    uint32_t slot;
    for (slot = pipe_hash(key) % VKR_PIPE_INDEX; c->pipe_index[slot]; slot = (slot + 1) % VKR_PIPE_INDEX)
        if (!memcmp(c->pipes[c->pipe_index[slot] - 1]->key, key, sizeof e->key))
            return c->pipes[c->pipe_index[slot] - 1];
    if (!c->warm_started)
        warm_start(c);
    mf_note(key);
    if (c->npipes >= VKR_PIPE_INDEX / 2) {
        vk_say("[VKR] pipeline cache full\n");
        return NULL;
    }
    if (c->npipes == c->cappipes) {
        struct PipeEntry **np;
        int cap = c->cappipes ? c->cappipes * 2 : 256;
        if (!(np = (struct PipeEntry **)realloc(c->pipes, (size_t)cap * sizeof *np)))
            return NULL;
        c->pipes = np;
        c->cappipes = cap;
    }
    if (!(e = (struct PipeEntry *)calloc(1, sizeof *e)))
        return NULL;
    memcpy(e->key, key, sizeof e->key);
    if (((!key[8] || key[8] == SPEC_NADA) && key[5] < 2) || c->spec_sync) {
        e->pipe = create_pipeline(c, key);
    } else if ((!s_pcache_path[0] || mf_listed(key))
               && (e->pipe = create_pipeline_ex(c, key, 1)) != VK_NULL_HANDLE) {
        /* in the pipeline cache from an earlier run: made on the spot, no
         * compile, so no draws through the interpreter for it. h2nx: only
         * one on the list of an earlier run's is asked for (pcache_warm, at
         * start, put each of those in the cache). For one never seen, Mesa
         * went on to its own cache on the SD card, hundreds of milliseconds
         * of reads on the executor's thread (run 55's profile: foz_read_entry) */
    } else {
        if (!pj_start(c)) {
            c->spec_sync = 1;
            e->pipe = create_pipeline(c, key);
            goto add;
        }
        pthread_mutex_lock(&c->pj_lock);
        if (c->pj_tail)
            c->pj_tail->next_job = e;
        else
            c->pj_head = e;
        c->pj_tail = e;
        e->pending = 1;
        pthread_cond_signal(&c->pj_cond);
        pthread_mutex_unlock(&c->pj_lock);
    }
add:
    c->pipes[c->npipes] = e;
    c->pipe_index[slot] = ++c->npipes;
    return e;
}

/* Pipeline for one blend/write-mask/combiner combination (depth state is
 * dynamic): the specialized one once it is compiled, until then (or if it
 * failed) the interpreting one. */
/* XboxNX v0.21.0: un programa nuevo (hash: 0 no vale). Su índice, para
 * vkr_draw_vsh con nins 0 y prog_hash = índice; -1: no hay lugar, o el módulo
 * no se pudo hacer. */
uint32_t vkr_vsh_kept(VkrContext *c) { return c->vs_kept_hits; }
int vkr_vsh_pending(VkrContext *c) { return c->pipe_pend; }

int vkr_vsh_register(VkrContext *c, uint32_t hash, const uint32_t *spv, size_t bytes, uint32_t consts)
{
    int i = dyn_n();
    if (!hash || i >= VSH_DYN_MAX || dyn_find(hash) >= 0)
        return -1;
    if (!(c->vs_prog[i] = shader(c, (const unsigned char *)spv, bytes)))
        return -1;
    s_dyn[i].hash = hash;
    s_dyn[i].consts = consts < 1 ? 1 : consts > 192 ? 192 : consts;
    __atomic_store_n(&s_dyn_n, i + 1, __ATOMIC_RELEASE);
    return i;
}

/* A pipeline that exists and is built, or NULL: never makes one. */
static VkPipeline pipe_ready(VkrContext *c, const uint32_t *key)
{
    uint32_t slot;
    for (slot = pipe_hash(key) % VKR_PIPE_INDEX; c->pipe_index[slot]; slot = (slot + 1) % VKR_PIPE_INDEX) {
        struct PipeEntry *e = c->pipes[c->pipe_index[slot] - 1];
        if (!memcmp(e->key, key, sizeof e->key))
            return e->pending ? VK_NULL_HANDLE : e->pipe;
    }
    return VK_NULL_HANDLE;
}

/* h2nx: where W-buffered draws get their depth. By default the vertex
 * shaders (xbox.vert, xbox_vsh.vert; inv_zmax carries -K) store 1 - K/w,
 * which the rasteriser interpolates exactly (1/w is linear on screen) and
 * orders as w does. K is one constant for every draw (wbuf_near): it was
 * each draw's SET_CLIP_MIN, and Halo 2's cinematics draw into one depth
 * buffer with 16384 (the far scene), 256 (the sharp layer) and 0, so their
 * depths compared in different scales. H2VK_WBUF_FRAG=1 uses
 * the fragment variant (xbox_frag_wdepth: w interpolated perspective-correctly,
 * as the NV2A does), which crashes RADV 26.3.1 at its first draw -- a call
 * through a null pointer inside vkCmdDraw* (2026-12-06, RX 6900 XT). */
static float wbuf_near(void)
{
    /* H2VK_WBUF_NEAR: K, in the title's depth units (w below it lands at 0).
     * 256 is Halo 2's nearest SET_CLIP_MIN in play and in cinematics; a 32-bit
     * float depth then resolves w to about 0.02% at w = 1e6. */
    static float k = -1.0f;
    if (k < 0.0f) {
        const char *e = getenv("H2VK_WBUF_NEAR");
        k = e ? (float)atof(e) : 255.0f;
        if (!(k > 0.0f && k < 1e7f)) k = 255.0f;
    }
    return k;
}

/* XboxNX v0.22.6: Halo 2's first-person objects have a SET_CLIP_MIN of 0.15 of
 * the world's (38.4 against 256; see h2nx 1.1.0's near_draw). The world stores
 * 1 - 255/w, 1/256 at w = 256, and leaves 0..1/256 free: those draws go there,
 * with their own K and the viewport's depth range (h2nx writes the depth in the
 * fragment shader instead). They are in front of the world always. */
#define NEAR_RANGE (1.0f / 256.0f)
static int near_draw(const VkrDrawState *st)
{
    return st->w_buffer && st->wclip_min >= 8.0f && st->wclip_min < 255.0f;
}

static int wbuf_in_frag(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("H2VK_WBUF_FRAG");
        on = e && e[0] == '1';
    }
    return on;
}

/* gpu_vsh: 0 the CPU-transformed vertices, 1 the vertex program interpreted
 * by xbox_vsh.vert, 2 + i the compiled program i (vsh_prog_index). */
static VkPipeline get_pipeline(VkrContext *c, const VkrDrawState *st, int gpu_vsh)
{
    uint32_t key[8 + VKR_SPEC_WORDS];
    struct PipeEntry *e;
    VkPipeline p;

    key[0] = (uint32_t)st->blend_enable; key[1] = st->blend_src; key[2] = st->blend_dst;
    key[3] = st->blend_eq; key[4] = st->write_mask;
    if (!st->blend_enable) key[1] = key[2] = key[3] = 0;
    key[5] = (uint32_t)gpu_vsh;
    key[6] = st->topology;
    key[7] = (uint32_t)(st->w_buffer != 0 && wbuf_in_frag()) | (uint32_t)c->samples << 8;  /* + MSAA vs offscreen */
    if (c->tags) {
        /* tagged: the tag goes to alpha where the draw writes depth, the
         * alpha underneath stays where it does not */
        key[7] |= 16u;
        if (st->depth_test && st->depth_write)
            key[7] |= 32u;
    }
    if (st->zbias)                      /* h2nx: depth bias on (only these pipelines change) */
        key[7] |= 4u;
    spec_words(c, st, key + 8);
    if (key[8] && sin_color(c, st, key)) {      /* XboxNX v0.20.76 */
        memset(key + 8, 0, VKR_SPEC_WORDS * sizeof key[0]);
        key[8] = SPEC_NADA;
        key[0] = key[1] = key[2] = key[3] = key[4] = 0;     /* nothing to blend: one for all of them */
    }
    if (key[8] == SPEC_NADA)
        ;
    else if (st->sbump && key[8])            /* h2nx: the interpreting shader has no bump stages */
        key[7] |= 64u;
    if (st->vol && key[8] && key[8] != SPEC_NADA)
        key[7] |= st->vol == 2 ? KEY_EYE : KEY_VOL;
    if (st->near_open && gpu_vsh)       /* h2nx: nothing cut at the near plane */
        key[7] |= 128u;
    if (st->zbias) {    /* H2VK_DECAL_INTERP (test): decals as while their pipeline compiles */
        static int mode = -1;
        if (mode < 0) {
            const char *e = getenv("H2VK_DECAL_INTERP");
            mode = e ? atoi(e) : 0;
        }
        if (mode >= 1 && key[5] >= 2)
            key[5] = 1;                 /* the vertex program interpreted */
        if (mode >= 2)
            memset(key + 8, 0, VKR_SPEC_WORDS * sizeof key[0]);   /* the combiners too */
    }
    if (st->no_spec && key[5] < 2 && key[8] != SPEC_NADA) {    /* XboxNX: made on the spot once, nothing queued for the compile thread */
        memset(key + 8, 0, VKR_SPEC_WORDS * sizeof key[0]);
        key[7] &= ~(64u | KEY_VOL | KEY_EYE);
        c->pipe_kind = 1;
        c->n_draw_interp++;
        g_vkr_perf.interp++;
        e = pipe_entry(c, key);
        return e ? e->pipe : VK_NULL_HANDLE;
    }
    if (key[5] >= 2)
        c->pipe_pend = 0;
    if (!(e = pipe_entry(c, key)))
        return VK_NULL_HANDLE;
    if (e->pending) {
        pthread_mutex_lock(&c->pj_lock);
        if (e->next_job == e) {
            e->pipe = e->built;
            e->pending = 0;
        }
        pthread_mutex_unlock(&c->pj_lock);
    }
    if ((p = e->pipe) || ((!key[8] || key[8] == SPEC_NADA) && key[5] < 2)) {
        c->pipe_kind = 0;
        if (key[8]) c->n_draw_spec++;
        return p;
    }
    c->pipe_kind = 1;
    c->n_draw_interp++;
    g_vkr_perf.interp++;
    /* Not built yet (the worker compiles it): meanwhile the interpreted
     * program with the same fragment specialization if that one is built,
     * else the pipeline that interprets both, made on the spot. */
    if (key[5] >= 2) {
        /* XboxNX: ni el intérprete ni esperar: el que llama lo dibuja con los
         * vértices de la CPU mientras el hilo compila (gpu_vk.c) */
        c->pipe_pend = e->pending;
        return VK_NULL_HANDLE;
    }
    if (0) {
        if ((p = pipe_ready(c, key))) {
            c->pipe_kind = 0;           /* combiners specialized; vertex program interpreted */
            c->n_draw_interp--;
            c->n_draw_spec++;
            return p;
        }
        if (!key[8]) {
            e = pipe_entry(c, key);
            return e ? e->pipe : VK_NULL_HANDLE;
        }
    }
    memset(key + 8, 0, VKR_SPEC_WORDS * sizeof key[0]);
    key[7] &= ~(64u | KEY_VOL | KEY_EYE);
    e = pipe_entry(c, key);
    return e ? e->pipe : VK_NULL_HANDLE;
}

static VkSampler get_sampler(VkrContext *c, uint32_t au, uint32_t av, uint32_t aw, int linear, uint32_t border)
{
    uint32_t key = (aw & 7) << 8 | (au & 7) | (av & 7) << 3 | (uint32_t)(linear != 0) << 6 | (uint32_t)(linear == 2) << 7
                 | (uint32_t)(linear == 1 && c->aniso > 1.0f) << 11;   /* XboxNX: it can change (vkr_set_aniso) */
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkSamplerCustomBorderColorCreateInfoEXT cb = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerAddressMode m[3];
    uint32_t a[3] = {au, av, aw}, k;
    int i;

    if (au != 4 && av != 4 && aw != 4)
        border = 0;                     /* only BORDER addressing reads it */
    for (i = 0; i < c->nsamplers; i++)
        if (c->samplers[i].key == key && c->samplers[i].border == border)
            return c->samplers[i].s;
    if (c->nsamplers == (int)(sizeof c->samplers / sizeof c->samplers[0]))
        return c->samplers[0].s;
    for (k = 0; k < 3; k++)
        switch (a[k]) {
        case 2:  m[k] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        case 3: case 5: m[k] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case 4:  m[k] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; break;
        default: m[k] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        }
    si.magFilter = si.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    /* Mip levels where a texture has them (the HD replacements, vkr_hdtex.c);
     * the game's own textures are one level, so this changes nothing there. */
    si.mipmapMode = linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.maxLod = VK_LOD_CLAMP_NONE;
    if (linear && linear != 2 && c->aniso > 1.0f) {   /* h2nx: 2, without anisotropy */
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = c->aniso;
    }
    si.addressModeU = m[0]; si.addressModeV = m[1]; si.addressModeW = m[2];
    /* h2nx: the border colour the title set (0xAARRGGBB): exactly with
     * VK_EXT_custom_border_color, else the nearest of Vulkan's three. */
    if (border == 0)
        si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    else if (border == 0xFF000000u)
        si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    else if (border == 0xFFFFFFFFu)
        si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    else if (c->custom_border) {
        cb.customBorderColor.float32[0] = (float)((border >> 16) & 255u) / 255.0f;
        cb.customBorderColor.float32[1] = (float)((border >> 8) & 255u) / 255.0f;
        cb.customBorderColor.float32[2] = (float)(border & 255u) / 255.0f;
        cb.customBorderColor.float32[3] = (float)(border >> 24) / 255.0f;
        /* without customBorderColorWithoutFormat a format is needed: the
         * render targets' and most textures' */
        cb.format = c->custom_border > 1 ? VK_FORMAT_UNDEFINED : VK_FORMAT_B8G8R8A8_UNORM;
        si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        si.pNext = &cb;
    } else {
        uint32_t r = (border >> 16) & 255u, g = (border >> 8) & 255u, b = border & 255u;
        si.borderColor = r + g + b >= 3u * 128u ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                       : (border >> 24) >= 128u ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                       : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (vkCreateSampler(c->dev, &si, NULL, &c->samplers[c->nsamplers].s) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    c->samplers[c->nsamplers].key = key;
    c->samplers[c->nsamplers].border = border;
    return c->samplers[c->nsamplers++].s;
}

/* XboxNX v0.20.18: what the driver itself says (Mesa's vk_loge: "channel lost:
 * ... mmu fault", "nvMapCreate failed") goes to vulkan.txt. */
static VKAPI_ATTR VkBool32 VKAPI_CALL dbg_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                             const VkDebugUtilsMessengerCallbackDataEXT *d, void *user)
{
    const char *t = d && d->pMessage ? d->pMessage : "";
    (void)type; (void)user;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        vk_say_error("[driver] %s\n", t);
    else
        vk_say("[driver] %s\n", t);
    return VK_FALSE;
}

static int dbg_wanted(void)
{
    static VkExtensionProperties p[64];
    uint32_t n = 64;
    if (vkEnumerateInstanceExtensionProperties(NULL, &n, p) < 0)
        return 0;
    while (n--)
        if (!strcmp(p[n].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
            return 1;
    return 0;
}

static void dbg_start(VkrContext *c)
{
    VkDebugUtilsMessengerCreateInfoEXT mi = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    PFN_vkCreateDebugUtilsMessengerEXT mk =
        (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(c->inst, "vkCreateDebugUtilsMessengerEXT");
    mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    mi.pfnUserCallback = dbg_cb;
    if (!mk || mk(c->inst, &mi, NULL, &c->dbg) != VK_SUCCESS)
        c->dbg = VK_NULL_HANDLE;
}

static void dbg_stop(VkrContext *c)
{
    PFN_vkDestroyDebugUtilsMessengerEXT rm;
    if (!c->dbg)
        return;
    rm = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(c->inst, "vkDestroyDebugUtilsMessengerEXT");
    if (rm)
        rm(c->inst, c->dbg, NULL);
    c->dbg = VK_NULL_HANDLE;
}

int vkr_lost(void) { return s_dev_lost; }
void vkr_test_lose(void)
{
    vk_failed("vkr_test_lose", VK_ERROR_DEVICE_LOST, __FILE__, __LINE__);
}

void vkr_say_state(const VkrContext *c, const char *why)
{
    vk_say("[VKR] %s: flip %u, GPU memory %u MB in %u pieces (%u MB at most, %u refused); %u textures, %u MB; %d targets, "
           "%d depths, %d pipelines, %d vertex programs, %d samplers; main %ux%u at %ux%u\n",
           why, c->flip_serial, (unsigned)(s_mem_bytes >> 20), (unsigned)s_mem_n, (unsigned)(s_mem_peak >> 20), s_mem_fails,
           c->ntexs, (unsigned)(c->tex_bytes >> 20), c->noff, c->nzeta, c->npipes, dyn_n(), c->nsamplers,
           c->cur_off >= 0 ? c->main.w : c->w, c->cur_off >= 0 ? c->main.h : c->h,
           c->cur_off >= 0 ? c->main.sw : c->sw, c->cur_off >= 0 ? c->main.sh : c->sh);
}

VkrContext *vkr_create(void)
{
    VkrContext *c = (VkrContext *)calloc(1, sizeof *c);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    if (c) {
        c->zeta_cur = -1;               /* h2nx: the target's own depth */
        c->tex_pool = -1;               /* RECOMP_VKR_TEX_POOL read at the first texture */
    }
    VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    VkPhysicalDevice devs[8];
    uint32_t n = 8, i, nq = 0;
    VkQueueFamilyProperties qp[16];
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan14Features f14 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    void *map;
    int f;

    if (!c) return NULL;
    c->bc7 = -1;
    c->tex_mips = -1;
    c->dedup = -1;
    if (c->cur_off != (-1))
        c->img_gen++;
    c->cur_off = -1;
    app.pApplicationName = "ssx3"; app.apiVersion = VK_API_VERSION_1_4;
    ii.pApplicationInfo = &app;
#if defined(__SWITCH__)
    {
        static const char *iext[3];
        const char *e = getenv("RECOMP_VK_PRESENT");
        c->present = !(e && *e == '0');
        s_dev_lost = 0;
        if (c->present) {
            iext[ii.enabledExtensionCount++] = VK_KHR_SURFACE_EXTENSION_NAME;
            iext[ii.enabledExtensionCount++] = VK_NN_VI_SURFACE_EXTENSION_NAME;
        }
        if (dbg_wanted())
            iext[ii.enabledExtensionCount++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        ii.ppEnabledExtensionNames = iext;
    }
    if (vkCreateInstance(&ii, NULL, &c->inst) != VK_SUCCESS) {
        if (!c->present) goto fail;
        vk_say("[VKR] no instance with VK_NN_vi_surface: frames read back for the CPU presenter\n");
        c->present = 0;
        ii.enabledExtensionCount = 0;
        ii.ppEnabledExtensionNames = NULL;
        if (vkCreateInstance(&ii, NULL, &c->inst) != VK_SUCCESS) goto fail;
    }
    if (c->present) {
        VkViSurfaceCreateInfoNN si = {VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN};
        si.window = nwindowGetDefault();
        if (vkCreateViSurfaceNN(c->inst, &si, NULL, &c->surf) != VK_SUCCESS) {
            vk_say("[VKR] vkCreateViSurfaceNN failed: frames read back for the CPU presenter\n");
            c->present = 0;
        }
    }
#else
    {
        static const char *const iext[1] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
        s_dev_lost = 0;
        if (dbg_wanted()) {
            ii.enabledExtensionCount = 1;
            ii.ppEnabledExtensionNames = iext;
        }
    }
    if (vkCreateInstance(&ii, NULL, &c->inst) != VK_SUCCESS) goto fail;
#endif
    if (ii.enabledExtensionCount && !strcmp(ii.ppEnabledExtensionNames[ii.enabledExtensionCount - 1], VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
        dbg_start(c);
    if (vkEnumeratePhysicalDevices(c->inst, &n, devs) < 0 || !n) goto fail;
    /* Prefer a real GPU over llvmpipe. */
    c->phys = devs[0];
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
            || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            c->phys = devs[i];
            break;
        }
    }
    {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(c->phys, &p);
        /* NVIDIA packs the driver version 10.8.8.6 bits, others like Vulkan */
        if (p.vendorID == 0x10DE)
            vk_say("[VKR] device: %s (Vulkan %u.%u, driver %u.%u)\n", p.deviceName,
                    VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
                    p.driverVersion >> 22, (p.driverVersion >> 14) & 0xFF);
        else
            vk_say("[VKR] device: %s (Vulkan %u.%u, driver %u.%u.%u, vendor %04X)\n", p.deviceName,
                    VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
                    VK_VERSION_MAJOR(p.driverVersion), VK_VERSION_MINOR(p.driverVersion),
                    VK_VERSION_PATCH(p.driverVersion), p.vendorID);
    }
    vkGetPhysicalDeviceMemoryProperties(c->phys, &c->mem);
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &nq, NULL);
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &nq, qp);
    for (i = 0; i < nq && !(qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT); i++)
        ;
    if (i == nq) goto fail;
    c->qfam = i;
    qi.queueFamilyIndex = i; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    {
        /* RECOMP_RES: the internal resolution, as a frame height (1080 =
         * x2.25 of 480) or a factor (2 = x2). Default x1. */
        const char *r = getenv("RECOMP_RES");
        double v = r ? atof(r) : 0;
        const char *x = r ? strchr(r, 'x') : NULL;
        if (x)                              /* h2nx: WxH, the frame stretched to that shape */
            v = atof(x + 1);
        c->scale = v >= 240 ? (float)(v / 480.0) : (v >= 1.0 && v <= 8.0) ? (float)v : 1.0f;
        /* RECOMP_ASPECT (main.c, from RECOMP_WIDESCREEN): a target that
         * wide (16:9, 32:9, ...); the game renders that view squeezed into
         * 640x480 (ssx3_overrides.c sub_0024EA13). */
        float sx = x && atof(r) >= 320.0 ? (float)(atof(r) / 640.0) : 0.0f;
        r = getenv("RECOMP_ASPECT");
        vkr_set_aspect(c, r ? (float)atof(r) : 0.0f);
        if (sx > 0.0f)
            c->scale_x = sx;
    }
    {
        VkPhysicalDeviceFeatures pf;
        VkPhysicalDeviceProperties pp;
        static VkPhysicalDeviceFeatures en;
        vkGetPhysicalDeviceFeatures(c->phys, &pf);
        vkGetPhysicalDeviceProperties(c->phys, &pp);
        if (pf.dualSrcBlend) {          /* RECOMP_MBLUR rider tags */
            en.dualSrcBlend = VK_TRUE;
            di.pEnabledFeatures = &en;
            c->dual_src = 1;
        }
        if (pf.wideLines) {             /* lines as wide as the scale */
            en.wideLines = VK_TRUE;
            c->wide_lines = 1;
            c->max_line = pp.limits.lineWidthRange[1];
        }
        en.textureCompressionBC = pf.textureCompressionBC;   /* HD textures */
        /* h2nx: the NV2A clamps depth to the clip range instead of clipping
         * at the far plane; Halo 2's skies and backgrounds sit on it (z a
         * little past 0xFFFFFF) and were clipped away. */
        if (pf.depthClamp && !getenv("RECOMP_NO_DEPTH_CLAMP")) {   /* =1: experiment, off */
            en.depthClamp = VK_TRUE;
            c->depth_clamp = 1;
        }
        vk_say("[VKR] depth clamp %s\n", c->depth_clamp
                ? "on (skies and backgrounds a little past the far plane are kept)"
                : "NOT available on this device: skies and backgrounds past the far plane are clipped away");
        en.shaderClipDistance = pf.shaderClipDistance;   /* h2nx: xbox_vsh.vert's near plane */
        if (pf.occlusionQueryPrecise) {   /* h2nx: visibility tests count pixels (lens flares) */
            en.occlusionQueryPrecise = VK_TRUE;
            c->oq_precise = 1;
        }
        {
            /* RECOMP_ANISO (default 16; 0 or 1 = off): anisotropic filtering
             * on every linear-filtered sampler -- the slopes are seen at
             * grazing angles, where plain filtering blurs a few metres ahead. */
            const char *e = getenv("RECOMP_ANISO");
#if defined(__SWITCH__)
            /* h2nx: off, as the game has it (SET_TEXTURE_CONTROL0's
             * anisotropy is 1 on its textures), for the console's GPU: at
             * 307 MHz it was what held the frame rate in places (run 54). */
            float want = e && *e ? (float)atof(e) : 8.0f;   /* XboxNX v0.20.56: on; off by itself if the GPU falls behind (resauto.c) */
#else
            float want = e && *e ? (float)atof(e) : 16.0f;
#endif
            if (pf.samplerAnisotropy && want > 1.0f) {
                en.samplerAnisotropy = VK_TRUE;
                c->aniso = want < pp.limits.maxSamplerAnisotropy ? want
                                                                 : pp.limits.maxSamplerAnisotropy;
                c->aniso_max = c->aniso;
            }
            vk_say("[VKR] anisotropic filtering %s (%.0fx)\n",
                    c->aniso > 1.0f ? "on" : "off", c->aniso > 1.0f ? c->aniso : 1.0f);
        }
        if (!pf.textureCompressionBC)
            c->bc7 = 0;
        di.pEnabledFeatures = &en;
    }
    f13.dynamicRendering = VK_TRUE; f13.synchronization2 = VK_TRUE;
    f13.pipelineCreationCacheControl = VK_TRUE;     /* required in 1.3: cache-only creates (pipe_entry) */
    f14.pushDescriptor = VK_TRUE;
    f13.pNext = &f14;
    di.pNext = &f13; di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    {
        /* h2nx: VK_EXT_custom_border_color, for the border colours the title
         * sets (get_sampler): Halo 2's character shadows need 0x00FFFFFF. */
        static VkPhysicalDeviceCustomBorderColorFeaturesEXT cbf = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        uint32_t ne = 0, i;
        VkExtensionProperties *ep = NULL;
        int have = 0;
        if (vkEnumerateDeviceExtensionProperties(c->phys, NULL, &ne, NULL) == VK_SUCCESS && ne &&
            (ep = (VkExtensionProperties *)calloc(ne, sizeof *ep)) &&
            vkEnumerateDeviceExtensionProperties(c->phys, NULL, &ne, ep) == VK_SUCCESS)
            for (i = 0; i < ne; i++)
                if (!strcmp(ep[i].extensionName, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME))
                    have = 1;
        free(ep);
        if (have) {
            f2.pNext = &cbf;
            vkGetPhysicalDeviceFeatures2(c->phys, &f2);
            if (cbf.customBorderColors) {
                cbf.pNext = NULL;
                f14.pNext = &cbf;
                c->custom_border = cbf.customBorderColorWithoutFormat ? 2 : 1;
            }
        }
        vk_say("[VKR] texture border colours: %s\n", c->custom_border == 2 ? "as set (custom)"
                : c->custom_border ? "as set (custom, for BGRA8 views)" : "the nearest of black, transparent and white");
    }
    {
        const char *dext[2];
        uint32_t nd = 0;
#if defined(__SWITCH__)
        VkBool32 can = VK_FALSE;
        if (c->present && (vkGetPhysicalDeviceSurfaceSupportKHR(c->phys, c->qfam, c->surf, &can) != VK_SUCCESS || !can)) {
            vk_say("[VKR] the queue cannot present to the window: frames read back for the CPU presenter\n");
            c->present = 0;
        }
        if (c->present)
            dext[nd++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#endif
        if (c->custom_border)
            dext[nd++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
        di.enabledExtensionCount = nd;
        di.ppEnabledExtensionNames = nd ? dext : NULL;
        if (vkCreateDevice(c->phys, &di, NULL, &c->dev) != VK_SUCCESS) {
#if defined(__SWITCH__)
            if (!c->present) goto fail;
            vk_say("[VKR] no device with VK_KHR_swapchain: frames read back for the CPU presenter\n");
            c->present = 0;
            nd = 0;
            if (c->custom_border)
                dext[nd++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
            di.enabledExtensionCount = nd;
            di.ppEnabledExtensionNames = nd ? dext : NULL;
            if (vkCreateDevice(c->phys, &di, NULL, &c->dev) != VK_SUCCESS) goto fail;
#else
            goto fail;
#endif
        }
    }
    vkGetDeviceQueue(c->dev, c->qfam, 0, &c->queue);
    pcache_load(c);
    if (c->pcache_compact)
        pj_start(c);                    /* writes it whole when idle (pcache_save) */
    if (c->pcache && !s_pcache_ctx) {
        s_pcache_ctx = c;
        atexit(pcache_at_exit);
    }
    pci.queueFamilyIndex = c->qfam;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vkCreateCommandPool(c->dev, &pci, NULL, &c->pool) != VK_SUCCESS) goto fail;
    cai.commandPool = c->pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    for (f = 0; f < VKR_FRAMES; f++) {
        VkrFrame *fr = &c->fr[f];
        if (vkAllocateCommandBuffers(c->dev, &cai, &fr->cmd) != VK_SUCCESS) goto fail;
        if (vkAllocateCommandBuffers(c->dev, &cai, &fr->ucmd) != VK_SUCCESS)   /* h2nx */
            fr->ucmd = VK_NULL_HANDLE;
        if (vkCreateFence(c->dev, &fi, NULL, &fr->fence) != VK_SUCCESS) goto fail;
        if (f == 0) {
            const char *e = getenv("RECOMP_VKR_VCACHE");
            c->vc_on = !(e && *e == '0');
            vk_say("[VKR] vertex spans %s (RECOMP_VKR_VCACHE%s)\n",
                    c->vc_on ? "kept between frames, 24 MB a slot" : "copied at every draw",
                    c->vc_on ? "=0: copied at every draw" : "");
        }
        if (!make_buffer(c, VKR_BUF_BYTES + (c->vc_on ? VKR_VC_BYTES : 0u), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
                         | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
                         | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
                         | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                         | VK_BUFFER_USAGE_TRANSFER_SRC_BIT /* XboxNX: texture uploads */, &fr->buf, &fr->buf_mem, &map))
            goto fail;
        fr->buf_map = (uint8_t *)map;
    }
    {
        /* RECOMP_VKR_GPUPROF=<ms>: GPU time per draw from timestamps; a
         * frame whose GPU work took longer than <ms> is logged with its most
         * expensive draws ([GPUPROF], vkr_frame_pixels). */
        const char *e = getenv("RECOMP_VKR_GPUPROF");
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(c->phys, &pp);
        if (e && atof(e) > 0 && qp[c->qfam].timestampValidBits && pp.limits.timestampPeriod > 0) {
            VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qpi.queryType = VK_QUERY_TYPE_TIMESTAMP; qpi.queryCount = VKR_PROF_MAX;
            c->prof_thr = atof(e);
            c->prof_frame = getenv("RECOMP_VKR_GPUPROF_FRAME") != NULL;
            {
                /* RECOMP_VKR_GPUPROF_EVERY=<n>: only one frame in n gets the
                 * timestamps. On the console a timestamp after every draw
                 * makes that frame slower, and the resolution follows the
                 * GPU's time (nx_vk_backend.c dock_follow): one frame in 60
                 * keeps a play session close to what it would be. */
                const char *ev = getenv("RECOMP_VKR_GPUPROF_EVERY");
                c->prof_every = ev && *ev ? atoi(ev) : 0;
            }
            c->ts_period = pp.limits.timestampPeriod;
            for (f = 0; f < VKR_FRAMES; f++) {
                if (vkCreateQueryPool(c->dev, &qpi, NULL, &c->fr[f].qp) != VK_SUCCESS
                    || !(c->fr[f].meta = (VkrProfDraw *)calloc(VKR_PROF_MAX, sizeof(VkrProfDraw)))) {
                    c->prof_thr = 0;
                    break;
                }
            }
            vk_say("[VKR] GPU profiler %s: frames over %.1f ms\n",
                    c->prof_thr > 0 ? "on" : "failed", c->prof_thr);
        }
    }
    {
        /* The NV2A's Z24S8 has a stencil buffer that SSX 3 uses (the snow
         * trail surfaces fix up depth through it); a format with stencil.
         * h2nx: the NV2A's own Z24S8 first. NVIDIA keeps D32_SFLOAT_S8_UINT
         * as a 32-bit depth plane and a stencil plane, 8 bytes a pixel against
         * D24S8's 4: half the depth traffic of every draw, and the Switch's GPU
         * is short of memory bandwidth (run 106: about half its frame time
         * grows with the pixels drawn). The precision is the Xbox's own 24
         * bits; W-buffered depths (1 - K/w, wbuf_near) lie near 1, where a
         * 32-bit float resolves 2^-24 too, and so does the polygon offset's
         * unit. RECOMP_VKR_DEPTH32=1: the 32-bit float format first, as
         * before. AMD has no D24S8 and keeps D32S8 either way. */
        static const VkFormat d24_first[] = {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        static const VkFormat d32_first[] = {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT};
        const char *e32 = getenv("RECOMP_VKR_DEPTH32");
        const VkFormat *cand = e32 && *e32 == '1' ? d32_first : d24_first;
        int k;
        c->depth_fmt = VK_FORMAT_D32_SFLOAT;
        for (k = 0; k < 2; k++) {
            VkFormatProperties fp;
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
                                              | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;   /* the scene pass samples it */
            vkGetPhysicalDeviceFormatProperties(c->phys, cand[k], &fp);
            if ((fp.optimalTilingFeatures & need) == need) {
                c->depth_fmt = cand[k];
                c->has_stencil = 1;
                break;
            }
        }
        if (!c->has_stencil)
            vk_say("[VKR] no depth-stencil format: stencil ignored\n");
        else
            vk_say("[VKR] depth buffer: %s\n", c->depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT
                    ? "D24S8, the Xbox's own (4 bytes a pixel)" : "D32S8 (32-bit float depth and stencil)");
    }
    if (!getenv("H2VK_NO_OCCLUSION")) {
        /* h2nx: visibility tests (lens flares, glows) as occlusion queries;
         * H2VK_NO_OCCLUSION=1 counts every test as visible, as before. */
        VkQueryPoolCreateInfo oqi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        int k;
        oqi.queryType = VK_QUERY_TYPE_OCCLUSION; oqi.queryCount = VKR_OQ_MAX;
        c->zp_rep = (struct VkrZRep *)calloc(VKR_ZP_REPS, sizeof *c->zp_rep);
        c->oq_on = c->zp_rep != NULL;
        for (k = 0; c->oq_on && k < VKR_FRAMES; k++)
            if (vkCreateQueryPool(c->dev, &oqi, NULL, &c->fr[k].oq) != VK_SUCCESS)
                c->oq_on = 0;
        vk_say("[VKR] visibility tests: %s\n", !c->oq_on ? "off (every test counts as visible)"
                : c->oq_precise ? "occlusion queries, pixel counts" : "occlusion queries, any/none only");
    }
    {
        /* RECOMP_MSAA=0/2/4/8 (default 4): multisampled edges, at most what
         * the GPU offers for colour, depth and stencil together. */
        VkPhysicalDeviceProperties pp;
        const char *e = getenv("RECOMP_MSAA");
        int want = e && *e ? atoi(e) : 4;
        VkSampleCountFlags ok;
        vkGetPhysicalDeviceProperties(c->phys, &pp);
        ok = pp.limits.framebufferColorSampleCounts & pp.limits.framebufferDepthSampleCounts
           & (c->has_stencil ? pp.limits.framebufferStencilSampleCounts : ~0u);
        c->samples = VK_SAMPLE_COUNT_1_BIT;
        for (int n = 8; n > 1; n >>= 1)
            if (want >= n && (ok & (VkSampleCountFlags)n)) {
                c->samples = (VkSampleCountFlagBits)n;
                break;
            }
        vk_say("[VKR] MSAA %ux%s\n", (unsigned)c->samples,
                c->samples == VK_SAMPLE_COUNT_1_BIT ? " (off)" : "");
    }
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->freed, NULL);
    use_frame(c, 0);
    if (!make_layout(c)) goto fail;
    crt_config(c);
    if (c->crt && !make_crt(c))
        c->crt = 0;
    scene_config(c);
    if (c->scene && !make_scene(c))
        c->scene = 0;
    {
        /* the boost pass's edge blur reads a copy of the frame (sc_in) */
        const char *e = getenv("SSX3NX_BOOST_LINES");
        c->sl_want = e && *e && *e != '0';
        c->sl_noblur = e && *e == '2';      /* 2 = speed lines only: no frame copy, no blur */
        /* SSX3NX_BOOST_BLUR_HALF (default 1): the blur reads a half-size
         * copy made by one filtered blit -- a quarter of the copy's bytes and
         * of the taps' reads, and a blur hides the resolution. 0 = full size. */
        e = getenv("SSX3NX_BOOST_BLUR_HALF");
        if (!(e && *e == '0')) {
            VkFormatProperties fp;
            VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT
                                      | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            vkGetPhysicalDeviceFormatProperties(c->phys, VK_FORMAT_B8G8R8A8_UNORM, &fp);
            c->sl_half_ok = (fp.optimalTilingFeatures & need) == need;
        }
    }
    /* Rider tags: the motion blur leaves riders sharp by them;
     * RECOMP_MBLUR_TAGS=0 off (then only the near distance does) */
    {
        const char *e = getenv("RECOMP_MBLUR_TAGS");
        c->tags = c->scene && c->dual_src && !(e && *e == '0');
        if (c->scene)
            vk_say("[VKR] rider tags %s\n", c->tags ? "on" : c->dual_src ? "off" : "off (no dualSrcBlend)");
    }
#if defined(__SWITCH__)
    vk_say("[VKR] presentation: %s\n", c->present
            ? "Vulkan swapchain from the first frame (RECOMP_VK_PRESENT=0: read back for the CPU presenter)"
            : "frames read back for the CPU presenter");
#endif
    return c;
fail:
    vk_say("[VKR] init failed\n");
    free(c);
    return NULL;
}

static void tex_one_free(VkrContext *c, VkrTex *t)
{
    if (t && t->one)
        vkDestroyImageView(c->dev, t->one, NULL);
    if (t)
        t->one = VK_NULL_HANDLE;
}

static void free_target(VkrContext *c)
{
    int f;
    if (!c->color && !c->depth) return; /* XboxNX: the colour may have been taken (vkr_set_display_xy) */
    wait_all_free(c);
    vkDeviceWaitIdle(c->dev);
    tex_one_free(c, &c->main_one);
    vkDestroyImageView(c->dev, c->color_view, NULL);
    vkDestroyImageView(c->dev, c->depth_view, NULL);
    vkDestroyImageView(c->dev, c->depth_sview, NULL);
    vkDestroyImage(c->dev, c->color, NULL);
    vkDestroyImage(c->dev, c->depth, NULL);
    vkFreeMemory(c->dev, c->color_mem, NULL);
    vkFreeMemory(c->dev, c->depth_mem, NULL);
    for (f = 0; f < VKR_FRAMES; f++) {
        vkDestroyBuffer(c->dev, c->fr[f].rb, NULL);
        vkFreeMemory(c->dev, c->fr[f].rb_mem, NULL);
        if (c->fr[f].rbh) {
            vkDestroyBuffer(c->dev, c->fr[f].rbh, NULL);
            vkFreeMemory(c->dev, c->fr[f].rbh_mem, NULL);
            c->fr[f].rbh = VK_NULL_HANDLE;
        }
    }
    if (c->down) {
        vkDestroyImageView(c->dev, c->down_view, NULL);
        vkDestroyImage(c->dev, c->down, NULL);
        vkFreeMemory(c->dev, c->down_mem, NULL);
        c->down = VK_NULL_HANDLE;
    }
    if (c->crt_in) {
        vkDestroyImageView(c->dev, c->crt_in_view, NULL);
        vkDestroyImage(c->dev, c->crt_in, NULL);
        vkFreeMemory(c->dev, c->crt_in_mem, NULL);
        vkDestroyImageView(c->dev, c->crt_out_view, NULL);
        vkDestroyImage(c->dev, c->crt_out, NULL);
        vkFreeMemory(c->dev, c->crt_out_mem, NULL);
        c->crt_in = c->crt_out = VK_NULL_HANDLE;
    }
    if (c->resolved) {
        vkDestroyImageView(c->dev, c->resolved_view, NULL);
        vkDestroyImage(c->dev, c->resolved, NULL);
        vkFreeMemory(c->dev, c->resolved_mem, NULL);
        c->resolved = VK_NULL_HANDLE;
    }
    if (c->sl_half) {
        vkDestroyImageView(c->dev, c->sl_half_view, NULL);
        vkDestroyImage(c->dev, c->sl_half, NULL);
        vkFreeMemory(c->dev, c->sl_half_mem, NULL);
        c->sl_half = VK_NULL_HANDLE;
    }
    if (c->sc_in) {
        vkDestroyImageView(c->dev, c->sc_in_view, NULL);
        vkDestroyImage(c->dev, c->sc_in, NULL);
        vkFreeMemory(c->dev, c->sc_in_mem, NULL);
        c->sc_in = VK_NULL_HANDLE;
    }
    c->color = c->depth = VK_NULL_HANDLE;
}

/* XboxNX v0.20.56: anisotropic filtering on or off, between frames; whether it is on */
void vkr_set_filter(VkrContext *c, const float f[4])
{
    memcpy(c->pr_filter, f, sizeof c->pr_filter);
}

int vkr_set_aniso(VkrContext *c, int on)
{
    if (c && c->aniso_max > 1.0f)
        c->aniso = on ? c->aniso_max : 1.0f;
    return c && c->aniso > 1.0f;
}

void vkr_info(VkrContext *c, uint32_t *w, uint32_t *h, uint32_t *msaa, uint64_t *tex_bytes)
{
    *w = c->sw;
    *h = c->sh;
    *msaa = (uint32_t)c->main.samples;
    *tex_bytes = c->tex_bytes;
}

void vkr_tex_purge(VkrContext *c)
{
    c->purge_req = 1;
}

uint32_t vkr_tex_generation(VkrContext *c)
{
    return c->tex_gen;
}

/* Texture memory, carved from 32 MB blocks instead of one device allocation
 * per texture. On the Switch an allocation is several calls into the GPU
 * driver's service, and a level streaming in a new area creates dozens of
 * textures in one frame (run 24: up to 48), each its own allocation, on the
 * executor's thread. A block keeps a free list sorted by offset (first fit,
 * neighbours merged on free); textures bigger than an eighth of a block get
 * their own allocation as before. Freed ranges are reused at once: textures
 * are only freed when nothing in flight reads them (tex_evict_old's age,
 * tex_free_all after the device is idle). A block left empty is given back
 * unless it is its memory type's last. RECOMP_VKR_TEX_POOL=0: one allocation
 * per texture, as before. */
#define VKR_BLOCK_BYTES (32ull << 20)
struct VkrRange { VkDeviceSize off, size; };
struct VkrBlock {
    VkDeviceMemory mem;             /* VK_NULL_HANDLE: slot unused */
    uint32_t type, live;
    struct VkrRange *free;          /* sorted by offset */
    uint32_t nfree, capfree;
};

static int block_take(struct VkrBlock *b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize *at)
{
    uint32_t i;
    if (!align)
        align = 1;
    for (i = 0; i < b->nfree; i++) {
        struct VkrRange r = b->free[i];
        VkDeviceSize a = (r.off + align - 1) / align * align;
        if (a + size > r.off + r.size)
            continue;
        /* [r.off, a) stays free in place; [a + size, end) after it */
        VkDeviceSize tail_off = a + size, tail = r.off + r.size - tail_off;
        if (a > r.off) {
            b->free[i].size = a - r.off;
            if (tail) {
                if (b->nfree == b->capfree) {
                    uint32_t cap = b->capfree ? b->capfree * 2 : 16;
                    struct VkrRange *nf = (struct VkrRange *)realloc(b->free, cap * sizeof *nf);
                    if (!nf)
                        return 0;
                    b->free = nf; b->capfree = cap;
                }
                memmove(b->free + i + 2, b->free + i + 1, (b->nfree - i - 1) * sizeof *b->free);
                b->free[i + 1].off = tail_off; b->free[i + 1].size = tail;
                b->nfree++;
            }
        } else if (tail) {
            b->free[i].off = tail_off; b->free[i].size = tail;
        } else {
            memmove(b->free + i, b->free + i + 1, (b->nfree - i - 1) * sizeof *b->free);
            b->nfree--;
        }
        *at = a;
        b->live++;
        return 1;
    }
    return 0;
}

static void block_give(struct VkrBlock *b, VkDeviceSize off, VkDeviceSize size)
{
    uint32_t i = 0, lo = 0, hi = b->nfree;
    while (lo < hi) {                       /* first range after off */
        uint32_t mid = (lo + hi) / 2;
        if (b->free[mid].off < off) lo = mid + 1; else hi = mid;
    }
    i = lo;
    b->live--;
    if (i > 0 && b->free[i - 1].off + b->free[i - 1].size == off) {
        b->free[i - 1].size += size;        /* joins the one before */
        if (i < b->nfree && off + size == b->free[i].off) {
            b->free[i - 1].size += b->free[i].size;
            memmove(b->free + i, b->free + i + 1, (b->nfree - i - 1) * sizeof *b->free);
            b->nfree--;
        }
        return;
    }
    if (i < b->nfree && off + size == b->free[i].off) {
        b->free[i].off = off; b->free[i].size += size;
        return;
    }
    if (b->nfree == b->capfree) {
        uint32_t cap = b->capfree ? b->capfree * 2 : 16;
        struct VkrRange *nf = (struct VkrRange *)realloc(b->free, cap * sizeof *nf);
        if (!nf)
            return;                         /* the range is lost to the pool, not reused */
        b->free = nf; b->capfree = cap;
    }
    memmove(b->free + i + 1, b->free + i, (b->nfree - i) * sizeof *b->free);
    b->free[i].off = off; b->free[i].size = size;
    b->nfree++;
}

static int tex_pool_on(VkrContext *c)
{
    if (c->tex_pool < 0) {
        const char *e = getenv("RECOMP_VKR_TEX_POOL");
        c->tex_pool = !(e && *e == '0');
        vk_say("[VKR] texture memory %s\n", c->tex_pool
                ? "from 32 MB blocks (RECOMP_VKR_TEX_POOL=0: one allocation per texture)"
                : "one allocation per texture (RECOMP_VKR_TEX_POOL=0)");
    }
    return c->tex_pool;
}

/* Memory for image t->img, bound. 0 on failure (the image is left to the caller). */
static int tex_mem_alloc(VkrContext *c, VkrTex *t)
{
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    int m;
    uint32_t i, type;

    vkGetImageMemoryRequirements(c->dev, t->img, &mr);
    m = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    type = (uint32_t)(m < 0 ? 0 : m);
    t->block = -1;
    if (tex_pool_on(c) && mr.size <= VKR_BLOCK_BYTES / 8) {
        VkDeviceSize at;
        int spare = -1;
        for (i = 0; i < c->nblocks; i++) {
            struct VkrBlock *b = &c->blocks[i];
            if (!b->mem) {
                if (spare < 0) spare = (int)i;
                continue;
            }
            if (b->type == type && block_take(b, mr.size, mr.alignment, &at))
                break;
        }
        if (i == c->nblocks) {                  /* a new block */
            struct VkrBlock nb = {0};
            ai.allocationSize = VKR_BLOCK_BYTES; ai.memoryTypeIndex = type;
            if (vkAllocateMemory(c->dev, &ai, NULL, &nb.mem) == VK_SUCCESS) {
                nb.type = type;
                nb.free = (struct VkrRange *)malloc(16 * sizeof *nb.free);
                nb.capfree = nb.free ? 16 : 0;
                if (nb.free) {
                    nb.free[0].off = 0; nb.free[0].size = VKR_BLOCK_BYTES; nb.nfree = 1;
                }
                if (spare < 0) {
                    struct VkrBlock *nbs = (struct VkrBlock *)realloc(c->blocks, (c->nblocks + 1) * sizeof *nbs);
                    if (nbs) {
                        c->blocks = nbs;
                        memset(&nbs[c->nblocks], 0, sizeof *nbs);   /* an unused slot until filled */
                        spare = (int)c->nblocks++;
                    }
                }
                if (spare >= 0 && nb.free && block_take(&nb, mr.size, mr.alignment, &at)) {
                    c->blocks[spare] = nb;
                    i = (uint32_t)spare;
                    c->pool_blocks_made++;
                } else {
                    vkFreeMemory(c->dev, nb.mem, NULL);
                    free(nb.free);
                }
            }
        }
        if (i < c->nblocks && c->blocks[i].mem) {
            if (vkBindImageMemory(c->dev, t->img, c->blocks[i].mem, at) == VK_SUCCESS) {
                t->block = (int32_t)i; t->mem = c->blocks[i].mem;
                t->mem_off = at; t->mem_size = mr.size;
                c->pool_allocs++;
                return 1;
            }
            block_give(&c->blocks[i], at, mr.size);
        }
    }
    ai.allocationSize = mr.size; ai.memoryTypeIndex = type;
    if (vkAllocateMemory(c->dev, &ai, NULL, &t->mem) != VK_SUCCESS)
        return 0;
    if (vkBindImageMemory(c->dev, t->img, t->mem, 0) != VK_SUCCESS) {
        vkFreeMemory(c->dev, t->mem, NULL);
        return 0;
    }
    return 1;
}

/* After its image is destroyed: t's memory back to its block, or freed. */
static void tex_mem_free(VkrContext *c, VkrTex *t, int keep_empty)
{
    struct VkrBlock *b;
    uint32_t i, others = 0;
    if (t->block < 0) {
        vkFreeMemory(c->dev, t->mem, NULL);
        return;
    }
    b = &c->blocks[t->block];
    block_give(b, t->mem_off, t->mem_size);
    if (b->live || keep_empty)
        return;
    for (i = 0; i < c->nblocks; i++)
        if (c->blocks[i].mem && i != (uint32_t)t->block && c->blocks[i].type == b->type)
            others++;
    if (!others)
        return;                             /* its type's last block stays */
    vkFreeMemory(c->dev, b->mem, NULL);
    free(b->free);
    memset(b, 0, sizeof *b);
}

static void tex_pool_free(VkrContext *c)
{
    uint32_t i;
    for (i = 0; i < c->nblocks; i++)
        if (c->blocks[i].mem) {
            vkFreeMemory(c->dev, c->blocks[i].mem, NULL);
            free(c->blocks[i].free);
        }
    free(c->blocks);
    c->blocks = NULL; c->nblocks = 0;
}

static void tex_free_all(VkrContext *c)
{
    c->img_gen++;
    c->tex_gen++;
    uint32_t i;
    for (i = 0; i < c->ntexs; i++) {
        VkrTex *t = c->texs[i];
        vkDestroyImageView(c->dev, t->view, NULL);
        vkDestroyImage(c->dev, t->img, NULL);
        tex_mem_free(c, t, 1);
        free(t);
    }
    free(c->texs);
    c->texs = NULL; c->ntexs = c->captexs = 0; c->tex_bytes = 0; c->white = NULL; c->white_cube = NULL; c->white_vol = NULL;
    free(c->hidx);
    c->hidx = NULL; c->hcap = 0;
}

static uint32_t tex_slot(uint64_t key, uint32_t cap)
{
    key ^= key >> 33; key *= 0xff51afd7ed558ccdull; key ^= key >> 33;
    return (uint32_t)key & (cap - 1);
}

/* (Re)build the key index for the current texs. */
static int tex_rehash(VkrContext *c)
{
    uint32_t cap = 1024, i;
    while (cap < c->ntexs * 2 + 2)
        cap <<= 1;
    free(c->hidx);
    c->hidx = (int32_t *)malloc(cap * sizeof *c->hidx);
    if (!c->hidx) { c->hcap = 0; return 0; }
    c->hcap = cap;
    for (i = 0; i < cap; i++)
        c->hidx[i] = -1;
    for (i = 0; i < c->ntexs; i++) {
        uint32_t h = tex_slot(c->texs[i]->key, cap);
        while (c->hidx[h] >= 0)
            h = (h + 1) & (cap - 1);
        c->hidx[h] = (int32_t)i;
    }
    return 1;
}

static void tex_free_one(VkrContext *c, VkrTex *t)
{
    c->img_gen++;
    vkDestroyImageView(c->dev, t->view, NULL);
    vkDestroyImage(c->dev, t->img, NULL);
    tex_mem_free(c, t, 0);
    c->tex_bytes -= t->bytes;
    free(t);
}

/* Textures not used for `age` flips: certainly not in flight (two frames
 * at most), and very likely dead -- a texture whose content changes every
 * frame gets a new key each time. Freed, the index rebuilt, and the
 * generation bumped so the backend drops the pointers it keeps. */
static void tex_evict_old(VkrContext *c, uint32_t age)
{
    uint32_t i, k = 0, freed = 0;
    for (i = 0; i < c->ntexs; i++) {
        VkrTex *t = c->texs[i];
        if (t != c->white && t != c->white_cube && t != c->white_vol && c->flip_serial - t->last_use > age) {
            tex_free_one(c, t);
            freed++;
        } else
            c->texs[k++] = t;
    }
    if (!freed)
        return;
    c->ntexs = k;
    c->tex_gen++;
    tex_rehash(c);
}

static void zeta_release(VkrContext *c);
/* what vkr_zeta_tex made for a depth buffer */
static void zeta_tex_free(VkrContext *c, struct VkrZeta *z)
{
    for (int i = 0; i < ZT_N; i++)
        if (z->tex[i]) {
            vkDestroyImageView(c->dev, z->tex[i]->view, NULL);
            free(z->tex[i]);
            z->tex[i] = NULL;
        }
    vkDestroyImageView(c->dev, z->zview, NULL);
    vkDestroyImageView(c->dev, z->sview, NULL);
    vkDestroyImageView(c->dev, z->cview, NULL);
    vkDestroyImage(c->dev, z->ci, NULL);
    vkFreeMemory(c->dev, z->cmem, NULL);
    z->zview = z->sview = z->cview = VK_NULL_HANDLE;
    z->ci = VK_NULL_HANDLE;
    z->cmem = VK_NULL_HANDLE;
}

static void off_tex8_free(VkrContext *c, struct VkrOff *o)
{
    for (int k = 0; k < 6; k++) {
        if (o->tex8[k])
            vkDestroyImageView(c->dev, o->tex8[k]->view, NULL);
        free(o->tex8[k]);
        o->tex8[k] = NULL;
    }
}

static void cubo_free(VkrContext *c, struct VkrCubo *q)
{
    if (!q->tex)
        return;
    vkDestroyImageView(c->dev, q->view, NULL);
    vkDestroyImage(c->dev, q->img, NULL);
    vkFreeMemory(c->dev, q->mem, NULL);
    free(q->tex);
    memset(q, 0, sizeof *q);
}

void vkr_destroy(VkrContext *c)
{
    if (!c) return;
    if (c->warm_started) {              /* h2nx: the warm-up thread stops between pipelines */
        __atomic_store_n(&c->warm_quit, 1, __ATOMIC_RELEASE);
        /* XboxNX: joined, not only done: on the Switch a thread's stack goes
         * back to the heap when it is joined, and the homebrew menu that
         * loads next uses that same heap. */
        if (c->warm_join)
            pthread_join(c->warm_th, NULL);
    }
    vkr_offscreen_done(c);              /* XboxNX: else free_target frees another target's images */
    zeta_release(c);
    free_target(c);
    vkDeviceWaitIdle(c->dev);
    for (int i = 0; i < c->nzeta; i++) {
        zeta_tex_free(c, &c->zeta[i]);
        vkDestroyImageView(c->dev, c->zeta[i].view, NULL);
        vkDestroyImage(c->dev, c->zeta[i].img, NULL);
        vkFreeMemory(c->dev, c->zeta[i].mem, NULL);
    }
    c->nzeta = 0;
    /* XboxNX v0.20.15: the offscreen targets and the copies were left: GPU
     * memory still mapped when the homebrew menu loaded next. */
    for (int i = 0; i < c->noff; i++) {
        vkDestroyImageView(c->dev, c->off[i].color_view, NULL);
        vkDestroyImage(c->dev, c->off[i].color, NULL);
        vkFreeMemory(c->dev, c->off[i].color_mem, NULL);
        vkDestroyImageView(c->dev, c->off[i].depth_view, NULL);
        vkDestroyImage(c->dev, c->off[i].depth, NULL);
        vkFreeMemory(c->dev, c->off[i].depth_mem, NULL);
        tex_one_free(c, c->off[i].tex);
        free(c->off[i].tex);
        off_tex8_free(c, &c->off[i]);
    }
    c->noff = 0;
    for (int i = 0; i < 8; i++)
        if (c->ocopy[i].tex) {
            vkDestroyImageView(c->dev, c->ocopy[i].view, NULL);
            vkDestroyImage(c->dev, c->ocopy[i].img, NULL);
            vkFreeMemory(c->dev, c->ocopy[i].mem, NULL);
            tex_one_free(c, c->ocopy[i].tex);
            free(c->ocopy[i].tex);
        }
    for (int i = 0; i < 4; i++)
        cubo_free(c, &c->cubo[i]);
    tex_one_free(c, c->mcopy_tex);
    tex_one_free(c, &c->main_one);
    if (c->mcopy) {
        vkDestroyImageView(c->dev, c->mcopy_view, NULL);
        vkDestroyImage(c->dev, c->mcopy, NULL);
        vkFreeMemory(c->dev, c->mcopy_mem, NULL);
    }
    free(c->mcopy_tex);
    tex_free_all(c);
    tex_pool_free(c);
    if (c->pj_started) {
        pthread_mutex_lock(&c->pj_lock);
        c->pj_quit = 1;
        pthread_cond_broadcast(&c->pj_cond);
        while (!c->pj_done)
            pthread_cond_wait(&c->pj_cond, &c->pj_lock);
        pthread_mutex_unlock(&c->pj_lock);
        pthread_join(c->pj_th, NULL);
        if (c->pj_two)
            pthread_join(c->pj_th2, NULL);
    }
    pcache_save(c, 1);
    if (s_pcache_ctx == c)
        s_pcache_ctx = NULL;
    if (c->pcache)
        vkDestroyPipelineCache(c->dev, c->pcache, NULL);
    for (int i = 0; i < PCACHE_DMAX; i++)
        if (c->pdelta[i].h)
            vkDestroyPipelineCache(c->dev, c->pdelta[i].h, NULL);
    for (int i = 0; i < c->npipes; i++) {
        if (c->pipes[i]->pipe)
            vkDestroyPipeline(c->dev, c->pipes[i]->pipe, NULL);
        else if (c->pipes[i]->built)    /* XboxNX: compiled ahead and never drawn with */
            vkDestroyPipeline(c->dev, c->pipes[i]->built, NULL);
        free(c->pipes[i]);
    }
    free(c->pipes);
    for (int i = 0; i < c->nsamplers; i++)
        vkDestroySampler(c->dev, c->samplers[i].s, NULL);
    vkDestroyShaderModule(c->dev, c->vs, NULL);
    vkDestroyShaderModule(c->dev, c->fs, NULL);
    vkDestroyShaderModule(c->dev, c->fs_wdepth, NULL);
    vkDestroyShaderModule(c->dev, c->vs_vsh, NULL);
    vkDestroyShaderModule(c->dev, c->vs_vsh_open, NULL);
    for (int i = 0; i < dyn_n(); i++)
        if (c->vs_prog[i]) vkDestroyShaderModule(c->dev, c->vs_prog[i], NULL);
    s_dyn_n = 0;
    vkDestroyPipelineLayout(c->dev, c->layout, NULL);
    vkDestroyDescriptorSetLayout(c->dev, c->dsl, NULL);
    if (c->crt_pipe) vkDestroyPipeline(c->dev, c->crt_pipe, NULL);
    if (c->crt_samp) vkDestroySampler(c->dev, c->crt_samp, NULL);
    if (c->crt_layout) vkDestroyPipelineLayout(c->dev, c->crt_layout, NULL);
    if (c->crt_dsl) vkDestroyDescriptorSetLayout(c->dev, c->crt_dsl, NULL);
    if (c->crt_vs) vkDestroyShaderModule(c->dev, c->crt_vs, NULL);
    if (c->crt_fs) vkDestroyShaderModule(c->dev, c->crt_fs, NULL);
    for (int i = 0; i < 2; i++)
        if (c->fs_tags[i]) vkDestroyShaderModule(c->dev, c->fs_tags[i], NULL);
    for (int i = 0; i < 2; i++)
        if (c->fs_sbump[i]) vkDestroyShaderModule(c->dev, c->fs_sbump[i], NULL);
    for (int i = 0; i < 3; i++)
        if (c->fs_vol[i]) vkDestroyShaderModule(c->dev, c->fs_vol[i], NULL);
    if (c->fs_spec) {
        for (uint32_t i = 0; i < SPEC_FRAG_N; i++)
            if (c->fs_spec[i]) vkDestroyShaderModule(c->dev, c->fs_spec[i], NULL);
        free(c->fs_spec);
        c->fs_spec = NULL;
    }
    vkDestroyPipeline(c->dev, c->zt_pipe, NULL);
    vkDestroyPipelineLayout(c->dev, c->zt_layout, NULL);
    vkDestroyDescriptorSetLayout(c->dev, c->zt_dsl, NULL);
    vkDestroySampler(c->dev, c->zt_near, NULL);
    if (c->sc_pipe) vkDestroyPipeline(c->dev, c->sc_pipe, NULL);
    if (c->sc_layout) vkDestroyPipelineLayout(c->dev, c->sc_layout, NULL);
    if (c->sc_dsl) vkDestroyDescriptorSetLayout(c->dev, c->sc_dsl, NULL);
    if (c->sc_near) vkDestroySampler(c->dev, c->sc_near, NULL);
    if (c->sc_lin) vkDestroySampler(c->dev, c->sc_lin, NULL);
    if (c->sc_fs) vkDestroyShaderModule(c->dev, c->sc_fs, NULL);
    if (c->sl_pipe) vkDestroyPipeline(c->dev, c->sl_pipe, NULL);
    if (c->sl_layout) vkDestroyPipelineLayout(c->dev, c->sl_layout, NULL);
    if (c->sl_dsl) vkDestroyDescriptorSetLayout(c->dev, c->sl_dsl, NULL);
    if (c->sl_lin) vkDestroySampler(c->dev, c->sl_lin, NULL);
    for (int i = 0; i < VKR_FRAMES; i++) {
        vkDestroyBuffer(c->dev, c->fr[i].buf, NULL);
        vkFreeMemory(c->dev, c->fr[i].buf_mem, NULL);
        free(c->fr[i].vc);
        free(c->fr[i].vi);
        vkDestroyFence(c->dev, c->fr[i].fence, NULL);
        if (c->fr[i].pfence) vkDestroyFence(c->dev, c->fr[i].pfence, NULL);
    }
    vkDestroyCommandPool(c->dev, c->pool, NULL);
    for (int i = 0; i < VKR_FRAMES; i++) {
        if (c->fr[i].oq) vkDestroyQueryPool(c->dev, c->fr[i].oq, NULL);
        if (c->fr[i].qp) vkDestroyQueryPool(c->dev, c->fr[i].qp, NULL);
        if (c->gt.qp[i]) vkDestroyQueryPool(c->dev, c->gt.qp[i], NULL);
    }
    mem_free_rest(c->dev);
#if defined(__SWITCH__)
    pr_destroy_swap(c);
    if (c->surf) vkDestroySurfaceKHR(c->inst, c->surf, NULL);
    c->surf = VK_NULL_HANDLE;
#endif
    vkDestroyDevice(c->dev, NULL);
    dbg_stop(c);
    vkDestroyInstance(c->inst, NULL);
    free(c);
}

static void end_pass(VkrContext *c);

/* h2nx: a new texture's copy and its layout changes go to the frame's
 * upload command buffer, which is submitted ahead of the frame's own in the
 * same batch, instead of into the frame: there each upload ended the render
 * pass (copies are not allowed inside one), drained the GPU at two barriers
 * and made the next draw begin the pass again, loading colour, depth and
 * stencil back from memory. Cheap on a desktop; on the Switch the slow frames
 * in streaming areas spent ~100 ms of GPU each, mostly around such breaks.
 * A new texture is not read by anything recorded before it, so moving its
 * upload ahead keeps the order that matters. vkr_tex_update (a texture's
 * contents replaced, which earlier draws must still see) stays in the frame.
 * RECOMP_VKR_UPLOAD_INLINE=1: every upload in the frame, as before. */
static int upload_cb_on(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("RECOMP_VKR_UPLOAD_INLINE") == NULL;
    return on;
}

/* After begin_cmd: points c->cmd at the upload buffer (returns the frame's
 * buffer to give back to upload_end), or ends the pass and returns NULL. */
static VkCommandBuffer upload_begin(VkrContext *c)
{
    VkrFrame *fr = &c->fr[c->cur];
    VkCommandBuffer main_cmd = c->cmd;
    if (!upload_cb_on() || !fr->ucmd || main_cmd != fr->cmd) {
        end_pass(c);
        return VK_NULL_HANDLE;
    }
    if (!fr->urec) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkResetCommandBuffer(fr->ucmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(fr->ucmd, &bi) != VK_SUCCESS) {
            end_pass(c);
            return VK_NULL_HANDLE;
        }
        fr->urec = 1;
    }
    fr->nup++;
    c->cmd = fr->ucmd;
    return main_cmd;
}

static void upload_end(VkrContext *c, VkCommandBuffer main_cmd)
{
    if (main_cmd)
        c->cmd = main_cmd;
}

/* The command buffers to submit for frame slot `slot`, uploads first. */
static uint32_t submit_list(VkrContext *c, int slot, VkCommandBuffer main_cmd, VkCommandBuffer out[2])
{
    VkrFrame *fr = &c->fr[slot];
    uint32_t n = 0;
    if (fr->urec) {
        fr->urec = 0;
        if (vkEndCommandBuffer(fr->ucmd) == VK_SUCCESS)
            out[n++] = fr->ucmd;
    }
    out[n++] = main_cmd;
    return n;
}

/* Submit what has been recorded and wait for it. Texture uploads are in
 * there: dropping the commands left those textures without content, and
 * they stayed cached that way (magenta HUD in races after a resize). */
static int flush_wait(VkrContext *c)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (!c->recording) return 1;
    end_pass(c);
    CK(vkEndCommandBuffer(c->cmd));
    c->recording = 0;
    {
        VkCommandBuffer list[2];
        si.commandBufferCount = submit_list(c, c->cur, c->cmd, list); si.pCommandBuffers = list;
        CK(vkQueueSubmit(c->queue, 1, &si, c->fence));
    }
    CK(vkWaitForFences(c->dev, 1, &c->fence, VK_TRUE, UINT64_MAX));
    c->buf_used = 0;
    c->up_tex = c->up_hd = c->up_draw = 0;
    c->up_full_said = 0;
    c->upload_serial++;
    c->work = 0;
    return 1;
}

/* XboxNX v0.20.20: a frame goes to the GPU at its flip. Loading a level, Conker
 * bakes its light maps with 85000 draws and no flip: one submit of 128 MB of
 * commands, that filled the vertex buffer (draws lost) and that the Switch's
 * driver could not pass on ("native submission pressure", then the device lost
 * and a black screen from there on). A frame that large goes in parts: this one
 * is submitted, and the recording goes on in the next slot, which is waited for
 * if the GPU still has it. The caller releases the frames it was reading first
 * (a slot not released would never be free). 0: could not. */
int vkr_heavy(const VkrContext *c, uint32_t work)
{
    return c->recording && (c->work >= work || c->buf_used > VKR_BUF_BYTES / 4 * 3);
}

static void gt_end(VkrContext *c);
static int begin_cmd(VkrContext *c);
int vkr_split(VkrContext *c)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VkCommandBuffer list[2];
    int slot = c->cur;
    if (!c->recording)
        return 1;
    end_pass(c);
    gt_end(c);
    CK(vkEndCommandBuffer(c->cmd));
    c->recording = 0;
    si.commandBufferCount = submit_list(c, slot, c->cmd, list); si.pCommandBuffers = list;
    CK(perf_submit(c->queue, &si, c->fence));
    c->fr[slot].split = 1;
    use_frame(c, (slot + 1) % VKR_FRAMES);
    c->fr[c->cur].qreset = 0;
    c->buf_used = 0;
    c->up_tex = c->up_hd = c->up_draw = 0;
    c->up_full_said = 0;
    c->upload_serial++;
    c->work = 0;
    return begin_cmd(c);                /* at once: a target may be in use, and leaving it records */
}

void vkr_offscreen_done(VkrContext *c);
static void zeta_release(VkrContext *c);

/* h2nx: the main target's depth range, the target kept (pick_target) */
void vkr_set_main_zmax(VkrContext *c, float zmax)
{
    c->zmax = zmax;
}

static int vkr_retarget(VkrContext *c, uint32_t w, uint32_t h, float zmax);
int vkr_set_target(VkrContext *c, uint32_t w, uint32_t h, float zmax)
{
    c->depth_fresh = 0;
    return vkr_retarget(c, w, h, zmax);
}

static int vkr_retarget(VkrContext *c, uint32_t w, uint32_t h, float zmax)
{
    void *map;
    int f;
    vkr_offscreen_done(c);
    zeta_release(c);                    /* h2nx: free_target frees the own depth only */
    if (c->color && !flush_wait(c))
        return 0;
    free_target(c);
    c->w = w; c->h = h; c->zmax = zmax;
    c->sw = (uint32_t)((float)w * c->scale_x + 0.5f);
    c->sh = (uint32_t)((float)h * c->scale + 0.5f);
    c->sc.offset.x = c->sc.offset.y = 0; c->sc.extent.width = c->sw; c->sc.extent.height = c->sh;
    c->gsc[0] = c->gsc[1] = 0; c->gsc[2] = w; c->gsc[3] = h;
    /* present.frag samples the finished frame (the swapchain path) */
    VkImageUsageFlags pr_use = c->present ? VK_IMAGE_USAGE_SAMPLED_BIT : 0;
    if (!make_image_ms(c, VK_FORMAT_B8G8R8A8_UNORM,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                       | VK_IMAGE_USAGE_TRANSFER_DST_BIT       /* XboxNX: main_carry */
                       | (c->samples == VK_SAMPLE_COUNT_1_BIT ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),   /* always: self_live */
                       VK_IMAGE_ASPECT_COLOR_BIT, &c->color, &c->color_mem, &c->color_view,
                       c->sw, c->sh, 1, c->samples))
        return 0;
    if (!make_image_ms(c, c->depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                       | VK_IMAGE_USAGE_SAMPLED_BIT, ds_aspect(c), &c->depth, &c->depth_mem,
                       &c->depth_view, c->sw, c->sh, 1, c->samples))
        return 0;
    c->main_own_depth = c->depth;       /* h2nx: see vkr_use_zeta */
    c->main_own_depth_view = c->depth_view;
    {
        /* the scene pass samples depth: a depth-only view (a depth+stencil
         * view cannot be sampled); multisampled with MSAA (scene_ms.frag) */
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = c->depth;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = c->depth_fmt;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
        CK(vkCreateImageView(c->dev, &vi, NULL, &c->depth_sview));
    }
    if (c->samples != VK_SAMPLE_COUNT_1_BIT
        && !make_image(c, VK_FORMAT_B8G8R8A8_UNORM,
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | pr_use,
                       VK_IMAGE_ASPECT_COLOR_BIT, &c->resolved, &c->resolved_mem,
                       &c->resolved_view, c->sw, c->sh))
        return 0;
    if ((c->scene || c->sl_want)
        && !make_image(c, VK_FORMAT_B8G8R8A8_UNORM,
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                       | VK_IMAGE_USAGE_SAMPLED_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, &c->sc_in, &c->sc_in_mem, &c->sc_in_view,
                       c->sw, c->sh))
        return 0;
    /* the edge blur's half-size copy of the frame (vkr_speedlines) */
    if (c->sl_want && !c->sl_noblur && c->sl_half_ok && c->sw >= 4 && c->sh >= 4
        && !make_image(c, VK_FORMAT_B8G8R8A8_UNORM,
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, &c->sl_half, &c->sl_half_mem, &c->sl_half_view,
                       c->sw / 2, c->sh / 2))
        c->sl_half = VK_NULL_HANDLE;       /* the full-size copy, as before */
    if ((c->scale != 1.0f || c->scale_x != 1.0f)
        && !make_image(c, VK_FORMAT_B8G8R8A8_UNORM,
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, &c->down, &c->down_mem, &c->down_view, w, h))
        return 0;
    if (c->crt && (c->scale != 1.0f || c->scale_x != 1.0f)) {
        uint32_t m = c->sw > c->sh ? c->sw : c->sh;
        for (c->crt_levels = 1; m > 1; m >>= 1)
            c->crt_levels++;
        if (!make_image_ex(c, VK_FORMAT_B8G8R8A8_UNORM,
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                           | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                           &c->crt_in, &c->crt_in_mem, &c->crt_in_view, c->sw, c->sh, c->crt_levels)
            || !make_image(c, VK_FORMAT_B8G8R8A8_UNORM,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | pr_use,
                           VK_IMAGE_ASPECT_COLOR_BIT, &c->crt_out, &c->crt_out_mem,
                           &c->crt_out_view, c->sw, c->sh))
            return 0;
    } else if (c->crt) {
        static int said;
        if (!said++)
            vk_say("[VKR] CRT needs an internal resolution above the guest's (RECOMP_RES)\n");
    }
    for (f = 0; f < VKR_FRAMES; f++) {
        if (!make_buffer_ex(c, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            &c->fr[f].rb, &c->fr[f].rb_mem, &map, 1, &c->fr[f].rb_noncoherent))
            return 0;
        c->fr[f].rb_map = (uint8_t *)map;
        if (c->scale != 1.0f || c->scale_x != 1.0f) {
            if (!make_buffer_ex(c, (VkDeviceSize)c->sw * c->sh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                &c->fr[f].rbh, &c->fr[f].rbh_mem, &map, 1, &c->fr[f].rbh_noncoherent))
                return 0;
            c->fr[f].rbh_map = (uint8_t *)map;
        }
    }
    if (c->scale != 1.0f || c->scale_x != 1.0f)
        vk_say("[VKR] internal resolution %ux%u (x%.2f/x%.2f of %ux%u)%s\n", c->sw, c->sh,
                c->scale_x, c->scale, w, h, c->squeeze2d != 1.0f ? ", widescreen" : "");
    c->recording = c->in_pass = c->color_valid = 0;
    return 1;
}

/* RECOMP_VKR_GPUPROF: a timestamp once everything recorded so far has run;
 * the difference to the previous one is (about) that draw's GPU time. */
static void gt_end(VkrContext *c)       /* h2nx: the frame's last command */
{
    if (c->gt.on && c->gt.open[c->cur]) {
        vkCmdWriteTimestamp2(c->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, c->gt.qp[c->cur], 1);
        c->gt.open[c->cur] = 0;
        c->gt.used[c->cur] = 1;
    }
}

/* The GPU's time for a frame since the last call, on average (its drawing,
 * and the tube's on top), and the longest drawing; 0 if not known. */
double vkr_gpu_ms(VkrContext *c, double *worst, unsigned *frames)
{
    double ms = c->gt.n ? c->gt.sum / c->gt.n : 0.0;
    if (ms > 0.0 && c->tube.n)
        ms += c->tube.sum / c->tube.n;
    if (worst) *worst = c->gt.worst;
    if (frames) *frames = c->gt.n;
    c->gt.sum = c->gt.worst = c->tube.sum = 0.0;
    c->gt.n = c->tube.n = 0;
    return ms;
}

static void prof_mark(VkrContext *c, const VkrDrawState *st, uint32_t nidx, int vsh)
{
    VkrFrame *fr = &c->fr[c->cur];
    VkrProfDraw *m;
    if (c->prof_thr <= 0 || !fr->qreset || fr->pskip || fr->nq >= VKR_PROF_MAX || (st && c->prof_frame))
        return;
    m = &fr->meta[fr->nq];
    memset(m, 0, sizeof *m);
    if (st) {
        int k;
        m->nidx = nidx; m->topo = st->topology; m->vsh = (uint32_t)vsh;
        m->blend = (uint32_t)st->blend_enable; m->src = st->blend_src; m->dst = st->blend_dst;
        m->eq = st->blend_eq; m->mask = st->write_mask; m->stages = st->u.stage_program;
        m->final0 = st->u.final0; m->alpha = st->alpha_func;
        m->psize = st->point_params ? -1.0f : st->point_size;
        for (k = 0; k < 2; k++)
            if (st->tex[k]) { m->tw[k] = st->tex[k]->w; m->th[k] = st->tex[k]->h; }
        m->scw = c->sc.extent.width; m->sch = c->sc.extent.height;
        m->rtw = c->sw; m->rth = c->sh;
        m->pk = c->pipe_kind;
    }
    vkCmdWriteTimestamp2(c->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, fr->qp, fr->nq);
    fr->nq++;
}

static void prof_report(VkrContext *c, int slot)
{
    VkrFrame *fr = &c->fr[slot];
    static uint64_t ts[VKR_PROF_MAX];
    int top[8], k;
    uint32_t i, n = fr->nq;
    double total;
    if (c->prof_thr <= 0 || n < 2)
        return;
    if (vkGetQueryPoolResults(c->dev, fr->qp, 0, n, n * sizeof ts[0], ts, sizeof ts[0],
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    total = (double)(ts[n - 1] - ts[0]) * c->ts_period / 1e6;
    {
        /* every 120 frames: the GPU frame time's average and maximum */
        static double sum, mx;
        static unsigned nf, passes;
        sum += total; nf++;
        passes += fr->npass;
        if (total > mx) mx = total;
        if (nf == 120) {
            vk_say("[GPUPROF] 120 frames: GPU avg %.2f ms, max %.2f ms, %.1f passes\n",
                    sum / nf, mx, (double)passes / nf);
            sum = mx = 0; nf = passes = 0;
        }
    }
    /* the first 20 slow frames, then one in 30 (the start is all warm-up);
     * with RECOMP_VKR_GPUPROF_EVERY, every slow one timed, up to 400 */
    if (total < c->prof_thr || c->prof_said >= (c->prof_every > 1 ? 80 : 200))
        return;
    if (c->prof_every <= 1 && c->prof_said >= 20 && ++c->prof_slow % 30)
        return;
    c->prof_said++;
    for (k = 0; k < 8; k++) top[k] = -1;
    for (i = 1; i < n; i++) {
        uint64_t d = ts[i] - ts[i - 1];
        for (k = 0; k < 8; k++) {
            if (top[k] < 0 || d > ts[top[k]] - ts[top[k] - 1]) {
                int j;
                for (j = 7; j > k; j--) top[j] = top[j - 1];
                top[k] = (int)i;
                break;
            }
        }
    }
    vk_say("[GPUPROF] frame GPU %.1f ms, %u draws, target %ux%u; top draws:\n",
            total, n - 2, c->sw, c->sh);
    for (k = 0; k < 8 && top[k] > 0; k++) {
        const VkrProfDraw *m = &fr->meta[top[k]];
        vk_say("[GPUPROF]   #%d %.2f ms %s n %u %s blend %u %X/%X eq %X mask %X"
                " stages %05X final0 %08X alpha %X tex %ux%u %ux%u clip %ux%u psize %.1f%s\n",
                top[k], (double)(ts[top[k]] - ts[top[k] - 1]) * c->ts_period / 1e6,
                m->topo == 2 ? "points" : m->topo == 1 ? "lines" : "tris", m->nidx,
                !m->nidx ? "-" : m->vsh ? "vsh" : "cpu", m->blend, m->src, m->dst, m->eq, m->mask,
                m->stages, m->final0, m->alpha, m->tw[0], m->th[0], m->tw[1], m->th[1],
                m->scw, m->sch, m->psize, m->pk ? " INTERPRETED" : "");
    }
    {   /* where the frame's time went: by render target, blended or not */
        struct { uint32_t w, h, n; double ms; } tg[12];
        int ntg = 0, j;
        double blended = 0.0, opaque = 0.0, pts = 0.0, between = 0.0;
        char line[512], *p = line;
        for (i = 1; i < n; i++) {
            const VkrProfDraw *m = &fr->meta[i];
            double d = (double)(ts[i] - ts[i - 1]) * c->ts_period / 1e6;
            if (!m->rtw) {
                between += d;
                continue;
            }
            if (m->topo == 2) pts += d;
            else if (m->blend) blended += d;
            else opaque += d;
            for (j = 0; j < ntg && (tg[j].w != m->rtw || tg[j].h != m->rth); j++)
                ;
            if (j == ntg && ntg < 12) {
                tg[j].w = m->rtw; tg[j].h = m->rth; tg[j].n = 0; tg[j].ms = 0.0;
                ntg++;
            }
            if (j < ntg) {
                tg[j].n++;
                tg[j].ms += d;
            }
        }
        p += snprintf(p, sizeof line, "[GPUPROF]   by target:");
        for (;;) {                                  /* the most time first */
            int b = -1;
            for (j = 0; j < ntg; j++)
                if (tg[j].n && (b < 0 || tg[j].ms > tg[b].ms))
                    b = j;
            if (b < 0 || (size_t)(p - line) > sizeof line - 48)
                break;
            p += snprintf(p, sizeof line - (size_t)(p - line), " %ux%u %.2f ms (%u)",
                          tg[b].w, tg[b].h, tg[b].ms, tg[b].n);
            tg[b].n = 0;
        }
        vk_say("%s | opaque %.2f ms, blended %.2f, points %.2f, between passes %.2f\n",
                line, opaque, blended, pts, between);
    }
}

/* ── h2nx: visibility tests (D3D Begin/EndVisibilityTest) ───────────────
 * The toolkit brackets a test with vkr_zpass(1)/(0), clears the count with
 * vkr_zpass(2) and asks for the report with vkr_zpass_report; the report is
 * written (vkr_zpass_poll) when the frame that drew the test is done, as the
 * NV2A writes it after the draws before it. Until then D3D reads the test as
 * incomplete. Lens flares and glows test how much of their source is visible;
 * with every test answered "visible" the sun's glare showed through walls. */
static void zp_begin_query(VkrContext *c)
{
    if (!c->oq_on || !c->in_pass || c->zp_open)
        return;
    if (c->oq_next >= VKR_OQ_MAX || c->zp_nseg >= VKR_ZP_SEGS) {
        c->zp_over = 1;                         /* answered "visible" */
        return;
    }
    c->zp_open_idx = c->oq_next++;
    vkCmdBeginQuery(c->cmd, c->fr[c->cur].oq, c->zp_open_idx,
                    c->oq_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    c->zp_open = 1;
    /* guest pixels per rendered pixel: the count is the NV2A's, at 640x480 */
    c->zp_open_area = c->sw && c->sh ? (float)c->w * (float)c->h / ((float)c->sw * (float)c->sh) : 1.0f;
}

static void zp_end_query(VkrContext *c)
{
    struct VkrZSeg *g;
    if (!c->zp_open)
        return;
    vkCmdEndQuery(c->cmd, c->fr[c->cur].oq, c->zp_open_idx);
    c->zp_open = 0;
    g = &c->zp_seg[c->zp_nseg++];
    g->slot = c->cur; g->idx = c->zp_open_idx;
    g->serial = c->fr[c->cur].oq_serial; g->area = c->zp_open_area;
}

void vkr_zpass(VkrContext *c, int op)
{
    if (!c || !c->oq_on)
        return;
    if (op == 1) {                              /* begin counting */
        if (!c->zp_active) {
            c->zp_active = 1;
            zp_begin_query(c);                  /* else at the next begin_pass */
        }
    } else if (op == 0) {                       /* end counting */
        c->zp_active = 0;
        zp_end_query(c);
    } else {                                    /* clear the count */
        zp_end_query(c);
        c->zp_nseg = 0;
        c->zp_over = 0;
        if (c->zp_active)
            zp_begin_query(c);
    }
}

int vkr_zpass_report(VkrContext *c, uint32_t va, uint64_t stamp)
{
    struct VkrZRep *r;
    if (!c || !c->oq_on || c->zp_nrep >= VKR_ZP_REPS)
        return 0;                               /* the toolkit answers it now */
    if (c->zp_open) {                           /* asked mid-test: what is drawn so far */
        zp_end_query(c);
        zp_begin_query(c);
    }
    r = &c->zp_rep[c->zp_nrep++];
    r->va = va; r->stamp = stamp; r->t0 = vkr_now_ms();
    r->nseg = c->zp_nseg; r->over = c->zp_over;
    memcpy(r->seg, c->zp_seg, (size_t)c->zp_nseg * sizeof r->seg[0]);
    return 1;
}

/* 1 and the count if report r can be answered; wait_slot: that slot's frame
 * is about to be reused, so wait for it. */
static int zp_try(VkrContext *c, const struct VkrZRep *r, int wait_slot, uint32_t *count)
{
    uint64_t sum = 0;
    int i;
    if (r->over) { *count = 0x10000; return 1; }
    for (i = 0; i < r->nseg; i++) {
        const struct VkrZSeg *g = &r->seg[i];
        VkrFrame *f = &c->fr[g->slot];
        uint64_t v = 0;
        if (f->oq_serial != g->serial) { *count = 0x10000; return 1; }   /* reused unread */
        if (__atomic_load_n(&f->oq_done, __ATOMIC_ACQUIRE) != g->serial) {
            /* Not known to be drawn yet. The executor polls on every pass,
             * and on the Switch each vkGetFenceStatus is two calls to the
             * system's GPU service (nvhost EventWaitAsync and EventSignal):
             * 14% of the executor in run 28 (H2NX_SAMPLE). The flip thread
             * marks oq_done once it has waited for the frame; until then ask
             * at most every 2 ms for each slot. */
            if (g->slot == c->cur && c->recording)
                return 0;                       /* not even submitted */
            if (g->slot != wait_slot) {
                double now;
#if defined(__SWITCH__)
                /* h2nx: not at all on the Switch: the flip thread waits
                 * on every submitted frame's fence and marks oq_done the
                 * moment it signals, so a poll cannot answer sooner. At most
                 * every 2 ms it was still 2.1% of the executor's time in
                 * Cairo (run 42), every one two calls to the GPU service.
                 * RECOMP_ZP_POLL=1: poll as before. */
                static int poll = -1;
                if (poll < 0) {
                    const char *e = getenv("RECOMP_ZP_POLL");
                    poll = e && e[0] == '1';
                }
                if (!poll)
                    return 0;
#endif
                now = vkr_now_ms();
                if (now - f->oq_checked_ms < 2.0)
                    return 0;
                f->oq_checked_ms = now;
                if (vkGetFenceStatus(c->dev, f->fence) != VK_SUCCESS)
                    return 0;                   /* not drawn yet */
            } else if (vkWaitForFences(c->dev, 1, &f->fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
                *count = 0x10000;
                return 1;
            }
            __atomic_store_n(&f->oq_done, g->serial, __ATOMIC_RELEASE);
        }
        if (vkGetQueryPoolResults(c->dev, f->oq, g->idx, 1, sizeof v, &v, sizeof v,
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
            *count = 0x10000;
            return 1;
        }
        sum += (uint64_t)((double)v * g->area + 0.5);
    }
    *count = sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)sum;
    return 1;
}

static void zp_resolve(VkrContext *c, int wait_slot)
{
    int i, n = 0;
    double now = c->zp_nrep ? vkr_now_ms() : 0.0;
    for (i = 0; i < c->zp_nrep; i++) {
        struct VkrZRep *r = &c->zp_rep[i];
        uint32_t count;
        int done = zp_try(c, r, wait_slot, &count);
        /* A title waiting on the frame still being drawn would wait for
         * ever: after 250 ms the test counts as visible, as it did before. */
        if (!done && now - r->t0 > 250.0) {
            count = 0x10000;
            done = 1;
        }
        if (done) {
            if (c->zp_write)
                c->zp_write(r->va, r->stamp, count);
        } else {
            if (n != i)
                c->zp_rep[n] = *r;
            n++;
        }
    }
    c->zp_nrep = n;
}

void vkr_zpass_poll(VkrContext *c, void (*write)(uint32_t va, uint64_t stamp, uint32_t count))
{
    if (!c || !c->oq_on)
        return;
    c->zp_write = write;
    if (c->zp_nrep)
        zp_resolve(c, -1);
}

/* h2nx: timing zones (kernel/recomp_perf.h). Weak: this library links
 * before the toolkit's; kernel_bridge.c pulls the profiler in. */
extern int g_rpz_on __attribute__((weak));
extern unsigned long long rpz_now_h(void) __asm__("rpz_now") __attribute__((weak));
extern void rpz_add_h(int zone, unsigned long long t) __asm__("rpz_add") __attribute__((weak));
#define g_rpz_on (&g_rpz_on && rpz_now_h && g_rpz_on)

static int begin_cmd(VkrContext *c)
{
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    unsigned long long sw0;
    if (c->recording) return 1;
    sw0 = g_rpz_on && c->fr[c->cur].busy ? rpz_now_h() : 0;
    uint64_t p0 = c->fr[c->cur].busy ? perf_ns() : 0;
    if (c->fr[c->cur].split) {              /* XboxNX: only the GPU still has it */
        VkrFrame *fr = &c->fr[c->cur];
        CK(wait_fence_logged(c, fr->fence, "part of a frame", c->cur));
        __atomic_store_n(&fr->oq_done, __atomic_load_n(&fr->oq_serial, __ATOMIC_RELAXED), __ATOMIC_RELEASE);
        fr->split = 0;
    }
    /* The frame's previous use must be rendered and read back. */
    pthread_mutex_lock(&c->lock);
    if (c->fr[c->cur].busy && pace_on()) {
        double t0 = vkr_now_ms(), d;
        while (c->fr[c->cur].busy)
            pthread_cond_wait(&c->freed, &c->lock);
        d = vkr_now_ms() - t0;
        s_pc_slot += d; s_pc_nslot++; pace_max(&s_pc_slot_max, d);
    }
#ifdef _WIN32
    while (c->fr[c->cur].busy)
        pthread_cond_wait(&c->freed, &c->lock);
#else
    {   /* in 2 s steps that say so in the log (see wait_fence_logged) */
        unsigned waited = 0;
        while (c->fr[c->cur].busy) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            if (pthread_cond_timedwait(&c->freed, &c->lock, &ts) == ETIMEDOUT && c->fr[c->cur].busy) {
                waited += 2;
                if (waited <= 10 || waited % 30 == 0)
                    vk_say("[VKR] executor: frame slot %d still in use after %u s"
                            " (not yet read back and released)\n", c->cur, waited);
            }
        }
    }
#endif
    pthread_mutex_unlock(&c->lock);
    if (sw0) rpz_add_h(18, rpz_now_h() - sw0);         /* RPZ_USER1: slot_wait */
    if (p0) g_vkr_perf.wait_ns += perf_ns() - p0;
    if (c->oq_on && c->zp_nrep)                 /* h2nx: reports from this slot's last use */
        zp_resolve(c, c->cur);
    CK(vkResetFences(c->dev, 1, &c->fence));
    CK(vkResetCommandBuffer(c->cmd, 0));
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CK(vkBeginCommandBuffer(c->cmd, &bi));
    c->recording = 1;
    if (!c->gt.tried) {                         /* h2nx: vkr_gpu_ms */
        VkPhysicalDeviceProperties pp;
        VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        int k;
        c->gt.tried = 1;
        vkGetPhysicalDeviceProperties(c->phys, &pp);
        c->gt.period = pp.limits.timestampPeriod;
        c->gt.on = pp.limits.timestampComputeAndGraphics && c->gt.period > 0.0f;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2;
        for (k = 0; k < VKR_FRAMES && c->gt.on; k++)
            if (vkCreateQueryPool(c->dev, &qi, NULL, &c->gt.qp[k]) != VK_SUCCESS)
                c->gt.on = 0;
    }
    if (c->gt.on && !c->gt.open[c->cur]) {
        uint64_t t[2];
        if (c->gt.used[c->cur]
            && vkGetQueryPoolResults(c->dev, c->gt.qp[c->cur], 0, 2, sizeof t, t, sizeof t[0],
                                     VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0]) {
            double ms = (double)(t[1] - t[0]) * (double)c->gt.period / 1e6;
            c->gt.sum += ms;
            g_vkr_perf.gpu_ns += (uint64_t)(ms * 1e6);
            g_vkr_perf.gpu_n++;
            if (ms * 1e3 > g_vkr_perf.gpu_max_us) g_vkr_perf.gpu_max_us = (uint32_t)(ms * 1e3);
            if (ms > c->gt.worst) c->gt.worst = ms;
            c->gt.n++;
        }
        vkCmdResetQueryPool(c->cmd, c->gt.qp[c->cur], 0, 2);
        vkCmdWriteTimestamp2(c->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, c->gt.qp[c->cur], 0);
        c->gt.open[c->cur] = 1;
        c->gt.used[c->cur] = 0;
    }
    if (c->oq_on) {                             /* h2nx: this use's visibility queries */
        vkCmdResetQueryPool(c->cmd, c->fr[c->cur].oq, 0, VKR_OQ_MAX);
        c->fr[c->cur].oq_serial = ++c->oq_serial_ctr;
        c->oq_next = 0;
    }
    if (c->prof_thr > 0 && !c->fr[c->cur].qreset) {
        VkrFrame *pf = &c->fr[c->cur];
        pf->qreset = 1;
        pf->nq = 0;
        pf->npass = 0;
        pf->pskip = c->prof_every > 1 && c->prof_count++ % (unsigned)c->prof_every != 0;
        if (!pf->pskip) {
            vkCmdResetQueryPool(c->cmd, pf->qp, 0, VKR_PROF_MAX);
            prof_mark(c, NULL, 0, -1);
        }
    }
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT,
            c->color_valid ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    barrier(c, c->depth, ds_aspect(c),
            c->color_valid ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    return 1;
}

static void begin_pass(VkrContext *c)
{
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    VkViewport vp = {0, 0, (float)c->sw, (float)c->sh, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {c->sw, c->sh}};   /* render area: the whole target */
    if (c->in_pass) return;
    c->fr[c->cur].npass++;
    g_vkr_perf.passes++;
    c->work += 4;
    if (c->cur_off < 0)
        c->main_gen++;
    ca.imageView = c->color_view;
    ca.imageLayout = c->live ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = c->color_valid ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    da.imageView = c->depth_view; da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    /* h2nx: a shared zeta buffer keeps its contents across colour targets */
    if (c->zeta_cur >= 0) {
        da.loadOp = c->zeta[c->zeta_cur].valid ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        c->zeta[c->zeta_cur].valid = 1;
    } else {
        da.loadOp = c->color_valid && !c->depth_fresh ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        c->depth_fresh = 0;
    }
    da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    da.clearValue.depthStencil.depth = 1.0f;
    ri.renderArea = sc; ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca; ri.pDepthAttachment = &da;
    if (c->has_stencil)
        ri.pStencilAttachment = &da;
    vkCmdBeginRendering(c->cmd, &ri);
    vkCmdSetViewport(c->cmd, 0, 1, &vp);
    vkCmdSetScissor(c->cmd, 0, 1, &c->sc);
    c->in_pass = 1;
    c->color_valid = 1;
    /* A new pass (maybe a new command buffer, after another pipeline layout
     * in the CRT/scene passes): nothing is known to be bound. */
    c->bnd.valid = 0;
    if (c->zp_active)                           /* h2nx: a visibility test goes on here */
        zp_begin_query(c);
}

static void end_pass(VkrContext *c)
{
    if (c->zp_open)                             /* h2nx: a query ends in its pass */
        zp_end_query(c);
    if (c->in_pass) { vkCmdEndRendering(c->cmd); c->in_pass = 0; }
    if (c->live) {                              /* XboxNX: self_live's pass is over */
        c->live = 0;
        barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    }
}

/* XboxNX v0.20.25: a draw that samples the target it draws into, with no copy.
 * Conker does it a thousand times in a frame when a level starts (up to 40 000
 * draws before the first one is shown), and each time the whole 640x480 was
 * copied: 230 us of GPU a time, 7 s in all. The first copies of a frame are
 * still made: a normal frame has six, and a big draw that reads what it is
 * writing wants the picture as it was. From there on the image itself is
 * sampled, after a wait and with the texture cache dropped, as the Xbox reads
 * it: from memory, whatever is there. (By the specification that is a feedback
 * loop, defined only for the pixel being drawn; the ones next to it can come
 * out old or new, like on the Xbox.) RECOMP_VKR_SELF_LIVE=N: after N copies;
 * -1: always copies. NULL: make the copy. */
static VkrTex *self_live(VkrContext *c)
{
    static int from = -2;
    if (from == -2) {
        const char *e = getenv("RECOMP_VKR_SELF_LIVE");
        from = e ? atoi(e) : 24;
    }
    if (c->live_flip != c->flip_serial) {
        c->live_flip = c->flip_serial;
        c->live_n = 0;
    }
    if (from < 0 || c->samples != VK_SAMPLE_COUNT_1_BIT || c->live_n < (uint32_t)from) {
        c->live_n++;
        return NULL;
    }
    if (!c->live_tex && !(c->live_tex = (VkrTex *)calloc(1, sizeof *c->live_tex)))
        return NULL;
    if (c->live && !c->in_pass)                 /* another stage of the same draw */
        return c->live_tex;
    end_pass(c);
    c->live_tex->img = c->color; c->live_tex->view = c->color_view;
    c->live_tex->w = c->sw; c->live_tex->h = c->sh;
    c->live_tex->key = 0x0FF5C3000000000ull;
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_GENERAL,
            target_wait(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT), VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
            | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    c->live = 1;
    g_vkr_perf.live++;
    return c->live_tex;
}

/* h2nx: back to the current target's own depth image (a shared zeta buffer
 * is never the one a target frees). Called where the target changes. */
static void zeta_release(VkrContext *c)
{
    if (c->zeta_cur < 0)
        return;
    end_pass(c);
    if (c->cur_off >= 0) {
        c->depth = c->off[c->cur_off].depth;
        c->depth_view = c->off[c->cur_off].depth_view;
    } else {
        c->depth = c->main_own_depth;
        c->depth_view = c->main_own_depth_view;
    }
    c->zeta_cur = -1;
}

/* h2nx: draw the current target with the depth buffer of guest zeta address
 * `key` (0: the target's own). One image per key, size and sample count. */
int vkr_use_zeta(VkrContext *c, uint32_t key)
{
    struct VkrZeta *z = NULL;
    int i, slot = -1;
    if (!c->color)
        return 0;
    if (!key) {
        zeta_release(c);
        return 1;
    }
    for (i = 0; i < c->nzeta; i++)
        if (c->zeta[i].key == key && c->zeta[i].sw == c->sw && c->zeta[i].sh == c->sh
            && c->zeta[i].samples == c->samples && c->zeta[i].samp == c->zeta_samp) {
            slot = i;
            break;
        }
    if (slot < 0) {
        if (!begin_cmd(c))
            return 0;
        if (c->nzeta < (int)(sizeof c->zeta / sizeof c->zeta[0]))
            slot = c->nzeta++;
        else {
            uint32_t oldest = 0xFFFFFFFFu;
            for (i = 0; i < c->nzeta; i++) {
                uint32_t age = c->flip_serial - c->zeta[i].last_use;
                if (i != c->zeta_cur && age > VKR_FRAMES + 2 && c->zeta[i].last_use < oldest) {
                    oldest = c->zeta[i].last_use;
                    slot = i;
                }
            }
            if (slot < 0)
                return 0;
            zeta_tex_free(c, &c->zeta[slot]);
            vkDestroyImageView(c->dev, c->zeta[slot].view, NULL);
            vkDestroyImage(c->dev, c->zeta[slot].img, NULL);
            vkFreeMemory(c->dev, c->zeta[slot].mem, NULL);
        }
        z = &c->zeta[slot];
        memset(z, 0, sizeof *z);
        end_pass(c);
        if (!make_image_ms(c, c->depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                           | (c->zeta_samp ? VK_IMAGE_USAGE_SAMPLED_BIT : 0), ds_aspect(c),
                           &z->img, &z->mem, &z->view, c->sw, c->sh, 1, c->samples)) {
            if (slot == c->nzeta - 1)
                c->nzeta--;
            return 0;
        }
        z->key = key; z->sw = c->sw; z->sh = c->sh; z->samples = c->samples;
        z->gw = c->w; z->gh = c->h; z->samp = c->zeta_samp; z->gen = 1;
        barrier(c, z->img, ds_aspect(c), VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        vk_say("[VKR] depth buffer for zeta %08X: %ux%u\n", key, c->sw, c->sh);
    }
    z = &c->zeta[slot];
    z->last_use = c->flip_serial;
    if (c->zeta_cur == slot)
        return 1;
    end_pass(c);
    c->depth = z->img;
    c->depth_view = z->view;
    c->zeta_cur = slot;
    return 1;
}

/* XboxNX v0.20.21: the pass that copies a depth buffer (zeta.frag) */
static int zeta_pipe(VkrContext *c)
{
    const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkPipelineShaderStageCreateInfo stg[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, 0, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "main", 0},
    };
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 2 * sizeof(float)};
    VkShaderModule vs, fs;
    VkResult r;

    if (c->zt_pipe)
        return 1;
    if (!c->zt_layout) {
        di.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
        di.bindingCount = 2; di.pBindings = b;
        CK(vkCreateDescriptorSetLayout(c->dev, &di, NULL, &c->zt_dsl));
        li.setLayoutCount = 1; li.pSetLayouts = &c->zt_dsl;
        li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pcr;
        CK(vkCreatePipelineLayout(c->dev, &li, NULL, &c->zt_layout));
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        CK(vkCreateSampler(c->dev, &si, NULL, &c->zt_near));
    }
    vs = shader(c, crt_vert_spv, crt_vert_spv_len);
    fs = shader(c, zeta_frag_spv, zeta_frag_spv_len);
    stg[0].module = vs; stg[1].module = fs;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    cba.colorWriteMask = 0xF;
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &fmt;
    pi.pNext = &ri; pi.stageCount = 2; pi.pStages = stg;
    pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
    pi.pRasterizationState = &rs; pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = c->zt_layout;
    r = vs && fs ? pipe_create(c, &pi, 0, &c->zt_pipe) : VK_ERROR_UNKNOWN;
    if (vs) vkDestroyShaderModule(c->dev, vs, NULL);
    if (fs) vkDestroyShaderModule(c->dev, fs, NULL);
    if (r != VK_SUCCESS) { vk_failed("vkCreateGraphicsPipelines (zeta)", r, __FILE__, __LINE__); return 0; }
    return 1;
}

static int zeta_view(VkrContext *c, VkImage img, VkFormat fmt, VkImageAspectFlags as, const VkComponentMapping *m, VkImageView *v)
{
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    if (m) vi.components = *m;
    vi.subresourceRange.aspectMask = as;
    vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
    CK(vkCreateImageView(c->dev, &vi, NULL, v));
    return 1;
}

/* The depth buffer at guest address key, as the 32-bit texture of w x h that a
 * title reads there (Conker: out-of-focus blur and glow); order: ZT_*. NULL if
 * there is none, or not yet: they are made without VK_IMAGE_USAGE_SAMPLED until
 * the first one is asked for. The copy is made again when something was drawn
 * into the depth since. */
VkrTex *vkr_zeta_tex(VkrContext *c, uint32_t key, uint32_t w, uint32_t h, int order)
{
#define ZS(x) VK_COMPONENT_SWIZZLE_##x
    static const VkComponentMapping map[ZT_N] = {   /* the copy is ABGR: R the lowest byte */
        {ZS(R), ZS(G), ZS(B), ZS(A)}, {ZS(A), ZS(B), ZS(G), ZS(R)}, {ZS(B), ZS(G), ZS(R), ZS(A)},
        {ZS(B), ZS(G), ZS(R), ZS(ONE)}, {ZS(G), ZS(B), ZS(A), ZS(R)}};
#undef ZS
    const VkImageAspectFlags ds = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    const VkPipelineStageFlags2 ZP = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                FS = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, CO = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkAccessFlags2 ZW = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkImageLayout RO = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, AT = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        SR = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, CA = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    struct VkrZeta *z = NULL;
    int i;
    if (!key || order < 0 || order >= ZT_N || !c->has_stencil || c->depth_fmt != VK_FORMAT_D24_UNORM_S8_UINT)
        return NULL;
    for (i = 0; i < c->nzeta; i++) {
        struct VkrZeta *y = &c->zeta[i];
        if (y->key == key && y->valid && y->gw == w && y->gh >= h && y->samples == VK_SAMPLE_COUNT_1_BIT
            && c->flip_serial - y->last_use <= 2 && (!z || y->last_use > z->last_use || (y->last_use == z->last_use && y->samp)))
            z = y;
    }
    if (!z)
        return NULL;
    if (!z->samp) {                     /* from the next use of it on */
        if (!c->zeta_samp)
            vk_say("[VKR] depth buffer %08X read as a texture: from here on they can be\n", key);
        c->zeta_samp = 1;
        return NULL;
    }
    if (!zeta_pipe(c) || !begin_cmd(c))
        return NULL;
    if (!z->ci) {
        if (!zeta_view(c, z->img, c->depth_fmt, VK_IMAGE_ASPECT_DEPTH_BIT, NULL, &z->zview)
            || !zeta_view(c, z->img, c->depth_fmt, VK_IMAGE_ASPECT_STENCIL_BIT, NULL, &z->sview)
            || !make_image(c, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, &z->ci, &z->cmem, &z->cview, z->sw, z->sh)) {
            zeta_tex_free(c, z);
            return NULL;
        }
        z->copied = 0;
    }
    if (!z->tex[order]) {
        VkrTex *t = (VkrTex *)calloc(1, sizeof *t);
        if (!t || !zeta_view(c, z->ci, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &map[order], &t->view)) {
            free(t);
            return NULL;
        }
        t->img = z->ci; t->w = z->sw; t->h = z->sh;
        t->key = 0x0FF5C3000000000ull | (uint32_t)(z - c->zeta) << 4 | (uint32_t)order;
        z->tex[order] = t;
    }
    if (z->copied != z->gen) {
        VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        VkDescriptorImageInfo di[2] = {{c->zt_near, z->zview, RO}, {c->zt_near, z->sview, RO}};
        VkWriteDescriptorSet wd[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        VkViewport vp = {0, 0, (float)z->sw, (float)z->sh, 0.0f, 1.0f};
        VkRect2D sc = {{0, 0}, {z->sw, z->sh}};
        end_pass(c);
        barrier(c, z->img, ds, AT, RO, ZP, ZW, FS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        barrier(c, z->ci, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, CA, FS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, CO,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        ca.imageView = z->cview; ca.imageLayout = CA;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.renderArea = sc; ri.layerCount = 1;
        ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        vkCmdBeginRendering(c->cmd, &ri);
        vkCmdSetViewport(c->cmd, 0, 1, &vp);
        vkCmdSetScissor(c->cmd, 0, 1, &sc);
        vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->zt_pipe);
        for (i = 0; i < 2; i++) {
            wd[i].dstBinding = (uint32_t)i; wd[i].descriptorCount = 1;
            wd[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wd[i].pImageInfo = &di[i];
        }
        vkCmdPushDescriptorSet(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->zt_layout, 0, 2, wd);
        {
            const float k[2] = {z->wk, z->wk_near};
            vkCmdPushConstants(c->cmd, c->zt_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof k, k);
        }
        vkCmdDraw(c->cmd, 3, 1, 0, 0);
        vkCmdEndRendering(c->cmd);
        barrier(c, z->ci, VK_IMAGE_ASPECT_COLOR_BIT, CA, SR, CO, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, FS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        barrier(c, z->img, ds, RO, AT, FS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, ZP, ZW);
        z->copied = z->gen;
    }
    return z->tex[order];
}

/* Draws and clears stay inside the NV2A clip rectangle; the target stays the
 * whole surface (a smaller clip must not recreate it mid-frame). */
static void apply_scissor(VkrContext *c)
{
    uint32_t x = c->gsc[0], y = c->gsc[1], w = c->gsc[2], h = c->gsc[3];
    if (x >= c->w || y >= c->h) { x = y = 0; w = h = 0; }
    if (x + w > c->w) w = c->w - x;
    if (y + h > c->h) h = c->h - y;
    if (c->scale != 1.0f || c->scale_x != 1.0f) {   /* guest pixels -> target pixels */
        /* Pillarbox: the guest frame is the 4:3 middle of the target. */
        float sx = c->squeeze_all > 0.5f ? c->scale : c->scale_x;
        float ox = c->squeeze_all > 0.5f ? ((float)c->sw - (float)c->w * c->scale) * 0.5f : 0.0f;
        uint32_t x1 = (uint32_t)(ox + (float)(x + w) * sx + 0.5f);
        uint32_t y1 = (uint32_t)((float)(y + h) * c->scale + 0.5f);
        x = (uint32_t)(ox + (float)x * sx + 0.5f);
        y = (uint32_t)((float)y * c->scale + 0.5f);
        if (x1 > c->sw) x1 = c->sw;
        if (y1 > c->sh) y1 = c->sh;
        w = x1 > x ? x1 - x : 0;
        h = y1 > y ? y1 - y : 0;
    }
    if (c->sc.offset.x == (int32_t)x && c->sc.offset.y == (int32_t)y
        && c->sc.extent.width == w && c->sc.extent.height == h)
        return;
    c->sc.offset.x = (int32_t)x; c->sc.offset.y = (int32_t)y;
    c->sc.extent.width = w; c->sc.extent.height = h;
    if (c->in_pass)
        vkCmdSetScissor(c->cmd, 0, 1, &c->sc);
}

void vkr_set_scissor(VkrContext *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    c->gsc[0] = x; c->gsc[1] = y; c->gsc[2] = w; c->gsc[3] = h;
    apply_scissor(c);
}

void vkr_clear(VkrContext *c, const float rgba[4], int clear_depth, float depth)
{
    VkClearAttachment ca[2];
    VkClearRect cr = {c->sc, 0, 1};
    uint32_t n = 1;
    if (!begin_cmd(c)) return;
    begin_pass(c);
    ca[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ca[0].colorAttachment = 0;
    memcpy(ca[0].clearValue.color.float32, rgba, 16);
    if (c->tags)
        ca[0].clearValue.color.float32[3] = 0.0f;   /* the rider tag: none */
    if (clear_depth && c->zeta_cur >= 0) {
        c->zeta[c->zeta_cur].gen++;
        if (!c->sc.offset.x && !c->sc.offset.y && c->sc.extent.width >= c->sw && c->sc.extent.height >= c->sh)
            c->zeta[c->zeta_cur].wk = c->zeta[c->zeta_cur].wk_near = 0.0f;
    }
    if (clear_depth) {
        ca[1].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; ca[1].colorAttachment = 0;
        ca[1].clearValue.depthStencil.depth = depth; ca[1].clearValue.depthStencil.stencil = 0;
        n = 2;
    }
    vkCmdClearAttachments(c->cmd, n, ca, 1, &cr);
}

void vkr_clear_ds(VkrContext *c, int clear_depth, float depth, int clear_stencil, uint32_t stencil)
{
    VkClearAttachment ca = {0};
    VkClearRect cr = {c->sc, 0, 1};
    if (clear_depth)
        ca.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (clear_stencil && c->has_stencil)
        ca.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!ca.aspectMask) return;
    if (!begin_cmd(c)) return;
    begin_pass(c);
    ca.clearValue.depthStencil.depth = depth;
    ca.clearValue.depthStencil.stencil = stencil;
    vkCmdClearAttachments(c->cmd, 1, &ca, 1, &cr);
    if (c->zeta_cur >= 0) {
        c->zeta[c->zeta_cur].gen++;
        if (clear_depth && !c->sc.offset.x && !c->sc.offset.y && c->sc.extent.width >= c->sw && c->sc.extent.height >= c->sh)
            c->zeta[c->zeta_cur].wk = c->zeta[c->zeta_cur].wk_near = 0.0f;
    }
}

/* ---- offscreen targets ---------------------------------------------------
 * A guest render target the title later samples as a texture (SSX 3's rider
 * shadow maps, 128x128), drawn on the GPU at `scale` times its size instead
 * of in software: vkr_offscreen_use(key) makes it the current target (draws,
 * clears and the scissor go there, in its guest pixels), vkr_offscreen_done
 * goes back to the main target, and vkr_offscreen_tex hands its image to a
 * draw that samples it. Nothing is written back to guest memory. */
static void off_to_read(VkrContext *c, struct VkrOff *o)
{
    if (!o->in_rt)
        return;
    barrier(c, o->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            target_wait(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT), VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    o->in_rt = 0;
}

void vkr_offscreen_done(VkrContext *c)
{
    struct VkrOff *o;
    if (c->cur_off < 0)
        return;
    zeta_release(c);                    /* h2nx: the offscreen target's own depth again */
    o = &c->off[c->cur_off];
    end_pass(c);
    o->valid = c->color_valid;
    off_to_read(c, o);
    c->color = c->main.color; c->depth = c->main.depth;
    c->color_view = c->main.color_view; c->depth_view = c->main.depth_view;
    c->w = c->main.w; c->h = c->main.h; c->sw = c->main.sw; c->sh = c->main.sh;
    c->scale = c->main.scale; c->scale_x = c->main.scale_x;
    c->squeeze2d = c->main.squeeze2d; c->squeeze_all = c->main.squeeze_all;
    c->zmax = c->main.zmax; c->sc = c->main.sc; memcpy(c->gsc, c->main.gsc, sizeof c->gsc);
    o->zfresh = c->depth_fresh; c->depth_fresh = c->main.zfresh;
    c->color_valid = c->main.color_valid; c->samples = c->main.samples;
    if (c->cur_off != (-1))
        c->img_gen++;
    c->cur_off = -1;
}

/* XboxNX: most textures are not targets: a bit a key instead of the search. */
static uint32_t off_bit(uint32_t key) { return (key >> 7) * 2654435761u >> 22; }
static int off_may(const VkrContext *c, uint32_t key)
{
    uint32_t b = off_bit(key);
    return c->off_bits[b >> 5] >> (b & 31) & 1;
}
static void off_index(VkrContext *c)
{
    memset(c->off_bits, 0, sizeof c->off_bits);
    for (int i = 0; i < c->noff; i++) {
        uint32_t b = off_bit(c->off[i].key);
        c->off_bits[b >> 5] |= 1u << (b & 31);
    }
}

/* XboxNX v0.20.51: src, stretched into dst (both B8G8R8A8), each in the layout it is in and left there. */
static void blit_whole(VkrContext *c, VkImage src, VkImageLayout sl, uint32_t sw, uint32_t sh,
                       VkImage dst, VkImageLayout dl, uint32_t dw, uint32_t dh)
{
    const VkPipelineStageFlags2 all = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    const VkAccessFlags2 rw = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkImageBlit bl = {0};
    bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bl.srcSubresource.layerCount = 1;
    bl.dstSubresource = bl.srcSubresource;
    bl.srcOffsets[1].x = (int32_t)sw; bl.srcOffsets[1].y = (int32_t)sh; bl.srcOffsets[1].z = 1;
    bl.dstOffsets[1].x = (int32_t)dw; bl.dstOffsets[1].y = (int32_t)dh; bl.dstOffsets[1].z = 1;
    barrier(c, src, VK_IMAGE_ASPECT_COLOR_BIT, sl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, all, rw,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, dst, VK_IMAGE_ASPECT_COLOR_BIT, dl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, all, rw,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdBlitImage(c->cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &bl, VK_FILTER_LINEAR);
    barrier(c, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, all, rw);
    barrier(c, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dl,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, all, rw);
}

/* A surface as wide as the frame, at the frame's new resolution: with what it
 * had. A title may draw only a part of it, or read it before drawing (the
 * trail of the last frame in a blur). */
static void off_carry(VkrContext *c, const struct VkrOff *p, struct VkrOff *o)
{
    end_pass(c);
    blit_whole(c, p->color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, p->sw, p->sh,
               o->color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, o->sw, o->sh);
    o->valid = 1;
    o->zfresh = 1;
}

int vkr_offscreen_use(VkrContext *c, uint32_t key, uint32_t w, uint32_t h, uint32_t full_w,
                      float scale, float zmax)
{
    struct VkrOff *o = NULL;
    int i;
    float sx, sy;
    uint32_t mw = c->cur_off >= 0 ? c->main.w : c->w, mh = c->cur_off >= 0 ? c->main.h : c->h;
    int frame = (full_w > w ? full_w : w) == mw && h <= mh && mw >= 640;
    if (!c->color || !begin_cmd(c))
        return 0;
    {   /* h2nx: a surface as wide as the frame is drawn at the frame's own
         * resolution: Halo 2's lighting buffer, whose depth the frame's
         * passes are tested against (EQUAL). Smaller ones (shadows, the
         * glow) at the guest's. */
        const int suya = frame || scale < 0;    /* XboxNX v0.20.75: scale -1: a copy of the frame, as fine as it */
        sy = suya ? (c->cur_off >= 0 ? c->main.scale : c->scale) : scale;
        sx = suya ? (c->cur_off >= 0 ? c->main.scale_x : c->scale_x) : scale;
    }
#define OFF_IS(k_) (c->off[k_].key == key && c->off[k_].scale == sy && c->off[k_].scale_x == sx)
    if (c->cur_off >= 0 && OFF_IS(c->cur_off) && c->off[c->cur_off].w == w && c->off[c->cur_off].h == h)
        return 1;                       /* XboxNX: the same one: most draws */
    for (i = 0; i < c->noff; i++)
        if (OFF_IS(i) && c->off[i].w == w && c->off[i].h == h)
            o = &c->off[i];
    /* h2nx: a draw clipped to part of a surface (split screen: a player's
     * half, 640x240 of the 640x480 lighting buffer) draws into that surface's
     * target, the scissor keeping it to the clip. A target of its own made
     * its own depth buffer too: the lighting pass's depth never reached the
     * frame's depth-EQUAL pass, and player 2's Spartan in the split-screen
     * lobby (and the other player in play) kept only its helmet and rifle. A
     * surface of another width at the same address (Halo 2's 128x128 and
     * 160x120 glow buffers) still gets its own. */
    if (!o && full_w && w <= full_w)
        for (i = 0; i < c->noff; i++)
            if (OFF_IS(i) && c->off[i].w == full_w && c->off[i].h >= h
                && (!o || c->off[i].last_use > o->last_use))
                o = &c->off[i];
    if (!o && full_w > w && full_w <= 4096)
        w = full_w;                     /* a new one: the surface's whole width */
    if (!o && frame)                    /* h2nx 1.1.0: and as high as the frame (its depth is shared) */
        h = mh;
    if (c->cur_off >= 0 && o == &c->off[c->cur_off])
        return 1;
    zeta_release(c);                    /* h2nx: the main target's own depth is what is saved */
    vkr_offscreen_done(c);
    if (!o) {
        int slot = c->noff;
        if (c->noff == VKR_OFF_MAX) {
            /* SSX3NX: all taken. The game allocates each event's shadow
             * maps at new addresses (no memory reuse), so the second event
             * found no room and drew its shadow maps in software: 13-20 FPS
             * (2026-11-25). The least recently used target, unused for
             * longer than any frame in flight, is freed and reused. */
            uint32_t oldest = 0xFFFFFFFFu;
            slot = -1;
            for (i = 0; i < VKR_OFF_MAX; i++) {
                uint32_t age = c->flip_serial - c->off[i].last_use;
                if (age > VKR_FRAMES + 2 && c->off[i].last_use < oldest) {
                    oldest = c->off[i].last_use;
                    slot = i;
                }
            }
            if (slot < 0) {
                static uint32_t said;
                if (said != key) {
                    said = key;
                    vk_say("[VKR] offscreen target %08X %ux%u: all %d taken, its draws are lost\n",
                            key, w, h, VKR_OFF_MAX);
                }
                return 0;
            }
            end_pass(c);
            o = &c->off[slot];
            vk_say("[VKR] offscreen target %08X (unused for %u frames) freed for %08X\n",
                    o->key, c->flip_serial - o->last_use, key);
            vkDestroyImageView(c->dev, o->color_view, NULL);
            vkDestroyImage(c->dev, o->color, NULL);
            vkFreeMemory(c->dev, o->color_mem, NULL);
            vkDestroyImageView(c->dev, o->depth_view, NULL);
            vkDestroyImage(c->dev, o->depth, NULL);
            vkFreeMemory(c->dev, o->depth_mem, NULL);
            tex_one_free(c, o->tex);
            free(o->tex);
            off_tex8_free(c, o);
        }
        o = &c->off[slot];
        memset(o, 0, sizeof *o);
        o->key = key; o->w = w; o->h = h; o->scale = sy; o->scale_x = sx;
        o->sw = (uint32_t)((float)w * sx + 0.5f); o->sh = (uint32_t)((float)h * sy + 0.5f);
        end_pass(c);
        if (!make_image(c, VK_FORMAT_B8G8R8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT    /* XboxNX: vkr_offscreen_self */
                            | VK_IMAGE_USAGE_TRANSFER_DST_BIT,   /* off_carry */
                        VK_IMAGE_ASPECT_COLOR_BIT, &o->color, &o->color_mem, &o->color_view,
                        o->sw, o->sh)
            || !make_image(c, c->depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                           ds_aspect(c), &o->depth, &o->depth_mem, &o->depth_view, o->sw, o->sh))
            return 0;
        o->tex = (VkrTex *)calloc(1, sizeof *o->tex);
        o->tex->img = o->color; o->tex->view = o->color_view;
        o->tex->w = o->sw; o->tex->h = o->sh; o->tex->key = 0x0FF5C0000000000ull | key;
        barrier(c, o->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        barrier(c, o->depth, ds_aspect(c), VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        vk_say("[VKR] offscreen target %08X %ux%u on the GPU at %ux%u\n", key, w, h, o->sw, o->sh);
        if (slot == c->noff)
            c->noff++;
        off_index(c);
    }
    if (!o->valid)                      /* XboxNX: what it had at the resolution of before */
        for (i = 0; i < c->noff; i++) {
            struct VkrOff *p = &c->off[i];
            if (p != o && p->key == key && p->valid && p->w == o->w && p->h == o->h
                && (p->scale != o->scale || p->scale_x != o->scale_x)) {
                off_carry(c, p, o);
                break;
            }
        }
    o->last_use = c->flip_serial;
    /* h2nx: the newest write wins. Halo 2 reuses its glow memory at other
     * sizes (128x128 and 160x120 at 82B1B000): vkr_offscreen_tex returned the
     * first record with the key, a stale 128x128 image, and the glow chain
     * blurred that instead of this frame's bright pass (a white, washed-out
     * frame with a fixed black blob). */
    for (i = 0; i < c->noff; i++)
        if (&c->off[i] != o && c->off[i].key == key)
            c->off[i].valid = 0;
    end_pass(c);
    c->main.color = c->color; c->main.depth = c->depth;
    c->main.color_view = c->color_view; c->main.depth_view = c->depth_view;
    c->main.w = c->w; c->main.h = c->h; c->main.sw = c->sw; c->main.sh = c->sh;
    c->main.scale = c->scale; c->main.scale_x = c->scale_x;
    c->main.squeeze2d = c->squeeze2d; c->main.squeeze_all = c->squeeze_all;
    c->main.zmax = c->zmax; c->main.sc = c->sc; memcpy(c->main.gsc, c->gsc, sizeof c->gsc);
    c->main.color_valid = c->color_valid; c->main.samples = c->samples;
    c->main.zfresh = c->depth_fresh; c->depth_fresh = o->zfresh;
    barrier(c, o->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            target_wait(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT), VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    o->in_rt = 1;
    c->color = o->color; c->depth = o->depth;
    c->color_view = o->color_view; c->depth_view = o->depth_view;
    c->w = o->w; c->h = o->h; c->sw = o->sw; c->sh = o->sh;
    c->scale = o->scale; c->scale_x = o->scale_x;
    c->squeeze2d = 1.0f; c->squeeze_all = 0.0f;
#undef OFF_IS
    if (zmax > 0.0f)
        c->zmax = zmax;
    c->color_valid = o->valid;
    c->samples = VK_SAMPLE_COUNT_1_BIT;
    if (c->cur_off != ((int)(o - c->off)))
        c->img_gen++;
    o->gen++;
    c->cur_off = (int)(o - c->off);
    c->sc.offset.x = c->sc.offset.y = 0; c->sc.extent.width = o->sw; c->sc.extent.height = o->sh;
    c->gsc[0] = c->gsc[1] = 0; c->gsc[2] = w; c->gsc[3] = h;
    return 1;
}

/* h2nx: a copy of the main target's colour as it is now, for a draw that
 * samples the frame being built: Halo 2's glow chain reads the framebuffer
 * into its small targets. Copied again on every call (the frame changes
 * between them). NULL if not possible (MSAA, no target). */
VkrTex *vkr_main_tex(VkrContext *c)
{
    int off = c->cur_off >= 0;
    VkImage src = off ? c->main.color : c->color;
    uint32_t sw = off ? c->main.sw : c->sw, sh = off ? c->main.sh : c->sh;
    VkSampleCountFlagBits samples = off ? c->main.samples : c->samples;
    VkImageCopy r;
    if (!src || samples != VK_SAMPLE_COUNT_1_BIT || !begin_cmd(c))
        return NULL;
    /* Nothing drawn to the main target since the last copy (Halo 2's menu
     * binds the frame as a texture for hundreds of draws into other
     * targets): the copy is still the frame as it is. */
    if (c->mcopy_ok && c->mcopy && c->mcopy_gen == c->main_gen
        && c->mcopy_w == sw && c->mcopy_h == sh) {
        c->mcopy_reused++;
        return c->mcopy_tex;
    }
    if (!off) {
        VkrTex *t = self_live(c);
        if (t)
            return t;
    }
    end_pass(c);
    if (c->mcopy && (c->mcopy_w != sw || c->mcopy_h != sh)) {
        vkDeviceWaitIdle(c->dev);
        tex_one_free(c, c->mcopy_tex);
        vkDestroyImageView(c->dev, c->mcopy_view, NULL);
        vkDestroyImage(c->dev, c->mcopy, NULL);
        vkFreeMemory(c->dev, c->mcopy_mem, NULL);
        c->mcopy = VK_NULL_HANDLE;
    }
    if (!c->mcopy) {
        if (!make_image(c, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, &c->mcopy, &c->mcopy_mem, &c->mcopy_view, sw, sh))
            return NULL;
        c->mcopy_w = sw; c->mcopy_h = sh;
        if (!c->mcopy_tex)
            c->mcopy_tex = (VkrTex *)calloc(1, sizeof *c->mcopy_tex);
        c->mcopy_tex->img = c->mcopy; c->mcopy_tex->view = c->mcopy_view;
        c->mcopy_tex->w = sw; c->mcopy_tex->h = sh; c->mcopy_tex->key = 0x0FF5C1000000000ull;
        barrier(c, c->mcopy, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    barrier(c, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, c->mcopy, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            target_wait(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT), VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    memset(&r, 0, sizeof r);
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.extent.width = sw; r.extent.height = sh; r.extent.depth = 1;
    vkCmdCopyImage(c->cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   c->mcopy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    barrier(c, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    barrier(c, c->mcopy, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    c->mcopy_gen = c->main_gen;
    g_vkr_perf.copies++;
    c->mcopy_ok = 1;
    c->mcopy_n++;
    return c->mcopy_tex;
}

/* XboxNX v0.20.15 (vkr.h). As vkr_main_tex, for the offscreen target in use. */
VkrTex *vkr_offscreen_self(VkrContext *c, uint32_t key)
{
    struct VkrOff *o = c->cur_off >= 0 ? &c->off[c->cur_off] : NULL;
    const VkPipelineStageFlags2 FS = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, TR = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                CO = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkAccessFlags2 RW = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    VkImageCopy r;
    int i;
    VkrTex *live;
    if (!o || o->key != key || !begin_cmd(c))
        return NULL;
    if ((live = self_live(c)))
        return live;
    for (i = 0; i < 8 && c->ocopy[i].tex && (c->ocopy[i].w != o->sw || c->ocopy[i].h != o->sh); i++)
        ;
    if (i == 8)
        return NULL;
    end_pass(c);
    if (!c->ocopy[i].tex) {
        if (!make_image(c, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, &c->ocopy[i].img, &c->ocopy[i].mem, &c->ocopy[i].view, o->sw, o->sh))
            return NULL;
        if (!(c->ocopy[i].tex = (VkrTex *)calloc(1, sizeof *c->ocopy[i].tex)))
            return NULL;
        c->ocopy[i].w = o->sw; c->ocopy[i].h = o->sh;
        c->ocopy[i].tex->img = c->ocopy[i].img; c->ocopy[i].tex->view = c->ocopy[i].view;
        c->ocopy[i].tex->w = o->sw; c->ocopy[i].tex->h = o->sh;
        c->ocopy[i].tex->key = 0x0FF5C2000000000ull | (uint32_t)i;
        barrier(c, c->ocopy[i].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0, FS,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    barrier(c, o->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, CO, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, TR,
            VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, c->ocopy[i].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, FS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, TR,
            VK_ACCESS_2_TRANSFER_WRITE_BIT);
    memset(&r, 0, sizeof r);
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.extent.width = o->sw; r.extent.height = o->sh; r.extent.depth = 1;
    vkCmdCopyImage(c->cmd, o->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->ocopy[i].img,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    barrier(c, o->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, TR, VK_ACCESS_2_TRANSFER_READ_BIT, CO, RW);
    barrier(c, c->ocopy[i].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, TR, VK_ACCESS_2_TRANSFER_WRITE_BIT, FS,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    g_vkr_perf.copies++;
    return c->ocopy[i].tex;
}

/* XboxNX v0.20.49 (vkr.h). The faces are drawn as six targets of their own; here
 * those drawn since the last time are copied into one cube image. */
VkrTex *vkr_offscreen_cube(VkrContext *c, const uint32_t key[6], uint32_t size)
{
    const VkPipelineStageFlags2 FS = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, TR = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    const VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    struct VkrOff *o[6];
    struct VkrCubo *q = NULL;
    int f, i, any = 0, todo = 0, fresh = 0;
    for (f = 0; f < 6; f++) {
        o[f] = NULL;
        if (!off_may(c, key[f]))
            continue;
        for (i = 0; i < c->noff && !o[f]; i++)
            if (c->off[i].key == key[f] && (c->off[i].valid || c->cur_off == i) && c->off[i].sw == size && c->off[i].sh == size)
                o[f] = &c->off[i];
        any += o[f] != NULL;
    }
    if (!any || !begin_cmd(c))
        return NULL;
    for (i = 0; i < 4 && !q; i++)
        if (c->cubo[i].tex && c->cubo[i].key == key[0] && c->cubo[i].size == size)
            q = &c->cubo[i];
    if (!q) {                               /* a free place, or the one unused for longest */
        for (i = 0; i < 4; i++)
            if (!q || !c->cubo[i].tex || (q->tex && c->cubo[i].last_use < q->last_use))
                q = &c->cubo[i];
        if (q->tex && c->flip_serial - q->last_use <= VKR_FRAMES + 2)
            return NULL;
        cubo_free(c, q);
        if (!make_image_l(c, VK_FORMAT_B8G8R8A8_UNORM, use, VK_IMAGE_ASPECT_COLOR_BIT, &q->img, &q->mem, &q->view, size, size, 1,
                          VK_SAMPLE_COUNT_1_BIT, 6))
            return NULL;
        if (!(q->tex = (VkrTex *)calloc(1, sizeof *q->tex))) {
            vkDestroyImageView(c->dev, q->view, NULL);
            vkDestroyImage(c->dev, q->img, NULL);
            vkFreeMemory(c->dev, q->mem, NULL);
            memset(q, 0, sizeof *q);
            return NULL;
        }
        q->key = key[0]; q->size = size;
        q->tex->img = q->img; q->tex->view = q->view; q->tex->w = q->tex->h = size;
        q->tex->flags = VKR_TEX_CUBE;
        q->tex->key = 0x0FF5C5000000000ull | key[0];
        c->img_gen++;
        fresh = 1;
        vk_say("[VKR] cube map %08X %ux%u made of what is drawn into its faces\n", key[0], size, size);
    }
    q->last_use = c->flip_serial;
    for (f = 0; f < 6; f++)                 /* a face being drawn right now stays as it was */
        if (o[f] && o[f] != (c->cur_off >= 0 ? &c->off[c->cur_off] : NULL)) {
            o[f]->last_use = c->flip_serial;
            if (q->f[f].key != key[f] || q->f[f].gen != o[f]->gen)
                todo |= 1 << f;
        }
    if (!todo && !fresh)
        return q->tex;
    end_pass(c);
    barrier_mips_layers(c, q->img, 0, 1, 6, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fresh ? VK_PIPELINE_STAGE_2_NONE : target_wait(FS),
                        fresh ? 0 : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, TR, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (fresh) {                            /* faces nobody has drawn: black */
        VkClearColorValue negro = {{0, 0, 0, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};
        vkCmdClearColorImage(c->cmd, q->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &negro, 1, &all);
        barrier_mips_layers(c, q->img, 0, 1, 6, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            TR, VK_ACCESS_2_TRANSFER_WRITE_BIT, TR, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    for (f = 0; f < 6; f++) {
        VkImageCopy r;
        if (!(todo >> f & 1))
            continue;
        barrier(c, o[f]->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target_wait(FS), VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, TR,
                VK_ACCESS_2_TRANSFER_READ_BIT);
        memset(&r, 0, sizeof r);
        r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
        r.dstSubresource.baseArrayLayer = (uint32_t)f;
        r.extent.width = r.extent.height = size; r.extent.depth = 1;
        vkCmdCopyImage(c->cmd, o[f]->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, q->img,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        barrier(c, o[f]->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, TR, VK_ACCESS_2_TRANSFER_READ_BIT, FS,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        q->f[f].key = key[f]; q->f[f].gen = o[f]->gen;
        g_vkr_perf.copies++;
    }
    barrier_mips_layers(c, q->img, 0, 1, 6, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, TR,
                        VK_ACCESS_2_TRANSFER_WRITE_BIT, FS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return q->tex;
}

/* 1 and its guest size if key is an offscreen target already. */
int vkr_offscreen_size(VkrContext *c, uint32_t key, uint32_t *w, uint32_t *h)
{
    int i;
    if (!off_may(c, key))
        return 0;
    for (i = 0; i < c->noff; i++)
        if (c->off[i].key == key && (c->off[i].valid || c->cur_off == i)) {
            *w = c->off[i].w; *h = c->off[i].h;
            return 1;
        }
    return 0;
}

void vkr_offscreen_forget(VkrContext *c, uint32_t key)
{
    for (int i = 0; i < c->noff; i++)
        if ((c->off[i].key == key || key == 0xFFFFFFFFu) && c->cur_off != i && c->off[i].valid) {
            c->off[i].valid = 0;
            c->img_gen++;
        }
}

/* XboxNX v0.20.39: 8-bit surfaces (B8, and 16-bit G8B8) are drawn as 32-bit
 * ones, the byte in blue (and green). Unreal Championship 2's shadows. */
void vkr_offscreen_b8(VkrContext *c, uint32_t kind)
{
    if (c->cur_off >= 0)
        c->off[c->cur_off].b8 = kind;
}

/* Target key as the 8-bit texture the title reads there. order: 0 Y8, 1 AY8,
 * 2 A8, 3 G8B8, 4 A8Y8, 5 the 16-bit ones (no alpha). NULL: not one of these, or it is the one being drawn. */
VkrTex *vkr_offscreen_tex8(VkrContext *c, uint32_t key, int order)
{
#define OS(x) VK_COMPONENT_SWIZZLE_##x
    static const VkComponentMapping map[6] = {{OS(B), OS(B), OS(B), OS(ONE)}, {OS(B), OS(B), OS(B), OS(B)},
        {OS(ONE), OS(ONE), OS(ONE), OS(B)}, {OS(B), OS(G), OS(B), OS(G)}, {OS(B), OS(B), OS(B), OS(G)},
        {OS(R), OS(G), OS(B), OS(ONE)}};
#undef OS
    int i;
    if (!off_may(c, key) || order < 0 || order > 5)
        return NULL;
    for (i = 0; i < c->noff; i++)
        if (c->off[i].key == key && c->off[i].valid && c->off[i].b8 == (order < 3 ? 1u : order < 5 ? 2u : 3u)) {
            struct VkrOff *o = &c->off[i];
            VkrTex *t = o->tex8[order];
            if (c->cur_off == i)
                return NULL;
            if (!t) {
                t = (VkrTex *)calloc(1, sizeof *t);
                if (!t || !zeta_view(c, o->color, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &map[order], &t->view)) {
                    free(t);
                    return NULL;
                }
                t->img = o->color; t->w = o->sw; t->h = o->sh;
                t->key = 0x0FF5C4000000000ull | (uint32_t)i << 4 | (uint32_t)order;
                o->tex8[order] = t;
            }
            o->last_use = c->flip_serial;
            return t;
        }
    return NULL;
}

VkrTex *vkr_offscreen_tex(VkrContext *c, uint32_t key)
{
    int i;
    for (i = 0; i < c->noff; i++)
        if (c->off[i].key == key && c->off[i].valid) {
            if (c->cur_off == i)
                return NULL;            /* sampling the target being drawn: not supported */
            c->off[i].last_use = c->flip_serial;
            return c->off[i].tex;
        }
    return NULL;
}

/* h2nx: changes when a texture is made or freed, or drawing moves to
 * another target: until it does, within a frame, what a texture's registers
 * name stays what it was (nx_vk_backend.c bind_stage). */
uint32_t vkr_tex_gen(const VkrContext *c) { return c->img_gen; }

VkrTex *vkr_tex_find(VkrContext *c, uint64_t key)
{
    uint32_t h;
    if (!c->hcap)
        return NULL;
    for (h = tex_slot(key, c->hcap); c->hidx[h] >= 0; h = (h + 1) & (c->hcap - 1)) {
        VkrTex *t = c->texs[c->hidx[h]];
        if (t->key == key) {
            t->last_use = c->flip_serial;
            return t;
        }
    }
    return NULL;
}

/* Into texs and the key index. */
static void tex_index_add(VkrContext *c, VkrTex *t)
{
    c->img_gen++;
    if (c->ntexs == c->captexs) {
        c->captexs = c->captexs ? c->captexs * 2 : 256;
        c->texs = (VkrTex **)realloc(c->texs, c->captexs * sizeof *c->texs);
    }
    c->texs[c->ntexs++] = t;
    if (c->ntexs * 2 + 2 > c->hcap)
        tex_rehash(c);
    else {
        uint32_t h = tex_slot(t->key, c->hcap);
        while (c->hidx[h] >= 0)
            h = (h + 1) & (c->hcap - 1);
        c->hidx[h] = (int32_t)(c->ntexs - 1);
    }
}

/* New contents for an existing texture of the same size (a render target
 * the title redraws every frame: its shadow maps). Draws recorded before
 * this still read the old contents -- the copy is ordered after them. */
int vkr_tex_update(VkrContext *c, VkrTex *t, uint64_t key, const uint32_t *pixels)
{
    VkBufferImageCopy cp = {0};
    uint32_t off = (c->buf_used + 15) & ~15u, bytes = t->w * t->h * 4;
    if (off + bytes > VKR_BUF_BYTES || !begin_cmd(c))
        return 0;
    end_pass(c);
    memcpy(c->buf_map + off, pixels, bytes);
    c->up_tex += off + bytes - c->buf_used;
    c->buf_used = off + bytes;
    barrier(c, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            target_wait(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT), VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    cp.bufferOffset = off;
    cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.imageSubresource.layerCount = 1;
    cp.imageExtent.width = t->w; cp.imageExtent.height = t->h; cp.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(c->cmd, c->buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(c, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    t->last_use = c->flip_serial;
    if (t->key != key) {
        t->key = key;
        tex_rehash(c);                  /* the index is by key */
    }
    return 1;
}

VkrTex *vkr_tex_create(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                       const uint32_t *pixels)
{
    return vkr_tex_create_ex(c, key, w, h, pixels, 0);
}

/* mips: also build the mip chain on the GPU (linear blits, level by level).
 * The backend decodes only a texture's base level, and without smaller
 * levels distant surfaces shimmer and anisotropic filtering has nothing to
 * blend. Not for textures later rewritten with vkr_tex_update. Off with
 * RECOMP_TEX_MIPS=0. */
VkrTex *vkr_tex_create_ex(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                          const uint32_t *pixels, int mips)
{
    VkrTex *t = (VkrTex *)calloc(1, sizeof *t);
    uint32_t levels = 1, l;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VkBufferImageCopy cp = {0};
    uint32_t off = (c->buf_used + 15) & ~15u, bytes = w * h * 4;

    if (!t || !w || !h || off + bytes > VKR_BUF_BYTES) { free(t); return NULL; }
    if (c->tex_mips < 0) {
        const char *e = getenv("RECOMP_TEX_MIPS");
        c->tex_mips = !(e && *e == '0');
    }
    if (mips && c->tex_mips)
        for (l = w > h ? w : h; l > 1; l >>= 1)
            levels++;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = levels; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
             | (levels > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    unsigned long long rpz_a = g_rpz_on ? rpz_now_h() : 0;
    if (vkCreateImage(c->dev, &ii, NULL, &t->img) != VK_SUCCESS) { free(t); return NULL; }
    if (!tex_mem_alloc(c, t)) {
        vkDestroyImage(c->dev, t->img, NULL); free(t); return NULL;
    }
    vi.image = t->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = levels; vi.subresourceRange.layerCount = 1;
    vkCreateImageView(c->dev, &vi, NULL, &t->view);
    if (rpz_a) rpz_add_h(22, rpz_now_h() - rpz_a);    /* RPZ_TEX_ALLOC: tex_alloc */
    t->key = key; t->w = w; t->h = h;

    if (!begin_cmd(c)) return NULL;
    VkCommandBuffer um = upload_begin(c);   /* h2nx: not in the frame's pass (copies are not allowed inside one) */
    memcpy(c->buf_map + off, pixels, bytes);
    c->up_tex += off + bytes - c->buf_used;
    c->buf_used = off + bytes;
    t->up_off = off; t->up_serial = c->upload_serial + 1;
    barrier_mips(c, t->img, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
    cp.bufferOffset = off;
    cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.imageSubresource.layerCount = 1;
    cp.imageExtent.width = w; cp.imageExtent.height = h; cp.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(c->cmd, c->buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    {
        int32_t mw = (int32_t)w, mh = (int32_t)h;
        for (l = 1; l < levels; l++) {
            VkImageBlit bl = {0};
            barrier_mips(c, t->img, l - 1, 1,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bl.srcSubresource.layerCount = 1;
            bl.srcSubresource.mipLevel = l - 1;
            bl.dstSubresource = bl.srcSubresource; bl.dstSubresource.mipLevel = l;
            bl.srcOffsets[1].x = mw; bl.srcOffsets[1].y = mh; bl.srcOffsets[1].z = 1;
            mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
            bl.dstOffsets[1].x = mw; bl.dstOffsets[1].y = mh; bl.dstOffsets[1].z = 1;
            vkCmdBlitImage(c->cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        }
        if (levels > 1)
            barrier_mips(c, t->img, 0, levels - 1,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    barrier_mips(c, t->img, levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    upload_end(c, um);

    t->last_use = c->flip_serial;
    if (levels > 1)
        bytes += bytes / 3;              /* the chain: a third more */
    c->tex_bytes += bytes;
    t->bytes = bytes;
    tex_index_add(c, t);
    return t;
}

/* h2nx: one small texture whose contents change often, a few rows at a
 * time, several times a frame (Halo 2's glyph cache: each new letter is
 * written into it right before the letter is drawn). An image per change
 * would be 256 KB of staging and of video memory a letter, dozens in the
 * frame a menu opens. Instead:
 *
 *   - a change that only adds to what the image shows (`amend`: nothing that
 *     a draw may have used already is different) goes into this frame's
 *     upload if that is not submitted yet: rows y0..y1-1 of `pixels` over its
 *     bytes in the staging buffer, which the GPU reads after the submit;
 *   - any other change goes to one of VKR_DYN_TEXS images no frame in flight
 *     reads, or to a new one when every one of them was used just now. */
#define VKR_DYN_TEXS 4
#define VKR_DYN_KEY 0x64796E5F74657800ull       /* keys of those images: + 1..VKR_DYN_TEXS, then the extra ones */

/* vkr_tex_find without marking it used. */
static VkrTex *tex_peek(VkrContext *c, uint64_t key)
{
    uint32_t h;
    if (!c->hcap)
        return NULL;
    for (h = tex_slot(key, c->hcap); c->hidx[h] >= 0; h = (h + 1) & (c->hcap - 1))
        if (c->texs[c->hidx[h]]->key == key)
            return c->texs[c->hidx[h]];
    return NULL;
}

/* All of `pixels` into t, ahead of the frame: nothing recorded for this
 * frame, and no frame in flight, may read t. */
static int tex_refill(VkrContext *c, VkrTex *t, const uint32_t *pixels)
{
    VkBufferImageCopy cp = {0};
    uint32_t off = (c->buf_used + 15) & ~15u, bytes = t->w * t->h * 4;
    VkCommandBuffer um;
    if (off + bytes > VKR_BUF_BYTES || !begin_cmd(c))
        return 0;
    um = upload_begin(c);
    memcpy(c->buf_map + off, pixels, bytes);
    c->up_tex += off + bytes - c->buf_used;
    c->buf_used = off + bytes;
    t->up_off = off; t->up_serial = c->upload_serial + 1;
    barrier_mips(c, t->img, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
    cp.bufferOffset = off;
    cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.imageSubresource.layerCount = 1;
    cp.imageExtent.width = t->w; cp.imageExtent.height = t->h; cp.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(c->cmd, c->buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier_mips(c, t->img, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    upload_end(c, um);
    t->last_use = c->flip_serial;
    return 1;
}

VkrTex *vkr_dyn_cur(VkrContext *c)
{
    return c->dyn_key ? vkr_tex_find(c, c->dyn_key) : NULL;
}

VkrTex *vkr_dyn_set(VkrContext *c, uint32_t w, uint32_t h, const uint32_t *pixels,
                    uint32_t y0, uint32_t y1, int amend)
{
    VkrTex *t = vkr_dyn_cur(c);
    uint32_t i;
    if (amend && t && t->w == w && t->h == h && t->up_serial == c->upload_serial + 1) {
        memcpy(c->buf_map + t->up_off + (size_t)y0 * w * 4, pixels + (size_t)y0 * w, (size_t)(y1 - y0) * w * 4);
        return t;
    }
    for (i = 0; i < VKR_DYN_TEXS; i++) {
        uint64_t key = VKR_DYN_KEY + 1 + c->dyn_next;
        c->dyn_next = (c->dyn_next + 1) % VKR_DYN_TEXS;
        t = tex_peek(c, key);
        if (t && (t->w != w || t->h != h || c->flip_serial - t->last_use <= VKR_FRAMES || !tex_refill(c, t, pixels)))
            continue;
        if (!t && !(t = vkr_tex_create_ex(c, key, w, h, pixels, 0)))
            return NULL;
        c->dyn_key = key;
        return t;
    }
    {   /* all of them just used: one more, freed like any texture when unused */
        uint64_t key = VKR_DYN_KEY + 0x80 + ((uint64_t)++c->dyn_extra << 32);
        if (!(t = vkr_tex_create_ex(c, key, w, h, pixels, 0)))
            return NULL;
        c->dyn_key = key;
        return t;
    }
}

/* h2nx: a cube map as a real cube image. The faces were six slices of
 * one 2D texture before, the face picked in xbox.frag: neighbouring pixels
 * on different faces read far-apart texels, and anisotropic filtering
 * smeared other faces in along those lines -- thin light lines across
 * faces (Johnson's, his cap and sleeve) -- and with no mip levels a bumpy
 * reflection (the Chief's armour and visor) sampled the full-size faces
 * into specks (seen in play, Cairo's cinematic, 2026-12-08). A cube image gets the
 * hardware's own face selection and seamless filtering, and its mip chain
 * (built here by blits, layer by layer) blurs a reflection as its vector
 * spreads, as the NV2A's cube mips did. */
VkrTex *vkr_tex_create_cube(VkrContext *c, uint64_t key, uint32_t size, const uint32_t *faces)
{
    VkrTex *t = (VkrTex *)calloc(1, sizeof *t);
    uint32_t levels = 1, l;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VkBufferImageCopy cp = {0};
    uint32_t off = (c->buf_used + 15) & ~15u, bytes = size * size * 4 * 6;

    if (!t || !size || off + bytes > VKR_BUF_BYTES) { free(t); return NULL; }
    if (c->tex_mips < 0) {
        const char *e = getenv("RECOMP_TEX_MIPS");
        c->tex_mips = !(e && *e == '0');
    }
    if (c->tex_mips)
        for (l = size; l > 1; l >>= 1)
            levels++;
    ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ii.extent.width = size; ii.extent.height = size; ii.extent.depth = 1;
    ii.mipLevels = levels; ii.arrayLayers = 6; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
             | (levels > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(c->dev, &ii, NULL, &t->img) != VK_SUCCESS) { free(t); return NULL; }
    if (!tex_mem_alloc(c, t)) {
        vkDestroyImage(c->dev, t->img, NULL); free(t); return NULL;
    }
    vi.image = t->img; vi.viewType = VK_IMAGE_VIEW_TYPE_CUBE; vi.format = ii.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = levels; vi.subresourceRange.layerCount = 6;
    if (vkCreateImageView(c->dev, &vi, NULL, &t->view) != VK_SUCCESS) {
        tex_mem_free(c, t, 1); vkDestroyImage(c->dev, t->img, NULL); free(t); return NULL;
    }
    t->key = key; t->w = size; t->h = size; t->flags = VKR_TEX_CUBE;

    if (!begin_cmd(c)) return NULL;
    VkCommandBuffer um = upload_begin(c);   /* not inside the frame's pass */
    memcpy(c->buf_map + off, faces, bytes);
    c->up_tex += off + bytes - c->buf_used;
    c->buf_used = off + bytes;
    barrier_mips_layers(c, t->img, 0, levels, 6, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_WRITE_BIT);
    cp.bufferOffset = off;
    cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.imageSubresource.layerCount = 6;     /* the faces follow each other in the buffer */
    cp.imageExtent.width = size; cp.imageExtent.height = size; cp.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(c->cmd, c->buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    {
        int32_t m = (int32_t)size;
        for (l = 1; l < levels; l++) {
            VkImageBlit bl = {0};
            barrier_mips_layers(c, t->img, l - 1, 1, 6,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bl.srcSubresource.layerCount = 6;
            bl.srcSubresource.mipLevel = l - 1;
            bl.dstSubresource = bl.srcSubresource; bl.dstSubresource.mipLevel = l;
            bl.srcOffsets[1].x = m; bl.srcOffsets[1].y = m; bl.srcOffsets[1].z = 1;
            m = m > 1 ? m / 2 : 1;
            bl.dstOffsets[1].x = m; bl.dstOffsets[1].y = m; bl.dstOffsets[1].z = 1;
            vkCmdBlitImage(c->cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        }
        if (levels > 1)
            barrier_mips_layers(c, t->img, 0, levels - 1, 6,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    barrier_mips_layers(c, t->img, levels - 1, 1, 6, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    upload_end(c, um);

    t->last_use = c->flip_serial;
    if (levels > 1)
        bytes += bytes / 3;
    c->tex_bytes += bytes;
    t->bytes = bytes;
    tex_index_add(c, t);
    return t;
}

/* XboxNX v0.20.15 (vkr.h). The mip levels are averaged here, not blitted. */
VkrTex *vkr_tex_create_3d(VkrContext *c, uint64_t key, uint32_t w, uint32_t h, uint32_t d, const uint32_t *px, int mips)
{
    VkrTex *t = (VkrTex *)calloc(1, sizeof *t);
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VkBufferImageCopy cp[13];
    uint32_t off = (c->buf_used + 15) & ~15u, levels = 1, l, m = w > h ? w : h, W = w, H = h, D = d;
    size_t bytes = (size_t)w * h * d * 4, at = 0;
    if (d > m) m = d;
    if (mips)
        for (; m > 1 && levels < 13; m >>= 1) {
            levels++;
            W = W > 1 ? W / 2 : 1; H = H > 1 ? H / 2 : 1; D = D > 1 ? D / 2 : 1;
            bytes += (size_t)W * H * D * 4;
        }
    if (!t || !w || !h || !d || off + bytes > VKR_BUF_BYTES) { free(t); return NULL; }
    ii.imageType = VK_IMAGE_TYPE_3D; ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = d;
    ii.mipLevels = levels; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vkCreateImage(c->dev, &ii, NULL, &t->img) != VK_SUCCESS) { free(t); return NULL; }
    if (!tex_mem_alloc(c, t)) { vkDestroyImage(c->dev, t->img, NULL); free(t); return NULL; }
    vi.image = t->img; vi.viewType = VK_IMAGE_VIEW_TYPE_3D; vi.format = ii.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = levels; vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(c->dev, &vi, NULL, &t->view) != VK_SUCCESS) {
        tex_mem_free(c, t, 1); vkDestroyImage(c->dev, t->img, NULL); free(t); return NULL;
    }
    t->key = key; t->w = w; t->h = h; t->flags = VKR_TEX_3D;
    if (!begin_cmd(c)) return NULL;
    /* in the heap first: the buffer the GPU reads is slow to read back */
    uint32_t *tmp = (uint32_t *)malloc(bytes);
    if (!tmp) { tex_mem_free(c, t, 1); vkDestroyImageView(c->dev, t->view, NULL); vkDestroyImage(c->dev, t->img, NULL); free(t); return NULL; }
    memcpy(tmp, px, (size_t)w * h * d * 4);
    memset(cp, 0, sizeof cp);
    for (l = 0, W = w, H = h, D = d; l < levels; l++) {
        cp[l].bufferOffset = off + at * 4;
        cp[l].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        cp[l].imageSubresource.mipLevel = l; cp[l].imageSubresource.layerCount = 1;
        cp[l].imageExtent.width = W; cp[l].imageExtent.height = H; cp[l].imageExtent.depth = D;
        if (l + 1 < levels) {
            const uint32_t *s = tmp + at;
            uint32_t *o = tmp + at + (size_t)W * H * D, nw = W > 1 ? W / 2 : 1, nh = H > 1 ? H / 2 : 1, nd = D > 1 ? D / 2 : 1;
            for (uint32_t z = 0; z < nd; z++) for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) {
                uint32_t rb = 0, ag = 0;
                for (int k = 0; k < 8; k++) {
                    uint32_t sx = W > 1 ? x * 2 + (k & 1) : 0, sy = H > 1 ? y * 2 + (k >> 1 & 1) : 0, sz = D > 1 ? z * 2 + (k >> 2) : 0;
                    uint32_t v = s[((size_t)sz * H + sy) * W + sx];
                    rb += v & 0x00FF00FFu; ag += v >> 8 & 0x00FF00FFu;
                }
                *o++ = ((rb + 0x00040004u) >> 3 & 0x00FF00FFu) | ((ag + 0x00040004u) >> 3 & 0x00FF00FFu) << 8;
            }
            at += (size_t)W * H * D; W = nw; H = nh; D = nd;
        }
    }
    VkCommandBuffer um = upload_begin(c);
    memcpy(c->buf_map + off, tmp, bytes);
    free(tmp);
    c->up_tex += off + (uint32_t)bytes - c->buf_used;
    c->buf_used = off + (uint32_t)bytes;
    barrier_mips_layers(c, t->img, 0, levels, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(c->cmd, c->buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, cp);
    barrier_mips_layers(c, t->img, 0, levels, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    upload_end(c, um);
    t->last_use = c->flip_serial;
    c->tex_bytes += (uint32_t)bytes;
    t->bytes = (uint32_t)bytes;
    tex_index_add(c, t);
    return t;
}

/* The fallbacks a draw binds where a stage has nothing of that kind. */
static int ensure_white(VkrContext *c, int vol)
{
    static const uint32_t white[6] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                      0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    if (!c->white && !(c->white = vkr_tex_create(c, 0x77686974ull, 1, 1, white)))
        return 0;
    if (!c->white_cube && !(c->white_cube = vkr_tex_create_cube(c, 0x77686963ull, 1, white)))
        return 0;
    if (vol && !c->white_vol && !(c->white_vol = vkr_tex_create_3d(c, 0x77686976ull, 1, 1, 1, white, 0)))
        return 0;
    return 1;
}

int vkr_has_bc7(VkrContext *c)
{
    if (c->bc7 < 0) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(c->phys, VK_FORMAT_BC7_UNORM_BLOCK, &fp);
        c->bc7 = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
        if (!c->bc7)
            vk_say("[VKR] this GPU cannot sample BC7: no HD textures\n");
    }
    return c->bc7;
}

/* A BC7 texture with its mip chain (HD replacements, vkr_hdtex.c): data
 * holds the levels one after another, as in a DDS file. NULL when the
 * device cannot sample BC7 or the frame's staging buffer has no room left
 * (the caller tries again on a later frame). */
uint32_t vkr_tex_flags(const VkrTex *t)
{
    return t ? t->flags : 0;
}

/* Can the device sample this block-compressed format? (cached per format) */
static int bc_ok(VkrContext *c, VkFormat f)
{
    static int8_t known[4] = {-1, -1, -1, -1};   /* BC1 RGBA, BC2, BC3 */
    int i = f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? 0 : f == VK_FORMAT_BC2_UNORM_BLOCK ? 1
          : f == VK_FORMAT_BC3_UNORM_BLOCK ? 2 : -1;
    VkFormatProperties fp;
    if (f == VK_FORMAT_BC7_UNORM_BLOCK)
        return vkr_has_bc7(c);
    if (i < 0)
        return 0;
    if (known[i] < 0) {
        vkGetPhysicalDeviceFormatProperties(c->phys, f, &fp);
        known[i] = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
        vk_say("[VKR] BC%d textures %s\n", i + 1,
                known[i] ? "sampled natively (the game's DXT blocks uploaded as they are)"
                         : "not supported: decoded on the CPU");
    }
    return known[i];
}

static VkrTex *tex_create_bc(VkrContext *c, uint64_t key, uint32_t w, uint32_t h, uint32_t mips,
                             const void *data, size_t size, uint32_t flags, VkFormat fmt);

VkrTex *vkr_tex_create_bc7(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                           uint32_t mips, const void *data, size_t size, uint32_t flags)
{
    return tex_create_bc(c, key, w, h, mips, data, size, flags, VK_FORMAT_BC7_UNORM_BLOCK);
}

/* The game's own DXT1 / DXT3 / DXT5 texture (format code 1 / 2 / 3) with
 * its mip chain, uploaded as BC1 / BC2 / BC3: no CPU decode, an eighth
 * (DXT1) or a quarter of the bytes to copy and keep. NULL when the device
 * cannot sample the format or the staging buffer is full this frame. */
VkrTex *vkr_tex_create_dxt(VkrContext *c, uint64_t key, uint32_t w, uint32_t h,
                           uint32_t mips, const void *data, size_t size, int dxt)
{
    VkFormat f = dxt == 1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : dxt == 2 ? VK_FORMAT_BC2_UNORM_BLOCK
               : dxt == 3 ? VK_FORMAT_BC3_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
    if (f == VK_FORMAT_UNDEFINED || !bc_ok(c, f))
        return NULL;
    return tex_create_bc(c, key, w, h, mips, data, size, 0, f);
}

static VkrTex *tex_create_bc(VkrContext *c, uint64_t key, uint32_t w, uint32_t h, uint32_t mips,
                             const void *data, size_t size, uint32_t flags, VkFormat fmt)
{
    const uint32_t bb = fmt == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? 8 : 16;   /* bytes per block */
    const int hd = fmt == VK_FORMAT_BC7_UNORM_BLOCK;
    VkrTex *t;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VkBufferImageCopy cp[16];
    uint32_t off = (c->buf_used + 15) & ~15u, l, lw, lh;
    size_t pos = 0;
    int m;

    if (!bc_ok(c, fmt) || !w || !h || !mips || mips > 16 || off + size > VKR_BUF_BYTES - VKR_DRAW_RESERVE)
        return NULL;
    for (l = 0, lw = w, lh = h; l < mips; l++) {       /* the levels fit in data */
        pos += (size_t)((lw + 3) / 4) * ((lh + 3) / 4) * bb;
        lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1;
    }
    if (pos > size || !(t = (VkrTex *)calloc(1, sizeof *t)))
        return NULL;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = mips; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    unsigned long long rpz_a = g_rpz_on ? rpz_now_h() : 0;
    if (vkCreateImage(c->dev, &ii, NULL, &t->img) != VK_SUCCESS) { free(t); return NULL; }
    if (!tex_mem_alloc(c, t)) {
        vkDestroyImage(c->dev, t->img, NULL); free(t); return NULL;
    }
    vi.image = t->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = mips; vi.subresourceRange.layerCount = 1;
    vkCreateImageView(c->dev, &vi, NULL, &t->view);
    if (rpz_a) rpz_add_h(22, rpz_now_h() - rpz_a);    /* RPZ_TEX_ALLOC: tex_alloc */
    t->key = key; t->w = w; t->h = h; t->bytes = pos; t->flags = flags;

    if (!begin_cmd(c)) { tex_free_one(c, t); return NULL; }
    VkCommandBuffer um = upload_begin(c);         /* h2nx: not in the frame's pass */
    memcpy(c->buf_map + off, data, pos);
    if (hd)
        c->up_hd += off + (uint32_t)pos - c->buf_used;
    else
        c->up_tex += off + (uint32_t)pos - c->buf_used;
    c->buf_used = off + (uint32_t)pos;
    memset(cp, 0, sizeof cp);
    for (l = 0, lw = w, lh = h, pos = 0; l < mips; l++) {
        cp[l].bufferOffset = off + pos;
        cp[l].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        cp[l].imageSubresource.mipLevel = l;
        cp[l].imageSubresource.layerCount = 1;
        cp[l].imageExtent.width = lw; cp[l].imageExtent.height = lh; cp[l].imageExtent.depth = 1;
        pos += (size_t)((lw + 3) / 4) * ((lh + 3) / 4) * bb;
        lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1;
    }
    barrier_mips(c, t->img, 0, mips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(c->cmd, c->buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mips, cp);
    barrier_mips(c, t->img, 0, mips, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    upload_end(c, um);
    t->last_use = c->flip_serial;
    c->tex_bytes += t->bytes;
    tex_index_add(c, t);
    return t;
}

/* NV2A stencil state -> dynamic Vulkan stencil state (both faces). */
static VkStencilOp stencil_op(uint32_t gl)
{
    switch (gl) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

static void set_stencil(VkrContext *c, const VkrDrawState *st)
{
    VkStencilFaceFlags f = VK_STENCIL_FACE_FRONT_AND_BACK;
    int on = c->has_stencil && st->stencil_test;
    vkCmdSetStencilTestEnable(c->cmd, on ? VK_TRUE : VK_FALSE);
    if (!c->has_stencil)
        return;
    vkCmdSetStencilOp(c->cmd, f, stencil_op(st->stencil_fail), stencil_op(st->stencil_zpass),
                      stencil_op(st->stencil_zfail),
                      st->stencil_func >= 0x200 && st->stencil_func <= 0x207
                          ? (VkCompareOp)(st->stencil_func - 0x200) : VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilCompareMask(c->cmd, f, st->stencil_read_mask);
    vkCmdSetStencilWriteMask(c->cmd, f, on ? st->stencil_write_mask : 0);
    vkCmdSetStencilReference(c->cmd, f, st->stencil_ref);
}

/* ── Redundant state filter ─────────────────────────────────────────
 *
 * A draw used to record ~17 commands whatever the previous draw had set:
 * pipeline, three or four push-constant ranges, the push descriptor set
 * (4 samplers + the combiner uniforms), depth x3, stencil x5, blend
 * constants and both buffer binds. On the Switch NVK records all of that on
 * the A57, and a race has ~1,000 draws a frame. Now each piece is recorded
 * only when it differs from what this rendering pass last set (c->bnd, reset
 * in begin_pass); the buffers are bound once per pass at offset 0 and each
 * draw addresses its data with firstIndex / vertexOffset; an unchanged
 * uniform block is reused rather than uploaded again (which also keeps the
 * descriptor set the same). RECOMP_VKR_NO_DEDUP=1: every command, as before. */
static int vkr_dedup(VkrContext *c)
{
    if (c->dedup < 0) {
        c->dedup = getenv("RECOMP_VKR_NO_DEDUP") == NULL;
        vk_say("[VKR] redundant draw-state filter %s\n", c->dedup ? "on" : "off");
    }
    return c->dedup;
}

/* Offset of st->u in the upload buffer: the last upload if the block is the
 * same, else a new one at *end (advanced). */
static uint32_t ubo_place(VkrContext *c, const VkrDrawState *st, uint32_t *end, int *fresh)
{
    uint32_t ub;
    if (vkr_dedup(c) && c->ubo_serial == c->upload_serial
        && !memcmp(&c->ubo_last, &st->u, sizeof st->u)) {
        *fresh = 0;
        return c->ubo_off;
    }
    ub = (*end + 255) & ~255u;
    *end = ub + (uint32_t)sizeof st->u;
    *fresh = 1;
    return ub;
}

static void ubo_commit(VkrContext *c, const VkrDrawState *st, uint32_t ub, int fresh)
{
    if (!fresh)
        return;
    memcpy(c->buf_map + ub, &st->u, sizeof st->u);
    c->ubo_last = st->u;
    c->ubo_off = ub;
    c->ubo_serial = c->upload_serial;
}

/* XBOXNX_MEDIO_PX=0: as before v0.20.71 (tests) */
static int vkr_mide_px(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XBOXNX_MEDIO_PX");
        on = !(e && *e == '0');
    }
    return on;
}

/* XboxNX v0.20.71: a drawn surface that the title reads as X8R8G8B8 or another
 * format without alpha: its alpha is 1 whatever was written there. GTA: San
 * Andreas draws the player's shadow with alpha 0 and then passes it through an
 * alpha test: only its outline was left. */
static VkImageView tex_one(VkrContext *c, VkrTex *t)
{
    static const VkComponentMapping m = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                                         VK_COMPONENT_SWIZZLE_ONE};
    if (t == c->live_tex) {             /* the target itself: its view stays with it */
        if (c->cur_off >= 0) {
            t = c->off[c->cur_off].tex;
        } else {
            if (c->main_one.one && (c->main_one.img != c->color || c->main_one.view != c->color_view)) {
                vkDeviceWaitIdle(c->dev);
                tex_one_free(c, &c->main_one);
            }
            t = &c->main_one;
            t->img = c->color; t->view = c->color_view;
        }
    }
    if (!t->one && !zeta_view(c, t->img, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &m, &t->one))
        return t->view;
    return t->one;
}

/* Everything a draw sets before vkCmdDrawIndexed, filtered. pcu: the GPU
 * vertex program's bases (vkr_draw_vsh), NULL for CPU-transformed vertices. */
static void bind_draw_state(VkrContext *c, const VkrDrawState *st, VkPipeline pipe,
                            uint32_t ub, const uint32_t *pcu)
{
    struct VkrBound *b = &c->bnd;
    float pcv[8], sq[4], pcz[4];
    uint32_t pcf[5], sten[8], k, nds = pcu ? 3u : 2u;
    VkDescriptorImageInfo dc[4];
    VkDescriptorImageInfo di[4];
    VkCompareOp dop;
    int ds_same;
    /* XboxNX: what texc/texv must be in this shader: the interpreter (pipe_kind
     * 1: the volume shader still compiling) reads cubes there */
    const int vol = st->vol == 1 && !c->pipe_kind && c->white_vol;
    const VkrTex *none = vol ? c->white_vol : c->white_cube;

    c->work++;
    if (c->zeta_cur >= 0 && ((st->depth_test && st->depth_write) || (st->stencil_test && st->stencil_write_mask))) {
        c->zeta[c->zeta_cur].gen++;
        if (st->w_buffer && st->depth_test && st->depth_write && !wbuf_in_frag()) {
            /* XboxNX v0.20.27: as pcv[2] below */
            if (near_draw(st))
                c->zeta[c->zeta_cur].wk_near = st->wclip_min * 0.99f;
            c->zeta[c->zeta_cur].wk = wbuf_near();
        }
    }
    if (!vkr_dedup(c) || !b->valid) {
        memset(b, 0, sizeof *b);
        b->valid = 1;
    }
    if (b->pipe != pipe) {
        vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        b->pipe = pipe;
    }
    /* XboxNX v0.20.71: the NV2A keeps 4 bits of a pixel's fraction, so D3D's
     * 0.53125 (half a pixel and a bit, in every vertex program) is its 0.5: a
     * quad from 0 to 64 covers pixels 0 to 63. Here the fraction is finer and
     * 0.5 < 0.53125 left out the first row and column of every full-screen
     * quad: in GTA: San Andreas they stayed as they were in the texture of the
     * player's shadow, whose edge is stretched over the ground (whole
     * triangles, light and dark). Everything goes 10/256 of a pixel up and to
     * the left: a hair under 0.5, and a 1:1 copy reads its own texel. The
     * viewport is a pixel larger and the positions scaled to match, so that
     * the last row and column stay inside it. */
    const int mide_px = vkr_mide_px() && c->sw && c->sh && !st->keep_edges && st->hud_shift == 0.0f;
    const float px_x0 = -10.0f / 256.0f * c->scale_x, px_y0 = -10.0f / 256.0f * c->scale;
    {   /* h2nx: the viewport (begin_pass set the whole target) */
        float vx = 0.0f, vw = (float)c->sw;
        if (st->squeeze > 0.0f && c->w) {
            vw = (float)c->sw * st->squeeze;
            vx = st->squeeze_cx * (1.0f - st->squeeze) * (float)c->sw / (float)c->w;
        }
        if (mide_px) {
            vx += px_x0;
            vw *= 1.0f + 1.0f / (float)c->sw;
        }
        float vz = near_draw(st) ? NEAR_RANGE : 1.0f;
        if (b->have_vp ? b->vp_x != vx || b->vp_w != vw || b->vp_z != vz : st->squeeze > 0.0f || vz != 1.0f || mide_px || !vkr_dedup(c)) {
            VkViewport vp = {vx, mide_px ? px_y0 : 0.0f, vw, (float)c->sh + (mide_px ? 1.0f : 0.0f), 0.0f, vz};
            vkCmdSetViewport(c->cmd, 0, 1, &vp);
            b->have_vp = 1; b->vp_x = vx; b->vp_w = vw; b->vp_z = vz;
        }
    }
    if (st->zbias) {    /* every such draw: binding a pipeline without it resets the value */
        /* Halo 2's decals ask for factor -0.25, bias -1 (desktop log,
         * Outskirts): one least step, which on the NV2A's fixed-point
         * rasteriser was enough. Here a decal's own triangles and the
         * surface's, interpolated in float, differ by a step or two at the
         * same pixel, so the decals still fought the surface (seen in play, run 38).
         * A bias toward the viewer is taken 8 times (H2VK_ZBIAS_UNITS), and
         * the slope term follows the render scale: the factor is per guest
         * pixel, and each of ours covers 1/scale of one. */
        static float umul = -1.0f;
        float units = st->zbias_units;
        if (umul < 0.0f) {
            const char *e = getenv("H2VK_ZBIAS_UNITS");
            umul = e ? (float)atof(e) : 8.0f;
            if (!(umul >= 0.0f && umul <= 1024.0f)) umul = 8.0f;
        }
        if (units < 0.0f)
            units *= umul;
        vkCmdSetDepthBias(c->cmd, units, 0.0f, st->zbias_slope * (c->scale > 1.0f ? c->scale : 1.0f));
    }
    pcv[0] = (st->aa_x > 0.0f ? st->aa_x : 1.0f) / (float)c->w; pcv[1] = (st->aa_y > 0.0f ? st->aa_y : 1.0f) / (float)c->h;
    if (mide_px) {
        pcv[0] *= (float)c->sw / ((float)c->sw + 1.0f); pcv[1] *= (float)c->sh / ((float)c->sh + 1.0f);
    }
    pcv[2] = st->w_buffer && !wbuf_in_frag() ? -(near_draw(st) ? st->wclip_min * 0.99f : wbuf_near())   /* < 0: W-buffered, -K (1 - K/w) */
                                             : 1.0f / c->zmax;
    pcv[3] = st->u.fog_enable ? st->u.fog_param[2] : 0.0f;
    pcv[4] = st->u.fog_param[0]; pcv[5] = st->u.fog_param[1];
    pcv[6] = st->point_size * c->scale; pcv[7] = st->point_params ? c->scale : 0.0f;
    if (!b->have_pcv || memcmp(b->pcv, pcv, sizeof pcv)) {
        vkCmdPushConstants(c->cmd, c->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pcv);
        memcpy(b->pcv, pcv, sizeof pcv); b->have_pcv = 1;
    }
    if (pcu && (!b->have_pcu || memcmp(b->pcu, pcu, sizeof b->pcu))) {
        vkCmdPushConstants(c->cmd, c->layout, VK_SHADER_STAGE_VERTEX_BIT, 32, 16, pcu);
        memcpy(b->pcu, pcu, sizeof b->pcu); b->have_pcu = 1;
    }
    sq[0] = c->squeeze2d; sq[1] = c->squeeze_all;
    sq[2] = c->squeeze_all > 0.5f ? 0.0f : st->hud_shift;
    sq[3] = (float)st->keep_edges;      /* 0, 1 (edge vertices stay), 2 (stretched whole) */
    if (st->squeeze_all > 0.0f) {
        sq[0] = st->squeeze_all; sq[1] = 1.0f; sq[2] = 0.0f;
    }
    if (!b->have_sq || memcmp(b->sq, sq, sizeof sq)) {
        vkCmdPushConstants(c->cmd, c->layout, VK_SHADER_STAGE_VERTEX_BIT, 48, 16, sq);
        memcpy(b->sq, sq, sizeof sq); b->have_sq = 1;
    }
    /* h2nx: the depth clip (SET_CLIP_MIN/MAX), xbox_vsh.vert's planes 1-2 */
    pcz[0] = st->clip_min; pcz[1] = st->clip_max; pcz[2] = (float)st->clip_mode; pcz[3] = (float)st->vs_flags;
    if (!b->have_pcz || memcmp(b->pcz, pcz, sizeof pcz)) {
        vkCmdPushConstants(c->cmd, c->layout, VK_SHADER_STAGE_VERTEX_BIT, 64, 16, pcz);
        memcpy(b->pcz, pcz, sizeof pcz); b->have_pcz = 1;
    }
    pcf[0] = st->alpha_func; pcf[1] = st->alpha_ref;
    {
        /* W-buffering: depth is the interpolated clip w in depth-buffer
         * units, scaled into 0..1 like z. */
        float ws = st->w_buffer && wbuf_in_frag() ? 1.0f / c->zmax : 0.0f;
        memcpy(&pcf[2], &ws, 4);
    }
    /* bit 0: point sprite; bits 8+: MSAA samples (alpha-test coverage) */
    pcf[3] = (uint32_t)(st->topology == VKR_TOPO_POINTS && st->point_sprite)
           | (uint32_t)(st->clip2d != 0) << 1 | (uint32_t)c->samples << 8;
    pcf[4] = (uint32_t)st->rider;
    if (!b->have_pcf || memcmp(b->pcf, pcf, sizeof pcf)) {
        vkCmdPushConstants(c->cmd, c->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 80, 20, pcf);
        memcpy(b->pcf, pcf, sizeof pcf); b->have_pcf = 1;
    }

    ds_same = b->have_ds && b->ds_n == nds && b->ub == ub;
    for (k = 0; k < 4; k++) {
        VkrTex *t = st->tex[k] ? st->tex[k] : c->white;
        int is_cube = (t->flags & VKR_TEX_CUBE) != 0;
        /* XboxNX v0.20.18: used by this frame. Only vkr_tex_find marked it, and a
         * caller that remembers its textures does not ask again: one drawn in
         * every frame was freed as old (tex_evict_old) with the GPU still reading
         * it -- on the Switch an MMU fault, and nothing is drawn after it. */
        t->last_use = c->flip_serial;
        /* h2nx: a cube map goes to the stage's cube binding (texc), the
         * white 2D texture to its 2D one, and the other way round */
        di[k].sampler = get_sampler(c, st->addr_u[k], st->addr_v[k], 0, st->linear[k], st->border[k]);
        int is_vol = (t->flags & VKR_TEX_3D) != 0;
        di[k].imageView = is_cube || is_vol ? c->white->view : st->tex_one[k] ? tex_one(c, t) : t->view;
        di[k].imageLayout = c->live && t == c->live_tex ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dc[k].sampler = is_vol ? get_sampler(c, st->addr_u[k], st->addr_v[k], st->addr_w[k], st->linear[k], st->border[k])
                               : get_sampler(c, 3, 3, 0, st->linear[k], 0);   /* clamped: a cube's edges are seamless */
        dc[k].imageView = (is_cube && !vol) || (is_vol && vol) ? t->view : none->view;
        dc[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (di[k].sampler != b->di[k].sampler || di[k].imageView != b->di[k].imageView
            || dc[k].sampler != b->dc[k].sampler || dc[k].imageView != b->dc[k].imageView)
            ds_same = 0;
    }
    if (!ds_same) {
        VkDescriptorBufferInfo bi, sb;
        VkWriteDescriptorSet w[4];
        bi.buffer = c->buf; bi.offset = ub; bi.range = sizeof st->u;
        sb.buffer = c->buf; sb.offset = 0; sb.range = VK_WHOLE_SIZE;
        memset(w, 0, sizeof w);
        w[0].sType = w[1].sType = w[2].sType = w[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].dstBinding = 0; w[0].descriptorCount = 4;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].pImageInfo = di;
        w[1].dstBinding = 4; w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; w[1].pBufferInfo = &bi;
        w[2].dstBinding = 6; w[2].descriptorCount = 4;
        w[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[2].pImageInfo = dc;
        w[3].dstBinding = 5; w[3].descriptorCount = 1;
        w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[3].pBufferInfo = &sb;
        vkCmdPushDescriptorSet(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->layout, 0, nds + 1, w);
        memcpy(b->di, di, sizeof di);
        memcpy(b->dc, dc, sizeof dc);
        b->ub = ub; b->ds_n = nds; b->have_ds = 1;
    }

    dop = st->depth_func >= 0x200 && st->depth_func <= 0x207
              ? (VkCompareOp)(st->depth_func - 0x200) : VK_COMPARE_OP_LESS_OR_EQUAL;
    if (!b->have_depth || b->depth_test != (st->depth_test != 0)) {
        vkCmdSetDepthTestEnable(c->cmd, st->depth_test ? VK_TRUE : VK_FALSE);
        b->depth_test = st->depth_test != 0;
    }
    if (!b->have_depth || b->depth_write != (st->depth_write != 0)) {
        vkCmdSetDepthWriteEnable(c->cmd, st->depth_write ? VK_TRUE : VK_FALSE);
        b->depth_write = st->depth_write != 0;
    }
    if (!b->have_depth || b->depth_op != dop) {
        vkCmdSetDepthCompareOp(c->cmd, dop);
        b->depth_op = dop;
    }
    b->have_depth = 1;
    {   /* h2nx: back-face culling, as the title sets it. Every pipeline here
         * was built with VK_CULL_MODE_NONE, so single-sided geometry drew from
         * behind too: the outside skin of Cairo Station's windows (lit panes,
         * meant for the view from elsewhere) covered the view out of The
         * Armory's window from inside (2026-12-06). */
        VkFrontFace ff = st->front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        if (!b->have_cull || b->cull != st->cull || b->front != (int)ff) {
            vkCmdSetCullMode(c->cmd, (VkCullModeFlags)st->cull);
            vkCmdSetFrontFace(c->cmd, ff);
            b->cull = st->cull; b->front = (int)ff; b->have_cull = 1;
        }
    }

    memset(sten, 0, sizeof sten);
    sten[0] = (uint32_t)(c->has_stencil && st->stencil_test);
    if (c->has_stencil) {
        sten[1] = st->stencil_fail; sten[2] = st->stencil_zpass; sten[3] = st->stencil_zfail;
        sten[4] = st->stencil_func; sten[5] = st->stencil_read_mask;
        sten[6] = sten[0] ? st->stencil_write_mask : 0; sten[7] = st->stencil_ref;
    }
    if (!b->have_stencil || memcmp(b->stencil, sten, sizeof sten)) {
        set_stencil(c, st);
        memcpy(b->stencil, sten, sizeof sten); b->have_stencil = 1;
    }
    if (!b->have_blend || memcmp(b->blend, st->blend_color, sizeof b->blend)) {
        vkCmdSetBlendConstants(c->cmd, st->blend_color);
        memcpy(b->blend, st->blend_color, sizeof b->blend); b->have_blend = 1;
    }
    /* The upload buffer bound once at offset 0 (bit 0 vertices, bit 1 indices) */
    if (!pcu && !(b->bufs & 1)) {
        VkDeviceSize zero = 0;
        vkCmdBindVertexBuffers(c->cmd, 0, 1, &c->buf, &zero);
        b->bufs |= 1;
    }
    if (!(b->bufs & 2)) {
        vkCmdBindIndexBuffer(c->cmd, c->buf, 0, VK_INDEX_TYPE_UINT32);
        b->bufs |= 2;
    }
}

/* XboxNX v0.20.76: the shader that interprets the combiners, while a draw's own compiles
 * (half a second each), costs the GPU some fifty times as much. Doom 3 draws every light
 * over everything it reaches: its first frames in a level took the GPU 2 to 4 seconds
 * each, and once it did not come back for a minute and took the console's screen service
 * with it. What a frame may spend on it, in pixels: past that, the draw is left out (a
 * wall or a light that shows up a moment later). v0.20.77: on the console that was still
 * 1.2 s for 3 million pixels of Doom 3's lights: six times less, and a material of fewer
 * stages counts for less. */
#define UBER_LUZ (128u << 10)           /* passes that only add or only write alpha */
#define UBER_TODO (512u << 10)
#define UBER_CHICO (2u << 10)
static int s_stale;
static int uber_waits(VkrContext *c, const VkrVertex *v, const uint32_t *idx, uint32_t nidx, const VkrDrawState *st)
{
    static uint32_t flip, gasto;
    static int on = -1;
    const int luz = !(st->depth_test && st->depth_write) && (st->blend_enable || st->write_mask == 8);
    int wait = 0;
    if (on < 0) {
        const char *e = getenv("XBOXNX_UBER"); /* tests: 0: no limit */
        on = !(e && *e == '0');
    }
    if (!on || c->zp_active)
        return 0;
    if (flip != c->flip_serial) {
        flip = c->flip_serial;
        gasto = 0;
        s_stale = 0;
    }
    if (c->pipe_kind == 1 && st->topology == VKR_TOPO_TRIANGLES) {
        const float lleno = (float)c->w * (float)c->h;
        float area = 0;
        uint32_t i, px;
        for (i = 0; i + 2 < nidx; i += 3) {
            const float *a = v[idx[i]].pos, *b = v[idx[i + 1]].pos, *d = v[idx[i + 2]].pos;
            float t = fabsf((b[0] - a[0]) * (d[1] - a[1]) - (d[0] - a[0]) * (b[1] - a[1])) * 0.5f;
            area += t < lleno ? t : lleno;       /* (not a number too: behind the camera) */
        }
        {   /* the combiner stages it goes through and the textures it reads, of the 13 it can */
            uint32_t n = st->u.rc_seen ? st->u.control & 255u : 1u, t;
            n = 1u + (n > 8u ? 8u : n);
            for (t = 0; t < 4; t++)
                n += (st->u.stage_program >> (t * 5u) & 31u) != 0;
            area *= c->scale * c->scale_x * (float)n / 13.0f;
        }
        px = area < 1e9f ? (uint32_t)area : 1000000000u;
        wait = px > UBER_CHICO && (px > UBER_TODO || gasto + px > (luz ? UBER_LUZ : UBER_TODO));
        if (!wait)
            gasto += px;
    }
    if (luz) {
        if (st->write_mask == 8)
            s_stale = wait |= s_stale && st->blend_enable;
        else
            wait |= s_stale && st->blend_enable && st->blend_src == 0x0304;      /* times the alpha not written */
    }
    c->n_draw_waits += (uint32_t)wait;
    g_vkr_perf.dejados += (uint32_t)wait;
    return wait;
}

int vkr_draw(VkrContext *c, const VkrVertex *v, uint32_t nverts,
             const uint32_t *idx, uint32_t nidx, const VkrDrawState *st)
{
    uint32_t vb, ib, ub, end;
    VkPipeline pipe;
    int fresh;

    pipe = get_pipeline(c, st, 0);
    if (!pipe) return 0;
    if (uber_waits(c, v, idx, nidx, st))
        return 1;
    if ((!c->white || !c->white_cube || (st->vol == 1 && !c->white_vol)) && !ensure_white(c, st->vol == 1))
        return 0;
    if (!begin_cmd(c)) return 0;
    begin_pass(c);
    /* Vertices at a multiple of their size: the buffer stays bound at 0 and
     * the draw starts at vertexOffset = vb / sizeof *v. */
    vb = ((c->buf_used + (uint32_t)sizeof *v - 1) / (uint32_t)sizeof *v) * (uint32_t)sizeof *v;
    ib = vb + nverts * (uint32_t)sizeof *v;
    end = ib + nidx * 4;
    ub = ubo_place(c, st, &end, &fresh);
    if (end > VKR_BUF_BYTES) {
        up_full(c, end - c->buf_used);
        return 0;
    }
    memcpy(c->buf_map + vb, v, nverts * sizeof *v);
    memcpy(c->buf_map + ib, idx, nidx * 4);
    ubo_commit(c, st, ub, fresh);
    c->up_draw += end - c->buf_used;
    c->buf_used = end;

    bind_draw_state(c, st, pipe, ub, NULL);
    vkCmdDrawIndexed(c->cmd, nidx, 1, ib / 4, (int32_t)(vb / (uint32_t)sizeof *v), 0);
    prof_mark(c, st, nidx, 0);
    return 1;
}

/* The same draw with the vertex program run on the GPU (xbox_vsh.vert): in is
 * nverts x nin float4 inputs; prog is nins x 8 words (nv2a_vsh_export);
 * consts the 192 constants. The program and constants are uploaded once per
 * recording while they stay the same. */
typedef struct {
    uint32_t n, total;                  /* streams; their bytes laid out (each on a 4-byte boundary) */
    const uint8_t *const *data;
    const uint32_t *bytes;
    uint32_t keep;                      /* bit s: stream s may be kept (vc_place) */
    const uint32_t *hdr;                /* 100 words: xbox_vsh.vert's header */
} VshRaw;

static int draw_vsh_any(VkrContext *c, const float *in, uint32_t nverts, uint32_t nin, const VshRaw *raw,
                        const uint32_t *prog, uint32_t nins, uint32_t prog_hash,
                        const float (*consts)[4], uint32_t consts_gen, const uint32_t *idx, uint32_t nidx,
                        const VkrDrawState *st);

int vkr_draw_vsh(VkrContext *c, const float *in, uint32_t nverts, uint32_t nin,
                 const uint32_t *prog, uint32_t nins, uint32_t prog_hash,
                 const float (*consts)[4], uint32_t consts_gen, const uint32_t *idx, uint32_t nidx,
                 const VkrDrawState *st)
{
    return draw_vsh_any(c, in, nverts, nin, NULL, prog, nins, prog_hash, consts, consts_gen, idx, nidx, st);
}

int vkr_draw_vsh_raw(VkrContext *c, uint32_t nstreams, const uint8_t *const *data, const uint32_t *bytes,
                     uint32_t keep,
                     const uint32_t *fmt, const uint32_t *off, const float (*imm)[4], uint32_t nin,
                     const uint32_t *prog, uint32_t nins, uint32_t prog_hash,
                     const float (*consts)[4], uint32_t consts_gen, const uint32_t *idx, uint32_t nidx,
                     const VkrDrawState *st)
{
    /* The header as the shader reads it, 25 vec4: 16 format words, 16
     * offsets, the input count, the 16 constants. */
    uint32_t hdr[100], s;
    VshRaw r;
    memcpy(hdr, fmt, 64);
    memcpy(hdr + 16, off, 64);
    hdr[32] = nin ? nin : 1; hdr[33] = hdr[34] = hdr[35] = 0;
    memcpy(hdr + 36, imm, 256);
    r.n = nstreams; r.data = data; r.bytes = bytes; r.hdr = hdr; r.total = 0; r.keep = keep;
    for (s = 0; s < nstreams; s++)
        r.total += (bytes[s] + 3) & ~3u;
    return draw_vsh_any(c, NULL, 0, nin, &r, prog, nins, prog_hash, consts, consts_gen, idx, nidx, st);
}

/* How many of the 192 constants a program can read: one past the highest
 * index its sources name, or all of them when one is indexed through a0
 * (nv2a_vsh_export's source words: mux in bits 0-1, 1 a register, 2 an
 * input, else a constant; bit 11 relative; the index from bit 20). The
 * upload per draw was all 3 KB, three times a typical batch's vertices,
 * for programs that mostly read the first few dozen. RECOMP_VSH_CONSTS_ALL=1:
 * all of them. Remembered per program hash. */
static uint32_t vsh_const_count(VkrContext *c, const uint32_t *prog, uint32_t nins, uint32_t hash)
{
    static int all = -1;
    uint32_t slot = hash & 63u, i, k, n = 1;
    if (all < 0) all = getenv("RECOMP_VSH_CONSTS_ALL") != NULL;
    if (all)
        return 192;
    if (c->vsh_cn[slot].hash == hash && c->vsh_cn[slot].n)
        return c->vsh_cn[slot].n;
    for (i = 0; i < nins && n < 192; i++)
        for (k = 2; k <= 4; k++) {
            uint32_t w = prog[i * 8 + k], mux = w & 3u;
            if (mux == 1u || mux == 2u)
                continue;
            if ((w >> 11) & 1u) { n = 192; break; }
            if (((w >> 20) & 255u) + 1u > n) n = ((w >> 20) & 255u) + 1u;
        }
    if (n > 192) n = 192;
    c->vsh_cn[slot].hash = hash;
    c->vsh_cn[slot].n = n;
    return n;
}

static uint64_t vc_mix(uint64_t h, uint64_t v)
{
    h ^= v;
    h *= 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

/* A span's fingerprint (n >= VKR_VC_MIN): its first and last 64 bytes and
 * 32 words spread between, as the texture cache checks a bitmap. */
static uint64_t vc_sample(const uint8_t *p, uint32_t n)
{
    uint64_t h = n, v;
    uint32_t i, step = ((n - 64u) / 32u) & ~7u;
    for (i = 0; i < 64u; i += 8u) {
        memcpy(&v, p + i, 8); h = vc_mix(h, v);
        memcpy(&v, p + n - 64u + i, 8); h = vc_mix(h, v);
    }
    for (i = 0; i < 32u; i++) {
        memcpy(&v, p + 64u + i * step, 8);
        h = vc_mix(h, v);
    }
    return h;
}

/* All of it, two lanes. */
static uint64_t vc_hash(const uint8_t *p, uint32_t n)
{
    uint64_t a = 0x243F6A8885A308D3ull ^ n, b = 0x13198A2E03707344ull, v, w;
    uint32_t i = 0;
    for (; i + 16u <= n; i += 16u) {
        memcpy(&v, p + i, 8); memcpy(&w, p + i + 8, 8);
        a = (a ^ v) * 0x9E3779B97F4A7C15ull; a ^= a >> 31;
        b = (b ^ w) * 0xC2B2AE3D27D4EB4Full; b ^= b >> 29;
    }
    for (; i < n; i++)
        a = (a ^ p[i]) * 0x100000001B3ull;
    return vc_mix(a, b);
}

/* Where in the current slot's buffer a span of guest memory is drawn from:
 * its kept copy, or a new one in the slot's region; 0xFFFFFFFF when the
 * region is full (the caller copies it with the draw, as before). Only after
 * begin_cmd: the slot's earlier frame is finished with the buffer. */
static uint32_t vc_place(VkrContext *c, const uint8_t *src, uint32_t bytes)
{
    VkrFrame *f = &c->fr[c->cur];
    uint32_t h, i, need = (bytes + 8u + 15u) & ~15u, off;
    struct VkrVSpan *e = NULL, *t;
    uint64_t smp;
    if (!f->vc && !(f->vc = (struct VkrVSpan *)calloc(VKR_VC_ENTRIES, sizeof *f->vc)))
        return 0xFFFFFFFFu;
    h = (uint32_t)((((uint64_t)(uintptr_t)src >> 4) ^ ((uint64_t)(uintptr_t)src >> 21)) * 0x9E3779B1u) ^ bytes;
    for (i = 0; i < 8u; i++) {                  /* linear probe; nothing is removed */
        t = &f->vc[(h + i) & (VKR_VC_ENTRIES - 1u)];
        if ((t->src == src && t->bytes == bytes) || !t->src) {
            e = t;
            break;
        }
    }
    if (!e)
        e = &f->vc[h & (VKR_VC_ENTRIES - 1u)];  /* replaced; its copy stays until the region empties */
    smp = vc_sample(src, bytes);
    if (e->src == src && e->bytes == bytes && e->sample == smp) {
        if (c->flip_serial - e->verified < VKR_VC_REVERIFY) {
            c->vc_hits++; c->vc_saved += bytes;
            return e->off;
        }
        c->vc_checked++;
        if (vc_hash(src, bytes) == e->full) {
            e->verified = c->flip_serial;
            c->vc_hits++; c->vc_saved += bytes;
            return e->off;
        }
    }
    /* new or changed: to new space, since a draw recorded earlier in this
     * frame may read the copy there now */
    if (f->vc_next + need > VKR_VC_BYTES) {
        f->vc_full = 1;
        return 0xFFFFFFFFu;
    }
    off = VKR_BUF_BYTES + f->vc_next;
    f->vc_next += need;
    memcpy(c->buf_map + off, src, bytes);
    e->src = src;
    e->bytes = bytes;
    e->off = off;
    e->sample = smp;
    e->full = vc_hash(src, bytes);
    e->verified = c->flip_serial - (h >> 27);   /* staggered: the first full check within 32 flips */
    c->vc_copies++; c->vc_copied += bytes;
    return off;
}

/* XboxNX v0.20.26: vc_place for vertices that come with a number: the caller
 * keeps them converted from one frame to the next, and gives them a new number
 * when the guest changes them, so the copy here needs no check. 0xFFFFFFFF: no
 * room, copy them with the draw. */
static uint32_t vc_by_id(VkrContext *c, uint64_t id, const void *src, uint32_t bytes)
{
    VkrFrame *f = &c->fr[c->cur];
    uint32_t h = (uint32_t)(id * 0x9E3779B97F4A7C15ull >> 40), i, off;
    struct VkrVId *e = NULL;
    if (!f->vi && !(f->vi = (struct VkrVId *)calloc(VKR_VI_ENTRIES, sizeof *f->vi)))
        return 0xFFFFFFFFu;
    for (i = 0; i < 8u; i++) {
        struct VkrVId *t = &f->vi[(h + i) & (VKR_VI_ENTRIES - 1u)];
        if (t->id == id) {
            c->vc_hits++; c->vc_saved += bytes;
            return t->off;
        }
        if (!t->id) {
            e = t;
            break;
        }
    }
    if (!e)
        e = &f->vi[h & (VKR_VI_ENTRIES - 1u)];
    {
        static uint32_t max;
        if (!max) {
            const char *e = getenv("RECOMP_VKR_VC_KB");     /* tests */
            max = e && atoi(e) > 0 ? (uint32_t)atoi(e) << 10 : VKR_VC_BYTES;
        }
        if (f->vc_next + bytes > max) {
            f->vc_full = 1;
            return 0xFFFFFFFFu;
        }
    }
    off = VKR_BUF_BYTES + f->vc_next;
    f->vc_next += (bytes + 15u) & ~15u;
    memcpy(c->buf_map + off, src, bytes);
    e->id = id;
    e->off = off;
    c->vc_copies++; c->vc_copied += bytes;
    return off;
}

/* h2nx: 1 for a draw to leave out while its pipeline compiles. Where a
 * light reaches a model the game draws the model again, twice: into alpha
 * alone (how much of the light arrives), then added to the picture, times
 * that alpha. New ones come a dozen at a time, and the pipeline that
 * interprets both programs takes 5-10 ms of the GPU for each on the Switch:
 * run 56 went to 4.5 fps for six seconds at the first such light in
 * Metropolis. Left out, the model lacks that light until its pipeline is
 * there. Only passes that just add light or just write alpha, with no depth
 * write, and big enough to matter; and once an alpha pass is left out, what
 * would be added through the alpha it did not write is left out too.
 * RECOMP_VKR_LIGHT_WAITS=0: everything is drawn, as before. */
static int light_waits(VkrContext *c, const VkrDrawState *st, uint32_t nidx)
{
    static int on = -1;
    static uint32_t flip;
    int wait = c->pipe_kind == 1 && nidx >= 96;      /* (get_pipeline) both interpreted */
    if (on < 0) {
        const char *e = getenv("RECOMP_VKR_LIGHT_WAITS");
        on = !(e && *e == '0');
    }
    if (!on || (st->depth_test && st->depth_write))
        return 0;
    if (flip != c->flip_serial) {
        flip = c->flip_serial;
        s_stale = 0;
    }
    if (st->write_mask == 8)                    /* into alpha alone */
        s_stale = wait |= s_stale && st->blend_enable;
    else if (st->blend_enable && st->blend_eq == 0x8006 && st->blend_dst == 1)          /* added */
        wait |= s_stale && st->blend_src == 0x0304;                    /* times the alpha there */
    else
        wait = 0;
    if (wait)
        c->n_draw_waits++;
    return wait;
}

static int draw_vsh_any(VkrContext *c, const float *in, uint32_t nverts, uint32_t nin, const VshRaw *raw,
                        const uint32_t *prog, uint32_t nins, uint32_t prog_hash,
                        const float (*consts)[4], uint32_t consts_gen, const uint32_t *idx, uint32_t nidx,
                        const VkrDrawState *st)
{
    uint32_t const_n = nins ? vsh_const_count(c, prog, nins, prog_hash) : 1;
    uint32_t vb, ib, ub, end, po, co, ho = 0;
    uint32_t hdr_abs[100], vdst[16], vrel[16], vkept = 0;   /* raw: see the layout below */
    /* raw: 8 spare bytes, the shader reads whole words past an odd end */
    uint32_t in_bytes = raw ? (raw->total + 8 + 15) & ~15u : nverts * (nin ? nin : 1) * 16, prog_bytes = nins * 32;
    VkPipeline pipe;
    uint32_t pcu[4];
    int fresh;

    {
        int vi = nins ? -1 : (int)prog_hash;    /* XboxNX: nins 0, un programa de vkr_vsh_register */
        if (vi >= 0) const_n = s_dyn[vi].consts;
        pipe = get_pipeline(c, st, vi >= 0 ? 2 + vi : 1);
        if (vi >= 0 && pipe) c->vs_prog_draws++; else c->vs_interp_draws++;
    }
    if (!pipe) return 0;
    if (light_waits(c, st, nidx))
        return 1;
    if ((!c->white || !c->white_cube || (st->vol == 1 && !c->white_vol)) && !ensure_white(c, st->vol == 1))
        return 0;
    if (!begin_cmd(c)) return 0;
    begin_pass(c);
    if (c->vsh_serial != c->upload_serial) {
        c->vsh_serial = c->upload_serial;
        c->vsh_const_off = c->vsh_prog_off = c->vsh_hdr_off = 0xFFFFFFFFu;
    }
    end = (c->buf_used + 15) & ~15u;
    co = c->vsh_const_off;
    /* the constants changed since the upload (the toolkit counts the writes
     * that change one): comparing the 3 KB here for every draw, and keeping a
     * copy to compare with, was more memory traffic than the vertices */
    {
        /* RECOMP_VSH_CONSTS_GEN=0: uploaded for every draw (to rule the count out) */
        static int gen_on = -1;
        if (gen_on < 0) {
            const char *e = getenv("RECOMP_VSH_CONSTS_GEN");
            gen_on = !(e && *e == '0');
        }
        if (!gen_on)
            co = 0xFFFFFFFFu;
    }
    if (co == 0xFFFFFFFFu || c->vsh_consts_gen != consts_gen || c->vsh_consts_n < const_n) {
        co = end;
        end += const_n * 16;
    }
    po = c->vsh_prog_off;
    if (po == 0xFFFFFFFFu || c->vsh_prog_hash != prog_hash || c->vsh_prog_n != nins) {
        po = end;
        end += prog_bytes;
    }
    if (raw) {
        /* Each stream kept in the slot's region (vc_place) or copied after
         * vb with the draw; the header then names absolute byte offsets in
         * the buffer, so the shader's base is 0. */
        uint32_t s, rel = 0, cp = 0;
        for (s = 0; s < raw->n; s++) {
            uint32_t o = 0xFFFFFFFFu, pad = (raw->bytes[s] + 3u) & ~3u;
            if (c->vc_on && ((raw->keep >> s) & 1u) && raw->bytes[s] >= VKR_VC_MIN)
                o = vc_place(c, raw->data[s], raw->bytes[s]);
            vrel[s] = rel;
            rel += pad;
            if (o != 0xFFFFFFFFu) {
                vdst[s] = o;
                vkept |= 1u << s;
            } else {
                vdst[s] = cp;
                cp += pad;
            }
        }
        in_bytes = (cp + 8u + 15u) & ~15u;
    }
    vb = end;
    int kept = 0;
    if (!raw && st->vs_id && c->vs_kept[st->vs_id & 2047u].id == st->vs_id
        && c->vs_kept[st->vs_id & 2047u].serial == c->upload_serial) {
        vb = c->vs_kept[st->vs_id & 2047u].off;
        kept = 1;
        c->vs_kept_hits++;
    } else if (!raw && st->vs_id && st->vs_keep && c->vc_on) {
        uint32_t o = vc_by_id(c, st->vs_id, in, in_bytes);
        if (o != 0xFFFFFFFFu) {
            vb = o;
            kept = 1;
            c->vs_kept_hits++;
        }
    }
    ib = kept ? end : vb + in_bytes;
    end = ib + nidx * 4;
    if (raw) {
        uint32_t k, s;
        memcpy(hdr_abs, raw->hdr, sizeof hdr_abs);
        for (s = 0; s < raw->n; s++)
            if (!((vkept >> s) & 1u))
                vdst[s] += vb;
        for (k = 0; k < 16u; k++) {
            uint32_t o = hdr_abs[16 + k];
            if ((hdr_abs[k] & 15u) == 0u)
                continue;                   /* read from the header itself */
            for (s = 0; s < raw->n; s++)
                if (o >= vrel[s] && o < vrel[s] + ((raw->bytes[s] + 3u) & ~3u))
                    break;
            hdr_abs[16 + k] = s < raw->n ? vdst[s] + (o - vrel[s]) : vb + o;
        }
        ho = c->vsh_hdr_off;
        if (ho == 0xFFFFFFFFu || memcmp(c->vsh_hdr, hdr_abs, sizeof c->vsh_hdr)) {
            ho = (end + 15u) & ~15u;
            end = ho + (uint32_t)sizeof c->vsh_hdr;
        }
    }
    ub = ubo_place(c, st, &end, &fresh);
    if (end > VKR_BUF_BYTES) {
        up_full(c, end - c->buf_used);
        return 0;
    }
    if (co != c->vsh_const_off) {
        memcpy(c->buf_map + co, consts, const_n * 16);
        c->vsh_consts_gen = consts_gen;
        c->vsh_consts_n = const_n;
        c->vsh_const_off = co;
    }
    if (po != c->vsh_prog_off) {
        memcpy(c->buf_map + po, prog, prog_bytes);
        c->vsh_prog_off = po;
        c->vsh_prog_hash = prog_hash;
        c->vsh_prog_n = nins;
    }
    if (raw) {
        uint32_t s;
        if (ho != c->vsh_hdr_off) {
            memcpy(c->buf_map + ho, hdr_abs, sizeof c->vsh_hdr);
            memcpy(c->vsh_hdr, hdr_abs, sizeof c->vsh_hdr);
            c->vsh_hdr_off = ho;
        }
        for (s = 0; s < raw->n; s++)
            if (!((vkept >> s) & 1u))
                memcpy(c->buf_map + vdst[s], raw->data[s], raw->bytes[s]);
    } else if (!kept) {
        memcpy(c->buf_map + vb, in, in_bytes);
        if (st->vs_id) {
            c->vs_kept[st->vs_id & 2047u].id = st->vs_id;
            c->vs_kept[st->vs_id & 2047u].serial = c->upload_serial;
            c->vs_kept[st->vs_id & 2047u].off = vb;
        }
    }
    memcpy(c->buf_map + ib, idx, nidx * 4);
    ubo_commit(c, st, ub, fresh);
    c->up_draw += end - c->buf_used;
    c->buf_used = end;

    pcu[0] = vb / 16; pcu[1] = nin ? nin : 1; pcu[2] = po / 16; pcu[3] = co / 16;
    if (raw) {                          /* xbox_vsh.vert: the header, and the block behind the top bit */
        pcu[0] = ho / 16;
        pcu[1] = 0x80000000u;           /* base 0: the header's offsets are absolute */
    }
    bind_draw_state(c, st, pipe, ub, pcu);
    /* gl_VertexIndex stays the index itself (vertexOffset 0): the program
     * fetches its inputs from pcu[0] in the storage buffer. */
    vkCmdDrawIndexed(c->cmd, nidx, 1, ib / 4, 0, 0);
    prof_mark(c, st, nidx, 1);
    return 1;
}

/* Widescreen target: 1 = pillarbox (narrow every vertex to the 4:3 middle),
 * 0 = widescreen (only 2D ones). */
void vkr_set_pillarbox(VkrContext *c, int on)
{
    float v = on && c->squeeze2d != 1.0f ? 1.0f : 0.0f;
    if (v != c->squeeze_all) {
        c->squeeze_all = v;
        apply_scissor(c);
    }
}

void vkr_set_present_fill(VkrContext *c, int on) { c->present_fill = on; }

/* The target's shape (width / height): wider than 4:3 widens the target
 * and narrows 2D back to 4:3; anything else is the plain 4:3 target. Takes
 * effect at the next vkr_set_target. */
void vkr_set_aspect(VkrContext *c, float aspect)
{
    c->scale_x = c->scale;
    c->squeeze2d = 1.0f;
    if (aspect > 4.0f / 3.0f + 0.01f) {
        float f = aspect * 0.75f;
        c->scale_x = c->scale * f;
        c->squeeze2d = 1.0f / f;
    }
}

/* Docked / handheld (vkr_backend.c, between frames): the internal
 * resolution as a scale of the guest's 480 lines, and on the Switch the
 * window / swapchain size. A new scale rebuilds the targets (the frame after
 * starts blank); a new window size destroys the swapchain, sets the window's
 * dimensions and lets the next present build it again at that size. 1 if
 * anything changed. */
int vkr_set_display(VkrContext *c, uint32_t win_w, uint32_t win_h, float scale)
{
    return vkr_set_display_xy(c, win_w, win_h,
                              c->scale > 0.0f ? scale * c->scale_x / c->scale : scale,  /* the widescreen factor kept */
                              scale);
}

/* h2nx: the resolution across and down apart (a 4:3 frame the game means
 * for a 16:9 screen, drawn at the screen's own shape). */
int vkr_set_display_xy(VkrContext *c, uint32_t win_w, uint32_t win_h, float scale_x, float scale)
{
    int changed = 0;
#if defined(__SWITCH__)
    if (!c->pr_on)          /* the CPU presenter: a fixed 1280x720 framebuffer */
        return 0;
#endif
    if (scale >= 0.5f && scale <= 8.0f && scale_x >= 0.5f && scale_x <= 8.0f
        && (fabsf(scale - c->scale) > 0.001f || fabsf(scale_x - c->scale_x) > 0.001f)) {
        /* XboxNX v0.20.51: what is on the frame goes to the new one: a title
         * that draws only what changes (menus, loading screens) had it black. */
        VkImage old = VK_NULL_HANDLE;
        VkDeviceMemory old_mem = VK_NULL_HANDLE;
        VkImageView old_view = VK_NULL_HANDLE;
        uint32_t osw, osh, i;
        vkr_offscreen_done(c);          /* h2nx: c->scale is the frame's, not an offscreen target's */
        zeta_release(c);
        if (c->color)
            flush_wait(c);
        wait_all_free(c);               /* and no frame is still being read back (it frees their buffers) */
        vkDeviceWaitIdle(c->dev);
        osw = c->sw; osh = c->sh;
        for (i = 0; i < (uint32_t)c->nzeta; ) {     /* depth buffers of the old size: no use to anyone, and there are 8 */
            struct VkrZeta *z = &c->zeta[i];
            if (z->sw != osw || z->sh != osh) { i++; continue; }
            zeta_tex_free(c, z);
            vkDestroyImageView(c->dev, z->view, NULL);
            vkDestroyImage(c->dev, z->img, NULL);
            vkFreeMemory(c->dev, z->mem, NULL);
            c->nzeta--;
            if (i != (uint32_t)c->nzeta)
                *z = c->zeta[c->nzeta];
            memset(&c->zeta[c->nzeta], 0, sizeof c->zeta[0]);
        }
        c->scale = scale;
        c->scale_x = scale_x;
        if (c->color && c->w && c->h) {
            if (c->color_valid && c->samples == VK_SAMPLE_COUNT_1_BIT) {
                old = c->color; old_mem = c->color_mem; old_view = c->color_view;
                c->color = VK_NULL_HANDLE; c->color_mem = VK_NULL_HANDLE; c->color_view = VK_NULL_HANDLE;
            }
            if (!vkr_retarget(c, c->w, c->h, c->zmax))
                vk_say("[VKR] display: the %.2fx target could not be made\n", scale);
            else if (old && begin_cmd(c)) {
                blit_whole(c, old, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, osw, osh,
                           c->color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, c->sw, c->sh);
                c->color_valid = c->depth_fresh = flush_wait(c);
            }
            if (old) {
                vkDeviceWaitIdle(c->dev);
                vkDestroyImageView(c->dev, old_view, NULL);
                vkDestroyImage(c->dev, old, NULL);
                vkFreeMemory(c->dev, old_mem, NULL);
            }
        }
        changed = 1;
    }
#if defined(__SWITCH__)
    if (win_w && win_h && c->pr_on && c->swap
        && (win_w != c->swap_ext.width || win_h != c->swap_ext.height)) {
        uint32_t i, rc;
        vkDeviceWaitIdle(c->dev);
        for (i = 0; i < c->swap_n; i++) {
            if (c->swap_view[i]) vkDestroyImageView(c->dev, c->swap_view[i], NULL);
            c->swap_view[i] = VK_NULL_HANDLE;
        }
        c->swap_n = 0;
        vkDestroySwapchainKHR(c->dev, c->swap, NULL);
        c->swap = VK_NULL_HANDLE;
        rc = nwindowSetDimensions(nwindowGetDefault(), win_w, win_h);
        vk_say("[VKR] display: window %ux%u%s\n", win_w, win_h,
                rc ? " (refused: the swapchain keeps its size)" : "");
        c->pr_recreate = 1;
        changed = 1;
    }
#else
    (void)win_w; (void)win_h;
#endif
    return changed;
}

uint32_t vkr_width(const VkrContext *c) { return c->w; }
uint32_t vkr_height(const VkrContext *c) { return c->h; }

/* At a flip, c->color in TRANSFER_SRC: crt_in = c->color with mips, then
 * crt.frag into crt_out, left in TRANSFER_SRC for the read-back. */
static void crt_pass(VkrContext *c, VkImage src)
{
    VkImageCopy ic = {0};
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    VkDescriptorImageInfo dii = {c->crt_samp, c->crt_in_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    VkViewport vp;
    VkRect2D sc = {{0, 0}, {c->sw, c->sh}};
    struct { float rect[4], tsize[2], curv, scan, mask, vig, ab, glow, bright, time,
             mpitch, lines, flicker, noise; } pc;
    int32_t mw = (int32_t)c->sw, mh = (int32_t)c->sh;
    uint32_t i;

    barrier_mips(c, c->crt_in, 0, c->crt_levels,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.extent.width = c->sw; ic.extent.height = c->sh; ic.extent.depth = 1;
    vkCmdCopyImage(c->cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   c->crt_in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    for (i = 1; i < c->crt_levels; i++) {
        VkImageBlit bl = {0};
        barrier_mips(c, c->crt_in, i - 1, 1,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bl.srcSubresource.layerCount = 1;
        bl.srcSubresource.mipLevel = i - 1;
        bl.dstSubresource = bl.srcSubresource; bl.dstSubresource.mipLevel = i;
        bl.srcOffsets[1].x = mw; bl.srcOffsets[1].y = mh; bl.srcOffsets[1].z = 1;
        mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
        bl.dstOffsets[1].x = mw; bl.dstOffsets[1].y = mh; bl.dstOffsets[1].z = 1;
        vkCmdBlitImage(c->cmd, c->crt_in, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       c->crt_in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
    }
    barrier_mips(c, c->crt_in, c->crt_levels - 1, 1,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier_mips(c, c->crt_in, 0, c->crt_levels,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(c, c->crt_out, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    /* The picture: the 4:3 middle when pillarboxed, else the whole target. */
    pc.rect[2] = c->squeeze_all > 0.5f ? (float)c->w * c->scale : (float)c->sw;
    pc.rect[3] = (float)c->sh;
    pc.rect[0] = ((float)c->sw - pc.rect[2]) * 0.5f;
    pc.rect[1] = 0.0f;
    pc.tsize[0] = (float)c->sw; pc.tsize[1] = (float)c->sh;
    pc.curv = c->crt_p[0];
    pc.scan = c->crt_p[1]; pc.mask = c->crt_p[2]; pc.vig = c->crt_p[3];
    pc.ab = c->crt_p[4]; pc.glow = c->crt_p[5]; pc.bright = c->crt_p[6];
    pc.time = (float)(vkr_now_ms() * 1e-3);
    /* One RGB triad per guest pixel (auto), at least 3 target pixels: a
     * slot under one pixel wide only aliases. */
    pc.mpitch = c->crt_p[7] > 0.0f ? c->crt_p[7] : pc.rect[2] / (float)c->w;
    if (pc.mpitch < 3.0f) pc.mpitch = 3.0f;
    pc.lines = (float)c->h;          /* the guest's scanlines */
    pc.flicker = c->crt_p[8]; pc.noise = c->crt_p[9];

    ca.imageView = c->crt_out_view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color.float32[3] = 1.0f;
    ri.renderArea = sc; ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c->cmd, &ri);
    vp.x = pc.rect[0]; vp.y = 0.0f; vp.width = pc.rect[2]; vp.height = pc.rect[3];
    vp.minDepth = 0.0f; vp.maxDepth = 1.0f;
    vkCmdSetViewport(c->cmd, 0, 1, &vp);
    vkCmdSetScissor(c->cmd, 0, 1, &sc);
    vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->crt_pipe);
    w.dstBinding = 0; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &dii;
    vkCmdPushDescriptorSet(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->crt_layout, 0, 1, &w);
    vkCmdPushConstants(c->cmd, c->crt_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vkCmdDraw(c->cmd, 3, 1, 0, 0);
    vkCmdEndRendering(c->cmd);
    barrier(c, c->crt_out, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
}

/* RECOMP_MBLUR: scene.frag into c->color, on a frame with a camera; it reads
 * a copy of the frame (sc_in) and the depth. c->color in COLOR_ATTACHMENT
 * and depth in DEPTH_ATTACHMENT before and after. */
static void scene_pass(VkrContext *c)
{
    static const uint32_t bind[3] = {0, 1, 4};   /* img, dep, S */
    VkDescriptorImageInfo ii[2];
    VkDescriptorBufferInfo bi;
    VkWriteDescriptorSet wr[3];
    VkImageCopy ic = {0};
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    VkViewport vp = {0, 0, (float)c->sw, (float)c->sh, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {c->sw, c->sh}};
    float u[68];
    uint32_t off = (c->buf_used + 255) & ~255u, k;
    if (off + sizeof u > VKR_BUF_BYTES)
        return;
    memcpy(u, c->cam.inv_m, 64);
    memcpy(u + 16, c->cam.prev_m, 64);
    u[32] = c->sc_p[0]; u[33] = c->sc_p[1]; u[34] = c->sc_p[2]; u[35] = c->tags ? 1.0f : 0.0f;
    u[36] = (float)c->w; u[37] = (float)c->h; u[38] = 1.0f / c->scale_x; u[39] = 1.0f / c->scale;
    u[40] = c->zmax; u[41] = (float)c->sw; u[42] = (float)c->sh;
    u[43] = (float)((long long)vkr_now_ms() % 100000) * 1e-3f;
    u[44] = c->sc_p[3]; u[45] = c->sc_p[4]; u[46] = u[47] = 0.0f;
    {
        /* speed blur: none below s0, full from s1 (smoothstep) */
        float t = c->sc_p[7] > c->sc_p[6] ? (c->cam.speed - c->sc_p[6]) / (c->sc_p[7] - c->sc_p[6]) : 0.0f;
        t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        u[48] = c->cam.foe[0]; u[49] = c->cam.foe[1];
        u[50] = c->cam.speed > 0.0f ? c->sc_p[5] * t * t * (3.0f - 2.0f * t) : 0.0f;
        u[51] = c->sc_p[8];
    }
    for (k = 0; k < 8; k++) {           /* the riders' own motion (tags 1..7) */
        u[52 + 2 * k] = c->cam.rider_v[k][0];
        u[53 + 2 * k] = c->cam.rider_v[k][1];
    }
    memcpy(c->buf_map + off, u, sizeof u);
    c->buf_used = off + (uint32_t)sizeof u;

    /* the frame so far, copied for the pass to read */
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, c->sc_in, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.extent.width = c->sw; ic.extent.height = c->sh; ic.extent.depth = 1;
    if (c->samples != VK_SAMPLE_COUNT_1_BIT) {
        /* MSAA: the pass reads the resolved frame (a multisampled image
         * cannot be copied into a plain one) */
        VkImageResolve rv = {0};
        rv.srcSubresource = ic.srcSubresource; rv.dstSubresource = ic.dstSubresource;
        rv.extent = ic.extent;
        vkCmdResolveImage(c->cmd, c->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          c->sc_in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rv);
    } else
        vkCmdCopyImage(c->cmd, c->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       c->sc_in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    barrier(c, c->sc_in, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    barrier(c, c->depth, ds_aspect(c),
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    ii[0].sampler = c->sc_lin; ii[0].imageView = c->sc_in_view;
    ii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ii[1].sampler = c->sc_near; ii[1].imageView = c->depth_sview;
    ii[1].imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    bi.buffer = c->buf; bi.offset = off; bi.range = sizeof u;
    memset(wr, 0, sizeof wr);
    for (k = 0; k < 3; k++) {
        wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[k].dstBinding = bind[k]; wr[k].descriptorCount = 1;
        wr[k].descriptorType = k < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                     : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (k < 2) wr[k].pImageInfo = &ii[k]; else wr[k].pBufferInfo = &bi;
    }
    ca.imageView = c->color_view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea = sc; ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c->cmd, &ri);
    vkCmdSetViewport(c->cmd, 0, 1, &vp);
    vkCmdSetScissor(c->cmd, 0, 1, &sc);
    vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->sc_pipe);
    vkCmdPushDescriptorSet(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->sc_layout, 0, 3, wr);
    vkCmdDraw(c->cmd, 3, 1, 0, 0);
    vkCmdEndRendering(c->cmd);

    barrier(c, c->depth, ds_aspect(c),
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
}

/* Before the first 2D draw after the world (vkr_backend.c): the scene pass
 * on what is drawn so far, so the HUD is drawn on top of it untouched.
 * Once per frame; a frame that never gets here has it at the flip. */
void vkr_scene_run(VkrContext *c)
{
    if (!c->scene || !c->cam_valid || c->cam.off || c->scene_done || !c->sc_in || !c->recording)
        return;
    if (c->cur_off >= 0)
        return;                          /* drawing a shadow map: the frame comes later */
    end_pass(c);
    scene_pass(c);
    c->scene_done = 1;
}

/* ── Speed lines (SSX3NX_BOOST_LINES) ──────────────────────────────────
 * speedlines.frag as a fullscreen triangle (crt.vert), blended over the
 * frame (premultiplied white): thin rays around the screen edges. No
 * descriptors, a 32-byte push constant. */
static int make_speedlines(VkrContext *c)
{
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineShaderStageCreateInfo stg[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, 0, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "main", 0},
    };
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkShaderModule vs = shader(c, crt_vert_spv, crt_vert_spv_len);
    VkShaderModule fs = shader(c, speedlines_frag_spv, speedlines_frag_spv_len);
    VkResult r;
    if (!vs || !fs) {
        if (vs) vkDestroyShaderModule(c->dev, vs, NULL);
        if (fs) vkDestroyShaderModule(c->dev, fs, NULL);
        return 0;
    }
    {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                          VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        di.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
        di.bindingCount = 1; di.pBindings = &b;
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateDescriptorSetLayout(c->dev, &di, NULL, &c->sl_dsl) != VK_SUCCESS
            || vkCreateSampler(c->dev, &si, NULL, &c->sl_lin) != VK_SUCCESS) {
            vkDestroyShaderModule(c->dev, vs, NULL); vkDestroyShaderModule(c->dev, fs, NULL);
            return 0;
        }
    }
    li.setLayoutCount = 1; li.pSetLayouts = &c->sl_dsl;
    li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(c->dev, &li, NULL, &c->sl_layout) != VK_SUCCESS) {
        vkDestroyShaderModule(c->dev, vs, NULL); vkDestroyShaderModule(c->dev, fs, NULL);
        return 0;
    }
    stg[0].module = vs; stg[1].module = fs;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    ms.rasterizationSamples = c->samples;   /* into the (MSAA) colour target */
    cba.blendEnable = VK_TRUE;               /* premultiplied: rgb*1 + dst*(1-a) */
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;   /* keep the frame's alpha (tags) */
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = 0xF;
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &cf;
    pi.pNext = &ri; pi.stageCount = 2; pi.pStages = stg;
    pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
    pi.pRasterizationState = &rs; pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = c->sl_layout;
    r = pipe_create(c, &pi, 0, &c->sl_pipe);
    vkDestroyShaderModule(c->dev, vs, NULL);
    vkDestroyShaderModule(c->dev, fs, NULL);
    if (r != VK_SUCCESS) {
        c->sl_pipe = VK_NULL_HANDLE;
        return 0;
    }
    vk_say("[VKR] boost speed lines ready (SSX3NX_BOOST_LINES)\n");
    return 1;
}

/* Speed lines over the frame drawn so far: strength 0..1 (0 = nothing),
 * time in seconds (they flicker and run outwards), the focus (where the
 * rays come from) as a fraction of the frame. Before the HUD (vkr_backend.c
 * scene_before_2d). */
void vkr_speedlines(VkrContext *c, float strength, float t, float fx, float fy)
{
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    VkViewport vp = {0, 0, (float)c->sw, (float)c->sh, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {c->sw, c->sh}};
    VkImageCopy ic = {0};
    VkDescriptorImageInfo ii;
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    VkImageView src_view = c->sc_in_view;   /* or the half-size copy */
    float pc[8];
    if (strength <= 0.001f || !c->recording || c->cur_off >= 0 || !c->color_valid || !c->sc_in)
        return;
    if (!c->sl_tried) {
        c->sl_tried = 1;
        if (!make_speedlines(c))
            vk_say("[VKR] boost speed lines: pipeline failed, off\n");
    }
    if (!c->sl_pipe)
        return;
    end_pass(c);
    if (c->sl_noblur) {
        /* lines only: the frame copy is never read, just a valid binding */
        barrier(c, c->sc_in, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        goto bind;
    }
    /* the frame so far, copied for the edge blur to read (as scene_pass) */
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.extent.width = c->sw; ic.extent.height = c->sh; ic.extent.depth = 1;
    if (c->sl_half && c->samples == VK_SAMPLE_COUNT_1_BIT) {
        /* half size: one filtered blit straight from the frame */
        VkImageBlit bl = {0};
        bl.srcSubresource = ic.srcSubresource; bl.dstSubresource = ic.dstSubresource;
        bl.srcOffsets[1].x = (int32_t)c->sw; bl.srcOffsets[1].y = (int32_t)c->sh; bl.srcOffsets[1].z = 1;
        bl.dstOffsets[1].x = (int32_t)(c->sw / 2); bl.dstOffsets[1].y = (int32_t)(c->sh / 2);
        bl.dstOffsets[1].z = 1;
        barrier(c, c->sl_half, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdBlitImage(c->cmd, c->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       c->sl_half, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        barrier(c, c->sl_half, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        src_view = c->sl_half_view;
    } else {
        barrier(c, c->sc_in, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        if (c->samples != VK_SAMPLE_COUNT_1_BIT) {
            VkImageResolve rv = {0};
            rv.srcSubresource = ic.srcSubresource; rv.dstSubresource = ic.dstSubresource;
            rv.extent = ic.extent;
            vkCmdResolveImage(c->cmd, c->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              c->sc_in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rv);
        } else
            vkCmdCopyImage(c->cmd, c->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->sc_in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
        barrier(c, c->sc_in, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
bind:
    ii.sampler = c->sl_lin; ii.imageView = src_view;
    ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    wr.dstBinding = 0; wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii;
    pc[0] = strength; pc[1] = t; pc[2] = fx * (float)c->sw; pc[3] = fy * (float)c->sh;
    pc[4] = (float)c->sw; pc[5] = (float)c->sh; pc[6] = (float)c->sh / 720.0f;
    pc[7] = c->sl_noblur ? 0.0f : 1.0f;     /* the edge blur on */
    ca.imageView = c->color_view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea = sc; ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c->cmd, &ri);
    vkCmdSetViewport(c->cmd, 0, 1, &vp);
    vkCmdSetScissor(c->cmd, 0, 1, &sc);
    vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->sl_pipe);
    vkCmdPushDescriptorSet(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->sl_layout, 0, 1, &wr);
    vkCmdPushConstants(c->cmd, c->sl_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vkCmdDraw(c->cmd, 3, 1, 0, 0);
    vkCmdEndRendering(c->cmd);
    /* the next draw begins a pass again (begin_pass: bindings unknown) */
}

/* 1: the next flip is rendered but not shown (vkr_flip_submit): the screen
 * keeps the last frame (a transition's black frame). Swapchain path only. */
void vkr_set_hold(VkrContext *c, int hold)
{
    c->pr_hold = hold;
}


/* ── h2nx: the picture as a big tube television shows it ─────────────
 *
 * Docked (nx_vk_backend.c display_follow). Halo 2's 640x480 was drawn for one:
 * its hard edges, few colours and lights were blended, warmed and set glowing
 * by the cable and the tube (docs/superpowers/specs/
 * 2026-12-10-docked-tube-tv-design.md). The frame goes through
 *   tube_sig.frag   the signal, 640x480, as the square root of its light
 *   tube_down.frag  that light in five sizes, 320x240 to 20x15
 *   tube_up.frag    and back up, one glow, near and far
 *   tube.frag       the lines, the glow, the phosphors and the mask, or
 *   tube_hd.frag    over a frame drawn above 640x480: its light and glow alone
 * H2NX_TUBE_PARAMS=<name>=<value>,... changes the strengths. */
#define TUBE_SIG_W 640u
#define TUBE_SIG_H 480u
static const char *const tube_names[16] = {
    "soft", "sharp", "flicker", "colour", "gamma", "mask", "wash", "beam",
    "swell", "lift", "lines", "bright", "near", "mid", "far", "veil"};
/* Measured or the game's own: flicker (the Xbox's filter 3, three lines),
 * gamma (ITU-R BT.1886's 2.4), and near + mid + far + veil (the glow: a black
 * spot a centimetre across on a white 27-inch tube at 1/25 of the white, as
 * Flynn and Badano measured a colour monitor, 1999). Judged by eye: the rest.
 * The mask is nearly nothing: at the distance of a couch a set's 0.75 mm
 * stripes were at the limit of the eye, and these are three of the screen's
 * pixels. */
static const float tube_def[16] = {
    0.18f, 0.03f, 0.50f, 1.00f, 2.40f, 0.06f, 0.6f, 0.42f,
    0.22f, 0.029f, 0.65f, 1.03f, 0.020f, 0.006f, 0.015f, 0.012f};

static VkPipeline tube_pipe(VkrContext *c, VkShaderModule vs, const unsigned char *code, size_t len,
                            VkFormat fmt, int add)
{
    VkPipelineShaderStageCreateInfo stg[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, 0, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "main", 0},
    };
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkShaderModule fs = shader(c, code, len);
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r;
    if (!fs)
        return VK_NULL_HANDLE;
    stg[0].module = vs; stg[1].module = fs;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    cba.colorWriteMask = 0xF;
    if (add) {                          /* what comes + what is there * the blend constant */
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
        cba.colorBlendOp = cba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    dy.dynamicStateCount = add ? 3 : 2; dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &fmt;
    pi.pNext = &ri; pi.stageCount = 2; pi.pStages = stg;
    pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
    pi.pRasterizationState = &rs; pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = c->tube.layout;
    r = pipe_create(c, &pi, 0, &p);
    vkDestroyShaderModule(c->dev, fs, NULL);
    if (r != VK_SUCCESS) {
        vk_failed("vkCreateGraphicsPipelines (tube)", r, __FILE__, __LINE__);
        return VK_NULL_HANDLE;
    }
    return p;
}

static void tube_size(int k, uint32_t *w, uint32_t *h)
{
    *w = k ? 640u >> k : TUBE_SIG_W;
    *h = k ? 480u >> k : TUBE_SIG_H;
}

static int tube_build(VkrContext *c, VkFormat out)
{
    VkShaderModule vs = VK_NULL_HANDLE;
    int k;
    if (!c->tube.layout) {
        VkDescriptorSetLayoutBinding b[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        VkPhysicalDeviceProperties pp;
        char buf[512], *tok, *save = NULL;
        const char *e = getenv("H2NX_TUBE_PARAMS");
        memcpy(c->tube.par, tube_def, sizeof tube_def);
        if (e) {
            snprintf(buf, sizeof buf, "%s", e);
            for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                char *eq = strchr(tok, '=');
                if (!eq) continue;
                *eq = 0;
                for (k = 0; k < 16; k++)
                    if (!strcmp(tok, tube_names[k]))
                        c->tube.par[k] = (float)atof(eq + 1);
            }
        }
        di.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
        di.bindingCount = 2; di.pBindings = b;
        CK(vkCreateDescriptorSetLayout(c->dev, &di, NULL, &c->tube.dsl));
        li.setLayoutCount = 1; li.pSetLayouts = &c->tube.dsl;
        li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pcr;
        CK(vkCreatePipelineLayout(c->dev, &li, NULL, &c->tube.layout));
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        CK(vkCreateSampler(c->dev, &si, NULL, &c->tube.lin));
        for (k = 0; k < 6; k++) {
            uint32_t w, h;
            tube_size(k, &w, &h);
            if (!make_image(c, k ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                            &c->tube.img[k], &c->tube.mem[k], &c->tube.view[k], w, h))
                return 0;
        }
        vkGetPhysicalDeviceProperties(c->phys, &pp);
        c->tube.ts_period = pp.limits.timestampComputeAndGraphics ? pp.limits.timestampPeriod : 0.0f;
        if (c->tube.ts_period > 0.0f) {
            VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2;
            for (k = 0; k < VKR_FRAMES; k++)
                if (vkCreateQueryPool(c->dev, &qi, NULL, &c->tube.qp[k]) != VK_SUCCESS)
                    c->tube.ts_period = 0.0f;
        }
    }
    if (c->tube.fin && c->tube.fin_fmt == out)
        return 1;
    if (!(vs = shader(c, crt_vert_spv, crt_vert_spv_len)))
        return 0;
    if (!c->tube.sig)
        c->tube.sig = tube_pipe(c, vs, tube_sig_frag_spv, tube_sig_frag_spv_len, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0);
    if (!c->tube.down)
        c->tube.down = tube_pipe(c, vs, tube_down_frag_spv, tube_down_frag_spv_len, VK_FORMAT_R16G16B16A16_SFLOAT, 0);
    if (!c->tube.up)
        c->tube.up = tube_pipe(c, vs, tube_up_frag_spv, tube_up_frag_spv_len, VK_FORMAT_R16G16B16A16_SFLOAT, 1);
    if (c->tube.fin)
        vkDestroyPipeline(c->dev, c->tube.fin, NULL);   /* another format: nothing in flight (a new swapchain) */
    if (c->tube.hd)
        vkDestroyPipeline(c->dev, c->tube.hd, NULL);
    c->tube.fin = tube_pipe(c, vs, tube_frag_spv, tube_frag_spv_len, out, 0);
    c->tube.hd = tube_pipe(c, vs, tube_hd_frag_spv, tube_hd_frag_spv_len, out, 0);
    c->tube.fin_fmt = out;
    vkDestroyShaderModule(c->dev, vs, NULL);
    return c->tube.sig && c->tube.down && c->tube.up && c->tube.fin && c->tube.hd;
}

/* Whether the tube can be drawn onto an image of this format. */
static int tube_ready(VkrContext *c, VkFormat out)
{
    if (!c->tube.on || c->tube.ok < 0)
        return 0;
    if (!c->tube.ok || c->tube.fin_fmt != out) {
        c->tube.ok = tube_build(c, out) ? 1 : -1;
        vk_say("[TUBE] the picture as a tube television shows it: %s\n",
                c->tube.ok > 0 ? "on" : "could not be made, left out");
    }
    return c->tube.ok > 0;
}

static void tube_draw(VkrContext *c, VkPipeline pipe, VkImageView dst, uint32_t w, uint32_t h, int keep, float there,
                      VkImageView src0, VkImageView src1, const float pc[16])
{
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    VkViewport vp = {0, 0, (float)w, (float)h, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {w, h}};
    VkDescriptorImageInfo dii[2];
    VkWriteDescriptorSet wr[2];
    int k;
    ca.imageView = dst; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = keep ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;   /* every pixel is written */
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea = sc; ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    for (k = 0; k < 2; k++) {
        dii[k].sampler = c->tube.lin;
        dii[k].imageView = k && src1 ? src1 : src0;
        dii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        memset(&wr[k], 0, sizeof wr[k]);
        wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[k].dstBinding = (uint32_t)k; wr[k].descriptorCount = 1;
        wr[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr[k].pImageInfo = &dii[k];
    }
    vkCmdBeginRendering(c->cmd, &ri);
    vkCmdSetViewport(c->cmd, 0, 1, &vp);
    vkCmdSetScissor(c->cmd, 0, 1, &sc);
    vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    if (keep) {
        const float k4[4] = { there, there, there, there };
        vkCmdSetBlendConstants(c->cmd, k4);
    }
    vkCmdPushDescriptorSet(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->tube.layout, 0, 2, wr);
    vkCmdPushConstants(c->cmd, c->tube.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64, pc);
    vkCmdDraw(c->cmd, 3, 1, 0, 0);
    vkCmdEndRendering(c->cmd);
}

static void tube_to_draw(VkrContext *c, int k, int keep)
{
    barrier(c, c->tube.img[k], VK_IMAGE_ASPECT_COLOR_BIT,
            keep ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            target_wait(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT), VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
}

static void tube_to_read(VkrContext *c, int k)
{
    barrier(c, c->tube.img[k], VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            target_wait(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT), VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

/* srcv (sw x sh, in SHADER_READ_ONLY) onto dst (W x H, in COLOR_ATTACHMENT). */
static void tube_record(VkrContext *c, VkImageView srcv, uint32_t sw, uint32_t sh, VkImageView dst, uint32_t W, uint32_t H,
                        int slot)
{
    const float *q = c->tube.par;
    float pc[16];
    uint32_t w, h, dw, dh;
    int k;
    if (c->tube.ts_period > 0.0f) {
        uint64_t t[2];
        if (c->tube.q_used[slot]
            && vkGetQueryPoolResults(c->dev, c->tube.qp[slot], 0, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            c->tube.ms += (double)(t[1] - t[0]) * (double)c->tube.ts_period / 1e6;
            c->tube.sum += (double)(t[1] - t[0]) * (double)c->tube.ts_period / 1e6;
            c->tube.n++;
            if (++c->tube.frames == 600) {
                vk_say("[TUBE] %.2f ms of the GPU a frame, %ux%u\n", c->tube.ms / c->tube.frames, W, H);
                c->tube.ms = 0.0;
                c->tube.frames = 0;
            }
        }
        vkCmdResetQueryPool(c->cmd, c->tube.qp[slot], 0, 2);
        vkCmdWriteTimestamp2(c->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, c->tube.qp[slot], 0);
    }
    /* the signal */
    memset(pc, 0, sizeof pc);
    pc[0] = (float)TUBE_SIG_W; pc[1] = (float)TUBE_SIG_H; pc[2] = 1.0f / (float)sw; pc[3] = 1.0f / (float)sh;
    pc[4] = q[0]; pc[5] = q[1]; pc[6] = q[2]; pc[7] = q[3];
    pc[8] = q[4]; pc[9] = q[9];
    tube_to_draw(c, 0, 0);
    tube_draw(c, c->tube.sig, c->tube.view[0], TUBE_SIG_W, TUBE_SIG_H, 0, 0.0f, srcv, VK_NULL_HANDLE, pc);
    tube_to_read(c, 0);
    /* the glow: down */
    for (k = 1; k < 6; k++) {
        tube_size(k - 1, &w, &h);
        tube_size(k, &dw, &dh);
        memset(pc, 0, sizeof pc);
        pc[0] = (float)dw; pc[1] = (float)dh;
        pc[2] = 1.0f / (float)w; pc[3] = 1.0f / (float)h;
        pc[4] = k == 1;
        tube_to_draw(c, k, 0);
        tube_draw(c, c->tube.down, c->tube.view[k], dw, dh, 0, 0.0f, c->tube.view[k - 1], VK_NULL_HANDLE, pc);
        tube_to_read(c, k);
    }
    /* and up: each size's share, the largest (320x240) only as the place they meet */
    for (k = 4; k >= 1; k--) {
        static const int share[6] = { -1, -1, 12, 13, 14, 15 };     /* q[] */
        tube_size(k + 1, &w, &h);
        tube_size(k, &dw, &dh);
        memset(pc, 0, sizeof pc);
        pc[0] = (float)dw; pc[1] = (float)dh;
        pc[2] = 0.5f / (float)w; pc[3] = 0.5f / (float)h;
        pc[4] = k == 4 ? q[share[5]] : 1.0f;
        tube_to_draw(c, k, 1);
        tube_draw(c, c->tube.up, c->tube.view[k], dw, dh, 1, k == 1 ? 0.0f : q[share[k]], c->tube.view[k + 1], VK_NULL_HANDLE, pc);
        tube_to_read(c, k);
    }
    if (sw >= 960 || sh >= 720) {
        memset(pc, 0, sizeof pc);
        pc[0] = (float)W; pc[1] = (float)H; pc[2] = 1.0f / (float)sw; pc[3] = 1.0f / (float)sh;
        pc[4] = q[4]; pc[5] = q[9]; pc[6] = 1.0f;
        pc[8] = q[12] + q[13] + q[14] + q[15]; pc[10] = 1.0f; pc[11] = 1.0f / 2.2f;
        tube_draw(c, c->tube.hd, dst, W, H, 0, 0.0f, srcv, c->tube.view[1], pc);
        goto timed;
    }
    /* the tube */
    memset(pc, 0, sizeof pc);
    pc[0] = (float)W; pc[1] = (float)H; pc[2] = (float)TUBE_SIG_H;
    pc[4] = H >= 1080 ? q[5] : q[5] * 0.5f;             /* three pixels a trio: coarse at 720 lines */
    pc[5] = q[6]; pc[6] = q[7]; pc[7] = q[8];
    pc[8] = q[12] + q[13] + q[14] + q[15];             /* what the glass scatters, the spot loses */
    pc[9] = q[10]; pc[10] = q[11]; pc[11] = 1.0f / 2.2f;
    pc[12] = pc[13] = pc[14] = 1.0f;
    tube_draw(c, c->tube.fin, dst, W, H, 0, 0.0f, c->tube.view[0], c->tube.view[1], pc);
timed:
    if (c->tube.ts_period > 0.0f) {
        vkCmdWriteTimestamp2(c->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, c->tube.qp[slot], 1);
        c->tube.q_used[slot] = 1;
    }
}

void vkr_set_tube(VkrContext *c, int on) { c->tube.on = on; }
int vkr_presenting(const VkrContext *c) { return c->pr_on; }

/* Tests (desktop): the next frame read back also as the tube shows it,
 * W x H, into a .ppm file. */
void vkr_tube_shot(VkrContext *c, const char *path, uint32_t W, uint32_t H)
{
    c->tube.shot = path;
    c->tube.sw = W; c->tube.sh = H;
}


/* ── Switch: the swapchain (see VkrContext.present) ─────────────────── */
#if defined(__SWITCH__)
extern int xbox_FramebufferPresentWanted(void);                 /* XboxNX: gpu_vk.c */
extern int xbox_FramebufferHandOver(void);                      /* fb_present_nx.c */
extern void xbox_FramebufferTakeBack(void);
extern unsigned xbox_FramebufferOverlayPixels(uint32_t *rgba, int w, int h);
extern unsigned xbox_FramebufferGammaTexels(uint32_t *out256);  /* fb_gamma.c */
extern unsigned xbox_FramebufferGammaSerial(void);
extern const uint8_t *xbox_FramebufferGammaLut(void);
#define PR_OV_W 640                     /* the overlay's corner: 3 lines of 2x text */
#define PR_OV_H 80

static void pr_destroy_swap(VkrContext *c)
{
    uint32_t i;
    for (i = 0; i < c->swap_n; i++) {
        if (c->swap_view[i]) vkDestroyImageView(c->dev, c->swap_view[i], NULL);
        c->swap_view[i] = VK_NULL_HANDLE;
    }
    if (c->swap) vkDestroySwapchainKHR(c->dev, c->swap, NULL);
    c->swap = VK_NULL_HANDLE;
    c->swap_n = 0;
}

static int pr_make_swap(VkrContext *c)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR fmts[32];
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    VkSwapchainKHR old = c->swap;
    uint32_t nf = 32, i, n;
    VkResult r;
    CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->phys, c->surf, &caps));
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, c->surf, &nf, fmts) < 0 || !nf) return 0;
    c->swap_fmt = VK_FORMAT_UNDEFINED;
    for (i = 0; i < nf && !c->swap_fmt; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) { c->swap_fmt = fmts[i].format; ci.imageColorSpace = fmts[i].colorSpace; }
    for (i = 0; i < nf && !c->swap_fmt; i++)
        if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) { c->swap_fmt = fmts[i].format; ci.imageColorSpace = fmts[i].colorSpace; }
    if (!c->swap_fmt) { c->swap_fmt = fmts[0].format; ci.imageColorSpace = fmts[0].colorSpace; }
    c->swap_ext = caps.currentExtent;
    if (c->swap_ext.width == 0xFFFFFFFFu || !c->swap_ext.width || !c->swap_ext.height) {
        c->swap_ext.width = 1280; c->swap_ext.height = 720;
#if defined(__SWITCH__)
        {
            /* the window's own size (vkr_set_display: 1920x1080 docked) */
            uint32_t ww = 0, wh = 0;
            if (!nwindowGetDimensions(nwindowGetDefault(), &ww, &wh) && ww && wh) {
                c->swap_ext.width = ww; c->swap_ext.height = wh;
            }
        }
#endif
    }
    /* three: a 30 FPS race never waits for one, and the executor does not
     * stall on the display */
    n = 3;
    {
        /* RECOMP_VK_SWAP_IMAGES=<n>: more images, so that one the display
         * has already let go of is more often there to draw into. */
        const char *e = getenv("RECOMP_VK_SWAP_IMAGES");
        if (e && atoi(e) > 0) n = (uint32_t)atoi(e);
        if (n > 8) n = 8;
    }
    if (n < caps.minImageCount) n = caps.minImageCount;
    if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    ci.surface = c->surf;
    ci.minImageCount = n;
    ci.imageFormat = c->swap_fmt;
    ci.imageExtent = c->swap_ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                    ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                      ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;  /* vsync, as the CPU presenter */
    {
        /* RECOMP_VK_PRESENT_MODE=mailbox / immediate / relaxed, when the
         * surface has it; the surface's limits and modes are logged once. */
        static int said;
        VkPresentModeKHR modes[8], want = VK_PRESENT_MODE_FIFO_KHR;
        uint32_t nm = 8, k;
        const char *e = getenv("RECOMP_VK_PRESENT_MODE");
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(c->phys, c->surf, &nm, modes) < 0) nm = 0;
        if (e && !strcmp(e, "mailbox")) want = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (e && !strcmp(e, "immediate")) want = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (e && !strcmp(e, "relaxed")) want = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
        for (k = 0; k < nm; k++)
            if (modes[k] == want) ci.presentMode = want;
        if (!said) {
            char buf[64] = ""; size_t o = 0;
            said = 1;
            for (k = 0; k < nm && o + 4 < sizeof buf; k++)
                o += (size_t)snprintf(buf + o, sizeof buf - o, "%d ", (int)modes[k]);
            vk_say("[VKR] surface: images %u..%u, present modes %s(0 immediate, 1 mailbox, 2 fifo,"
                    " 3 fifo relaxed); asking for %u images, mode %d\n",
                    caps.minImageCount, caps.maxImageCount, buf, n, (int)ci.presentMode);
        }
    }
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    r = vkCreateSwapchainKHR(c->dev, &ci, NULL, &c->swap);
    for (i = 0; i < c->swap_n; i++) {
        if (c->swap_view[i]) vkDestroyImageView(c->dev, c->swap_view[i], NULL);
        c->swap_view[i] = VK_NULL_HANDLE;
    }
    if (old) vkDestroySwapchainKHR(c->dev, old, NULL);
    c->swap_n = 0;
    if (r != VK_SUCCESS) { vk_failed("vkCreateSwapchainKHR", r, __FILE__, __LINE__); c->swap = VK_NULL_HANDLE; return 0; }
    c->swap_n = 8;
    CK(vkGetSwapchainImagesKHR(c->dev, c->swap, &c->swap_n, c->swap_img));
    for (i = 0; i < c->swap_n; i++) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vi.image = c->swap_img[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = c->swap_fmt;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
        CK(vkCreateImageView(c->dev, &vi, NULL, &c->swap_view[i]));
        if (!c->swap_done[i])
            CK(vkCreateSemaphore(c->dev, &si, NULL, &c->swap_done[i]));
    }
    c->pr_recreate = 0;
    return 1;
}

static int pr_make_pipe(VkrContext *c)
{
    VkDescriptorSetLayoutBinding b[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkPipelineShaderStageCreateInfo stg[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, 0, "main", 0},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "main", 0},
    };
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkShaderModule vs, fs;
    VkResult r;

    if (c->pr_pipe && c->pr_pipe_fmt == c->swap_fmt)
        return 1;
    if (c->pr_pipe) { vkDestroyPipeline(c->dev, c->pr_pipe, NULL); c->pr_pipe = VK_NULL_HANDLE; }
    if (c->pr_pipe_hd) { vkDestroyPipeline(c->dev, c->pr_pipe_hd, NULL); c->pr_pipe_hd = VK_NULL_HANDLE; }
    if (!c->pr_layout) {
        di.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
        di.bindingCount = 3; di.pBindings = b;
        CK(vkCreateDescriptorSetLayout(c->dev, &di, NULL, &c->pr_dsl));
        li.setLayoutCount = 1; li.pSetLayouts = &c->pr_dsl;
        li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pcr;
        CK(vkCreatePipelineLayout(c->dev, &li, NULL, &c->pr_layout));
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        CK(vkCreateSampler(c->dev, &si, NULL, &c->pr_lin));
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        CK(vkCreateSampler(c->dev, &si, NULL, &c->pr_near));
    }
    vs = shader(c, crt_vert_spv, crt_vert_spv_len);
    fs = shader(c, present_frag_spv, present_frag_spv_len);
    if (!vs || !fs) {
        vk_say("[VKR] present shader modules failed\n");
        if (vs) vkDestroyShaderModule(c->dev, vs, NULL);
        if (fs) vkDestroyShaderModule(c->dev, fs, NULL);
        return 0;
    }
    stg[0].module = vs; stg[1].module = fs;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    cba.colorWriteMask = 0xF;
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &c->swap_fmt;
    pi.pNext = &ri; pi.stageCount = 2; pi.pStages = stg;
    pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
    pi.pRasterizationState = &rs; pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = c->pr_layout;
    r = pipe_create(c, &pi, 0, &c->pr_pipe);
    vkDestroyShaderModule(c->dev, fs, NULL);
    if (r == VK_SUCCESS && (fs = shader(c, present_hd_frag_spv, present_hd_frag_spv_len)) != VK_NULL_HANDLE) {
        stg[1].module = fs;                 /* without it, no filter: the frames still show */
        if (pipe_create(c, &pi, 0, &c->pr_pipe_hd) != VK_SUCCESS)
            c->pr_pipe_hd = VK_NULL_HANDLE;
        vkDestroyShaderModule(c->dev, fs, NULL);
    }
    vkDestroyShaderModule(c->dev, vs, NULL);
    if (r != VK_SUCCESS) { vk_failed("vkCreateGraphicsPipelines (present)", r, __FILE__, __LINE__); return 0; }
    c->pr_pipe_fmt = c->swap_fmt;
    return 1;
}

static int pr_make_res(VkrContext *c)
{
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    int f;
    if (!c->pr_ramp
        && !make_image(c, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, &c->pr_ramp, &c->pr_ramp_mem, &c->pr_ramp_view, 256, 1))
        return 0;
    if (!c->pr_ov
        && !make_image(c, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, &c->pr_ov, &c->pr_ov_mem, &c->pr_ov_view, PR_OV_W, PR_OV_H))
        return 0;
    for (f = 0; f < VKR_FRAMES; f++)
        if (!c->acq[f])
            CK(vkCreateSemaphore(c->dev, &si, NULL, &c->acq[f]));
    return 1;
}

/* The first flip: the window from the CPU presenter, then the swapchain. */
static int pr_start(VkrContext *c)
{
    if (!xbox_FramebufferHandOver()) {
        vk_say("[VKR] the CPU presenter did not release the window: frames read back\n");
        c->present = 0;
        return 0;
    }
    if (!pr_make_res(c) || !pr_make_swap(c) || !pr_make_pipe(c)) {
        pr_destroy_swap(c);
        xbox_FramebufferTakeBack();
        c->present = 0;
        vk_say("[VKR] swapchain setup failed: back to the CPU presenter (frames read back)\n");
        return 0;
    }
    c->pr_on = 1;
    vk_say("[VKR] frames go straight to the screen: swapchain %ux%u, %u images, format %d, FIFO\n",
            c->swap_ext.width, c->swap_ext.height, c->swap_n, (int)c->swap_fmt);
    return 1;
}

/* Failing presents: the window back to the CPU presenter (before the next
 * frame is recorded, nothing of the swapchain in flight). */
static void pr_stop(VkrContext *c)
{
    vkDeviceWaitIdle(c->dev);
    pr_destroy_swap(c);
    c->pr_on = 0;
    c->present = 0;
    c->pr_stop = 0;
    xbox_FramebufferTakeBack();
    vk_say("[VKR] presents keep failing: back to the CPU presenter (frames read back)\n");
}

/* XboxNX: the window back to the app (its menu, its log), the frames done;
 * the next flip that is wanted takes it again. */
static void pr_release(VkrContext *c)
{
    if (!c->pr_on)
        return;
    vkDeviceWaitIdle(c->dev);
    pr_destroy_swap(c);
    c->pr_on = 0;
    c->pr_stop = 0;
    c->pr_recreate = 0;
    c->pr_fails = 0;
}

/* Staging in the frame's upload buffer, then into img (layout was
 * SHADER_READ_ONLY once valid, else UNDEFINED) -- outside a render pass. */
static int pr_upload(VkrContext *c, VkImage img, int valid, const void *px, uint32_t w, uint32_t h)
{
    VkBufferImageCopy cp = {0};
    uint32_t off = (c->buf_used + 15) & ~15u, bytes = w * h * 4;
    if (off + bytes > VKR_BUF_BYTES)
        return 0;
    memcpy(c->buf_map + off, px, bytes);
    c->buf_used = off + bytes;
    barrier(c, img, VK_IMAGE_ASPECT_COLOR_BIT,
            valid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    cp.bufferOffset = off;
    cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.imageSubresource.layerCount = 1;
    cp.imageExtent.width = w; cp.imageExtent.height = h; cp.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(c->cmd, c->buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(c, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return 1;
}

/* src (sw x sh, in TRANSFER_SRC; left in SHADER_READ_ONLY) onto swapchain
 * image ii, which ends in PRESENT_SRC. */
static void pr_record(VkrContext *c, VkImage src, VkImageView srcv, uint32_t sw, uint32_t sh, uint32_t ii)
{
    static uint32_t ov_px[PR_OV_W * PR_OV_H], ramp[256];
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    VkDescriptorImageInfo dii[3];
    VkWriteDescriptorSet w[3];
    uint32_t W = c->swap_ext.width, H = c->swap_ext.height;
    VkViewport vp = {0, 0, (float)W, (float)H, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {W, H}};
    struct { float rect[4], ov_size[2], gamma_on, ov_on, filter[4]; } pc;
    unsigned s;
    int k;

    /* the ramp: when the title sets a new one */
    s = xbox_FramebufferGammaSerial();
    if (!c->pr_ramp_valid || s != c->pr_ramp_serial) {
        xbox_FramebufferGammaTexels(ramp);
        if (pr_upload(c, c->pr_ramp, c->pr_ramp_valid, ramp, 256, 1)) {
            c->pr_ramp_valid = 1;
            c->pr_ramp_serial = s;
        }
    }
    /* the overlay: redrawn once a second (0 = none) */
    s = xbox_FramebufferOverlayPixels(NULL, PR_OV_W, PR_OV_H);
    if (!c->pr_ov_valid || s != c->pr_ov_serial) {
        if (s)
            xbox_FramebufferOverlayPixels(ov_px, PR_OV_W, PR_OV_H);
        else
            memset(ov_px, 0, sizeof ov_px);
        if (pr_upload(c, c->pr_ov, c->pr_ov_valid, ov_px, PR_OV_W, PR_OV_H)) {
            c->pr_ov_valid = 1;
            c->pr_ov_serial = s;
            c->pr_ov_on = s != 0;
        }
    }

    barrier(c, src, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    /* the acquire semaphore is waited on at COLOR_ATTACHMENT_OUTPUT */
    barrier(c, c->swap_img[ii], VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    if (c->tube.on && H >= 720 && tube_ready(c, c->swap_fmt)) {     /* h2nx */
        tube_record(c, srcv, sw, sh, c->swap_view[ii], W, H, c->cur);
        barrier(c, c->swap_img[ii], VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_NONE, 0);
        return;
    }

    /* the frame fitted with its aspect kept (a 16:9 frame fills 1280x720) */
    if ((sw == W && sh == H) || c->present_fill) {
        pc.rect[0] = pc.rect[1] = 0.0f; pc.rect[2] = (float)W; pc.rect[3] = (float)H;
    } else {
        float s1 = (float)W / (float)sw, s2 = (float)H / (float)sh, f = s1 < s2 ? s1 : s2;
        pc.rect[2] = (float)sw * f; pc.rect[3] = (float)sh * f;
        pc.rect[0] = ((float)W - pc.rect[2]) * 0.5f; pc.rect[1] = ((float)H - pc.rect[3]) * 0.5f;
    }
    pc.ov_size[0] = (float)PR_OV_W; pc.ov_size[1] = (float)PR_OV_H;
    pc.gamma_on = xbox_FramebufferGammaLut() ? 1.0f : 0.0f;
    pc.ov_on = c->pr_ov_on ? 1.0f : 0.0f;
    memcpy(pc.filter, c->pr_filter, sizeof pc.filter);
    const int hd = c->pr_pipe_hd && (pc.filter[0] > 0 || pc.filter[1] > 0 || pc.filter[2] > 0 || pc.filter[3] > 0);

    dii[0].sampler = c->pr_lin;  dii[0].imageView = srcv;
    dii[1].sampler = c->pr_near; dii[1].imageView = c->pr_ramp_view;
    dii[2].sampler = c->pr_near; dii[2].imageView = c->pr_ov_view;
    for (k = 0; k < 3; k++) {
        dii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        memset(&w[k], 0, sizeof w[k]);
        w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[k].dstBinding = (uint32_t)k; w[k].descriptorCount = 1;
        w[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[k].pImageInfo = &dii[k];
    }
    ca.imageView = c->swap_view[ii]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  /* every pixel is written */
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea = sc; ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c->cmd, &ri);
    vkCmdSetViewport(c->cmd, 0, 1, &vp);
    vkCmdSetScissor(c->cmd, 0, 1, &sc);
    vkCmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, hd ? c->pr_pipe_hd : c->pr_pipe);
    vkCmdPushDescriptorSet(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pr_layout, 0, 3, w);
    vkCmdPushConstants(c->cmd, c->pr_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vkCmdDraw(c->cmd, 3, 1, 0, 0);
    vkCmdEndRendering(c->cmd);
    barrier(c, c->swap_img[ii], VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_NONE, 0);
}

/* A swapchain image for this frame: 1 and *ii, or 0 (none in 100 ms, or the
 * swapchain is broken: the frame is not shown). */
static int pr_acquire(VkrContext *c, int slot, uint32_t *ii)
{
    VkResult r;
    int tries;
    for (tries = 0; tries < 2; tries++) {
        if (c->pr_recreate) {
            vkDeviceWaitIdle(c->dev);
            if (!pr_make_swap(c) || !pr_make_pipe(c)) { c->pr_stop = 1; return 0; }
        }
        uint64_t p0 = perf_ns();
        r = vkAcquireNextImageKHR(c->dev, c->swap, 100000000ull, c->acq[slot], VK_NULL_HANDLE, ii);
        g_vkr_perf.screen_ns += perf_ns() - p0;
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
            return 1;
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { c->pr_recreate = 1; continue; }
        if (r != VK_TIMEOUT && r != VK_NOT_READY) {
            vk_failed("vkAcquireNextImageKHR", r, __FILE__, __LINE__);
            if (++c->pr_fails >= 30) c->pr_stop = 1;
        }
        return 0;
    }
    return 0;
}
#endif /* __SWITCH__ */

/* XboxNX: see pr_release; vkr_present_possible: a surface, and no failure so far */
void vkr_present_release(VkrContext *c)
{
#if defined(__SWITCH__)
    pr_release(c);
#else
    (void)c;
#endif
}
int vkr_present_possible(const VkrContext *c) { return c->present; }

int vkr_flip_submit(VkrContext *c)
{
    VkBufferImageCopy cp = {0};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    int slot = c->cur;
    VkImage frame;                       /* the finished, single-sample image */
    /* the swapchain path: what goes onto the screen, and c->color's layout
     * after it (present.frag leaves its source in SHADER_READ_ONLY) */
    VkImage pr_src = VK_NULL_HANDLE;
    VkImageView pr_srcv = VK_NULL_HANDLE;
    VkImageLayout color_after = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    int pr = 0, split = 0, show = 1;
    VkCommandBuffer main_cmd = VK_NULL_HANDLE;
    uint32_t pr_ii = 0;
#if defined(__SWITCH__)
    if (c->pr_stop)
        pr_stop(c);
    if (c->present && !c->pr_on && xbox_FramebufferPresentWanted())     /* XboxNX: solo mientras se juega */
        pr_start(c);
#endif
    c->mcopy_ok = 0;                     /* the next frame starts from another image */
    vkr_offscreen_done(c);               /* the frame is the main target's */
    if (!begin_cmd(c)) return -1;
    frame = c->resolved ? c->resolved : c->color;
    if (c->squeeze_all > 0.5f) {
        /* Pillarboxed frame: the bars are black (nothing draws there). */
        VkClearAttachment ca = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {{{0, 0, 0, 1}}}};
        uint32_t bw = (uint32_t)(((float)c->sw - (float)c->w * c->scale) * 0.5f);
        VkClearRect cr[2] = {{{{0, 0}, {bw, c->sh}}, 0, 1},
                             {{{(int32_t)(c->sw - bw), 0}, {bw, c->sh}}, 0, 1}};
        if (bw) {
            begin_pass(c);
            vkCmdClearAttachments(c->cmd, 1, &ca, 2, cr);
        }
    }
    end_pass(c);
    if (c->scene && c->cam_valid && !c->cam.off && c->sc_in && !c->scene_done)
        scene_pass(c);
    c->scene_done = 0;
    c->cam_valid = 0;
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    if (c->resolved) {
        /* MSAA: the samples averaged once per frame, here; draws keep
         * accumulating into the multisampled target until then. */
        VkImageResolve rs = {0};
        barrier(c, c->resolved, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        rs.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rs.srcSubresource.layerCount = 1;
        rs.dstSubresource = rs.srcSubresource;
        rs.extent.width = c->sw; rs.extent.height = c->sh; rs.extent.depth = 1;
        vkCmdResolveImage(c->cmd, c->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          c->resolved, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rs);
        barrier(c, c->resolved, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    }
    cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.imageSubresource.layerCount = 1;
    cp.imageExtent.depth = 1;
    pr_src = frame;
    pr_srcv = c->resolved ? c->resolved_view : c->color_view;
    if (c->scale == 1.0f && c->scale_x == 1.0f) {
        cp.imageExtent.width = c->w; cp.imageExtent.height = c->h;
        vkCmdCopyImageToBuffer(c->cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               c->fr[slot].rb, 1, &cp);
    } else {
        /* The full image for the presenter, and a filtered guest-size copy
         * for guest memory (what the title and the screenshots read). With
         * the swapchain the full image goes to the screen on the GPU: no
         * read-back of it. */
        VkImageBlit bl = {0};
        cp.imageExtent.width = c->sw; cp.imageExtent.height = c->sh;
        if (c->crt_in) {
            crt_pass(c, frame);
            pr_src = c->crt_out;
            pr_srcv = c->crt_out_view;
            if (!c->pr_on)
                vkCmdCopyImageToBuffer(c->cmd, c->crt_out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       c->fr[slot].rbh, 1, &cp);
        } else if (!c->pr_on)
            vkCmdCopyImageToBuffer(c->cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   c->fr[slot].rbh, 1, &cp);
        barrier(c, c->down, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bl.srcSubresource.layerCount = 1;
        bl.dstSubresource = bl.srcSubresource;
        bl.srcOffsets[1].x = (int32_t)c->sw; bl.srcOffsets[1].y = (int32_t)c->sh; bl.srcOffsets[1].z = 1;
        bl.dstOffsets[1].x = (int32_t)c->w;  bl.dstOffsets[1].y = (int32_t)c->h;  bl.dstOffsets[1].z = 1;
        vkCmdBlitImage(c->cmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       c->down, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        barrier(c, c->down, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        cp.imageExtent.width = c->w; cp.imageExtent.height = c->h;
        vkCmdCopyImageToBuffer(c->cmd, c->down, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               c->fr[slot].rb, 1, &cp);
    }
#if defined(__SWITCH__)
    {
        /* RECOMP_VK_SHOW_EVERY=<n>, a measurement: only every n-th frame goes
         * to the screen. If the frames between are done sooner ([PACE]
         * fence), the copy to the screen is what holds the others back. */
        static int every = -1;
        if (every < 0) {
            const char *e = getenv("RECOMP_VK_SHOW_EVERY");
            every = e && atoi(e) > 1 ? atoi(e) : 1;
        }
        if (every > 1 && c->flip_serial % (unsigned)every)
            show = 0;
    }
    if (c->pr_on && !c->pr_hold && show) {
        double t0 = pace_on() ? vkr_now_ms() : 0, d;
        pr = pr_acquire(c, slot, &pr_ii);
        if (s_pace > 0) { d = vkr_now_ms() - t0; s_pc_acq += d; pace_max(&s_pc_acq_max, d); }
    }
    if (pr && split_on()) {
        /* The copy to the screen in a command buffer and a submit of its
         * own. A submit that waits for the swapchain image waits until the
         * display has let go of it, a screen refresh or more away; in one
         * submit with the frame that held back the frame's fence, the frame
         * slot behind it, the executor and then the game ([PACE]: 19-49 ms
         * from submit to fence for 10 ms of GPU work). The frame's own
         * submit now waits for nothing. */
        VkrFrame *fr = &c->fr[slot];
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        split = 1;
        if (!fr->pcmd) {
            VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            cai.commandPool = c->pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            if (vkAllocateCommandBuffers(c->dev, &cai, &fr->pcmd) != VK_SUCCESS
                || vkCreateFence(c->dev, &fi, NULL, &fr->pfence) != VK_SUCCESS) {
                fr->pcmd = VK_NULL_HANDLE;
                split = 0;
                s_split = 0;
                vk_say("[VKR] no second command buffer: frames and their copy to the screen in one submit\n");
            }
        }
        if (split) {
            /* this slot's copy of two frames ago must have run */
            if (fr->pfence_used) {
                double t0 = pace_on() ? vkr_now_ms() : 0, d;
                CK_FRAME(wait_fence_logged(c, fr->pfence, "the copy to the screen", slot), return -1);
                if (s_pace > 0) { d = vkr_now_ms() - t0; s_pc_pwait += d; pace_max(&s_pc_pwait_max, d); }
                CK_FRAME(vkResetFences(c->dev, 1, &fr->pfence), return -1);
                fr->pfence_used = 0;
            }
            prof_mark(c, NULL, 0, -1);
            gt_end(c);
            CK_FRAME(vkEndCommandBuffer(c->cmd), return -1);
            main_cmd = c->cmd;
            CK_FRAME(vkResetCommandBuffer(fr->pcmd, 0), return -1);
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            CK_FRAME(vkBeginCommandBuffer(fr->pcmd, &bi), return -1);
            c->cmd = fr->pcmd;
        }
    }
    if (pr) {
        pr_record(c, pr_src, pr_srcv, c->sw, c->sh, pr_ii);   /* frame / crt_out: sw x sh */
        if (pr_src == c->color)
            color_after = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
#else
    (void)pr_ii; (void)pr; (void)main_cmd; (void)show;
    if (c->tube.shot && pr_src == c->color) {           /* h2nx: vkr_tube_shot */
        const VkFormat f = VK_FORMAT_B8G8R8A8_UNORM;
        c->tube.on = 1;
        if (!c->tube.simg
            && (!make_image(c, f, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                            &c->tube.simg, &c->tube.smem, &c->tube.sview, c->tube.sw, c->tube.sh)
                || !make_buffer(c, (VkDeviceSize)c->tube.sw * c->tube.sh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                &c->tube.sbuf, &c->tube.sbmem, &c->tube.smap)))
            c->tube.shot = NULL;
        if (c->tube.shot && tube_ready(c, f)) {
            VkBufferImageCopy sc = cp;
            barrier(c, pr_src, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            color_after = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier(c, c->tube.simg, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            tube_record(c, pr_srcv, c->sw, c->sh, c->tube.sview, c->tube.sw, c->tube.sh, slot);
            barrier(c, c->tube.simg, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            sc.imageExtent.width = c->tube.sw; sc.imageExtent.height = c->tube.sh;
            vkCmdCopyImageToBuffer(c->cmd, c->tube.simg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->tube.sbuf, 1, &sc);
        } else
            c->tube.shot = NULL;
    }
#endif
    barrier(c, c->color, VK_IMAGE_ASPECT_COLOR_BIT,
            color_after, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    if (!split) {
        prof_mark(c, NULL, 0, -1);
        gt_end(c);
    }
    CK_FRAME(vkEndCommandBuffer(c->cmd), return -1);
    if (split)
        c->cmd = main_cmd;               /* c->cmd was the copy's (use_frame sets the next frame's) */
    c->recording = 0;
    VkCommandBuffer sub_list[2];                   /* h2nx: the slot's uploads first */
    si.commandBufferCount = submit_list(c, slot, c->cmd, sub_list); si.pCommandBuffers = sub_list;
#if defined(__SWITCH__)
    VkPipelineStageFlags pr_ws = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (pr && !split) {
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &c->acq[slot]; si.pWaitDstStageMask = &pr_ws;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &c->swap_done[pr_ii];
    }
#endif
    {
        double t0 = pace_on() ? vkr_now_ms() : 0;
        CK_FRAME(perf_submit(c->queue, &si, c->fence), return -1);
        if (s_pace > 0) {
            double t1 = vkr_now_ms();
            s_pc_sub += t1 - t0;
            s_pc_submit_at[slot & 7] = t1;
        }
    }
#if defined(__SWITCH__)
    if (split) {
        VkSubmitInfo ps = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        ps.commandBufferCount = 1; ps.pCommandBuffers = &c->fr[slot].pcmd;
        ps.waitSemaphoreCount = 1; ps.pWaitSemaphores = &c->acq[slot]; ps.pWaitDstStageMask = &pr_ws;
        ps.signalSemaphoreCount = 1; ps.pSignalSemaphores = &c->swap_done[pr_ii];
        CK_FRAME(perf_submit(c->queue, &ps, c->fr[slot].pfence), return -1);
        c->fr[slot].pfence_used = 1;
    }
#endif
#if defined(__SWITCH__)
    if (pr) {
        /* NVK's Switch WSI hands the GPU's fence to the display with the
         * buffer (nwindowQueueBuffer): no CPU wait for the frame here */
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        VkResult r;
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &c->swap_done[pr_ii];
        pi.swapchainCount = 1; pi.pSwapchains = &c->swap; pi.pImageIndices = &pr_ii;
        {
            double t0 = s_pace > 0 ? vkr_now_ms() : 0, d;
            uint64_t p0 = perf_ns();
            r = vkQueuePresentKHR(c->queue, &pi);
            g_vkr_perf.screen_ns += perf_ns() - p0;
            if (s_pace > 0) { d = vkr_now_ms() - t0; s_pc_pres += d; pace_max(&s_pc_pres_max, d); }
        }
        if (r == VK_SUCCESS) {
            c->pr_fails = 0;
            c->pr_frames++;
        } else if (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR) {
            c->pr_recreate = 1;
        } else {
            vk_failed("vkQueuePresentKHR", r, __FILE__, __LINE__);
            if (++c->pr_fails >= 30)
                c->pr_stop = 1;
        }
    }
#endif
    pthread_mutex_lock(&c->lock);
    c->fr[slot].busy = 1;
    pthread_mutex_unlock(&c->lock);
    if (s_pace > 0 && ++s_pc_flips >= 60)
        pace_report();
    use_frame(c, (slot + 1) % VKR_FRAMES);
    c->fr[c->cur].qreset = 0;   /* its queries are reset when it is next begun */
    c->buf_used = 0;
    c->up_tex = c->up_hd = c->up_draw = 0;
    c->up_full_said = 0;
    c->upload_serial++;
    c->work = 0;
    if (c->flip_serial % 600 == 599 && (c->vs_prog_draws || c->vs_interp_draws)) {
        static int on = -1;
        if (on < 0) on = getenv("RECOMP_VKR_STATS") != NULL;
        if (on)
            vk_say("[VSHPROG] 600 flips: %llu draws with a compiled vertex program, %llu interpreted\n",
                    (unsigned long long)c->vs_prog_draws, (unsigned long long)c->vs_interp_draws);
        c->vs_prog_draws = c->vs_interp_draws = 0;
    }
    if (c->vc_on && c->flip_serial % 600 == 599) {   /* h2nx: the kept vertex spans */
        static int on = -1;
        if (on < 0) on = getenv("RECOMP_VKR_STATS") != NULL;
        if (on)
            vk_say("[VCACHE] 600 flips: %llu spans drawn from kept copies (%.1f MB not copied),"
                    " %llu copied (%.1f MB), %llu full checks; region %.1f / %.1f MB used\n",
                    (unsigned long long)c->vc_hits, (double)c->vc_saved / 1048576.0,
                    (unsigned long long)c->vc_copies, (double)c->vc_copied / 1048576.0,
                    (unsigned long long)c->vc_checked,
                    (double)c->fr[0].vc_next / 1048576.0, (double)c->fr[VKR_FRAMES - 1].vc_next / 1048576.0);
        c->vc_hits = c->vc_copies = c->vc_saved = c->vc_copied = c->vc_checked = 0;
    }
    {   /* h2nx (RECOMP_VKR_STATS): textures created per 60 flips, the most in one frame */
        static uint64_t ups;
        static uint32_t upmax, frames;
        static int on = -1;
        uint32_t n = 0, k;
        if (on < 0) on = getenv("RECOMP_VKR_STATS") != NULL;
        for (k = 0; k < VKR_FRAMES; k++) { n += c->fr[k].nup; c->fr[k].nup = 0; }
        ups += n; if (n > upmax) upmax = n;
        if (++frames == 60) {
            if (on && ups)
                vk_say("[UPLOADS] 60 flips: %llu textures created, at most %u in one frame\n",
                        (unsigned long long)ups, upmax);
            if (on)
                vk_say("[VKR] 60 flips: draws with specialized combiners %u, interpreted while those compile %u"
                        " (%u of them left out); %u pipelines from the cache so far\n",
                        c->n_draw_spec, c->n_draw_interp, c->n_draw_waits, c->pipe_cache_hits);
            c->n_draw_spec = c->n_draw_interp = c->n_draw_waits = 0;
            if (on && (c->mcopy_n || c->mcopy_reused))
                vk_say("[VKR] 60 flips: frame copied for sampling %u times, copy reused %u times\n",
                        c->mcopy_n, c->mcopy_reused);
            c->mcopy_n = c->mcopy_reused = 0;
            ups = 0; upmax = 0; frames = 0;
        }
    }
    /* every ~2 s: textures unused for 5 s, or for 30 s while the cache is
     * small -- a texture out of view for a few seconds (behind the player,
     * the next room) otherwise came back as a fresh hash, decode and upload */
    if (++c->flip_serial % 120 == 0)
        tex_evict_old(c, c->tex_bytes > (192ull << 20) ? 300 : 1800);
#if defined(__SWITCH__)
    /* SSX3NX: the GPU's memory is the application's own (shared with the
     * guest image, the lifted code and Mesa), so the safety net sits lower */
#define TEX_TOP (384ull << 20)
#else
#define TEX_TOP (768ull << 20)
#endif
    /* XboxNX v0.20.49: a video is a new texture every frame, and in the menus of
     * Burnout and Black those alone filled the cache every 11 s: everything was
     * dropped and uploaded again, with a wait. First, only what nobody has used
     * for a few seconds, and for one if that is not enough. */
    if (c->tex_bytes > TEX_TOP / 2 && c->flip_serial % 16 == 0)
        tex_evict_old(c, c->tex_bytes > TEX_TOP / 4 * 3 ? 60 : 180);
    if (c->tex_bytes > TEX_TOP || c->purge_req) {  /* drop the cache once nothing is in flight */
        static unsigned npurge;
        if (npurge++ < 20 || npurge % 100 == 0)
            vkr_say_state(c, "before the drop"), vk_say("[VKR] texture cache dropped (#%u): %.0f MB in %u textures%s\n", npurge,
                    (double)c->tex_bytes / 1048576.0, c->ntexs, c->purge_req ? " (requested)" : "");
        c->purge_req = 0;
        vkDeviceWaitIdle(c->dev);
        tex_free_all(c);
    }
    return slot;
}

const uint8_t *vkr_frame_pixels(VkrContext *c, int slot)
{
    {
        double t0 = pace_on() ? vkr_now_ms() : 0;
        unsigned long long fw0 = g_rpz_on ? rpz_now_h() : 0;
        CK_FRAME(wait_fence_logged(c, c->fr[slot].fence, "a frame", slot), return NULL);
        /* the slot is busy until released, so this is the use just waited
         * for: its visibility tests can be read without asking (zp_try) */
        __atomic_store_n(&c->fr[slot].oq_done, __atomic_load_n(&c->fr[slot].oq_serial, __ATOMIC_RELAXED),
                         __ATOMIC_RELEASE);
        if (fw0) rpz_add_h(19, rpz_now_h() - fw0);     /* RPZ_USER2: fence_wait */
        if (s_pace > 0) {
            double t1 = vkr_now_ms(), d = t1 - s_pc_submit_at[slot & 7];
            s_pc_inwait += t1 - t0;
            s_pc_fence += d; s_pc_nfence++; pace_max(&s_pc_fence_max, d);
        }
    }
    prof_report(c, slot);
    if (c->fr[slot].rb_noncoherent) {
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        mr.memory = c->fr[slot].rb_mem; mr.offset = 0; mr.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(c->dev, 1, &mr);
    }
    return c->fr[slot].rb_map;
}

/* After vkr_frame_pixels: the full-resolution image of the same frame
 * (*w x *h), or NULL when the internal resolution is the guest's. */
const uint8_t *vkr_frame_pixels_full(VkrContext *c, int slot, uint32_t *w, uint32_t *h)
{
    /* the swapchain shows it: no full-resolution read-back to hand on */
    if ((c->scale == 1.0f && c->scale_x == 1.0f) || !c->fr[slot].rbh_map || c->pr_on)
        return NULL;
    if (c->fr[slot].rbh_noncoherent) {
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        mr.memory = c->fr[slot].rbh_mem; mr.offset = 0; mr.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(c->dev, 1, &mr);
    }
    *w = c->sw; *h = c->sh;
    return c->fr[slot].rbh_map;
}

void vkr_frame_release(VkrContext *c, int slot)
{
    if (pace_on()) {
        double d = vkr_now_ms() - s_pc_submit_at[slot & 7];
        s_pc_rel += d; s_pc_nrel++; pace_max(&s_pc_rel_max, d);
    }
    pthread_mutex_lock(&c->lock);
    c->fr[slot].busy = 0;
    pthread_cond_broadcast(&c->freed);
    pthread_mutex_unlock(&c->lock);
}

const uint8_t *vkr_frame_pixels_full(VkrContext *c, int slot, uint32_t *w, uint32_t *h);
int vkr_read_back(VkrContext *c, uint8_t *out)
{
    int slot = vkr_flip_submit(c);
    const uint8_t *px = slot < 0 ? NULL : vkr_frame_pixels(c, slot);
    if (px)
        memcpy(out, px, (size_t)c->w * c->h * 4);
    if (px && c->tube.shot) {           /* h2nx: vkr_tube_shot */
        FILE *f = fopen(c->tube.shot, "wb");
        const uint8_t *t = (const uint8_t *)c->tube.smap;
        size_t i, n = (size_t)c->tube.sw * c->tube.sh;
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", c->tube.sw, c->tube.sh);
            for (i = 0; i < n; i++) {
                uint8_t rgb[3] = { t[4 * i + 2], t[4 * i + 1], t[4 * i] };
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
        }
    }
    c->tube.shot = NULL;
    {   /* H2NX_FULL_SHOT=<n> (test, with RECOMP_RES and H2NX_SNAP_DIR): every n-th frame at the resolution
         * it was drawn at, H2NX_SNAP_DIR/full-<n>.ppm */
        static int every = -1;
        static uint32_t count;
        if (every < 0)
            every = getenv("H2NX_FULL_SHOT") && getenv("H2NX_SNAP_DIR") ? atoi(getenv("H2NX_FULL_SHOT")) : 0;
        /* H2NX_FULL_SHOT_FLAG=<file>: only while that file exists */
        if (every > 0 && px && (!getenv("H2NX_FULL_SHOT_FLAG") || !access(getenv("H2NX_FULL_SHOT_FLAG"), 0)) && ++count % (uint32_t)every == 0) {
            uint32_t fw = 0, fh = 0, q;
            const uint8_t *full = vkr_frame_pixels_full(c, slot, &fw, &fh);
            char name[1024];
            FILE *f;
            snprintf(name, sizeof name, "%s/full-%06u.ppm", getenv("H2NX_SNAP_DIR"), count);
            if (full && (f = fopen(name, "wb")) != NULL) {
                fprintf(f, "P6\n%u %u\n255\n", fw, fh);
                for (q = 0; q < fw * fh; q++) {
                    uint8_t rgb[3] = { full[4 * q + 2], full[4 * q + 1], full[4 * q] };
                    fwrite(rgb, 1, 3, f);
                }
                fclose(f);
            }
        }
    }
    if (slot >= 0)
        vkr_frame_release(c, slot);
    return px != NULL;
}
