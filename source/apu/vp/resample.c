#include <stdlib.h>
#include <string.h>
#include <math.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "resample.h"

/*
 * Linear-interpolation resampler stub used in place of libsamplerate.
 *
 * XboxNX v0.20.29: eight-tap windowed sinc in its place. The voices of most
 * titles are 22 or 24 kHz ADPCM: a straight line between samples takes 6 dB
 * off their treble (10 kHz) and leaves its mirror above 11 kHz, a metallic
 * edge on speech. A voice at 48 kHz still comes out sample by sample.
 *
 * Per-refill malloc/memcpy/free was the bulk of the cost in profiling
 * (PGR2 race, 2026-06-01 ~3.4% host CPU). Replace with a fixed inline
 * buffer + memmove-compact on refill. The lerp inner loop gets a NEON
 * 2-channel specialization; ch=2 is the only used case (vp.c:1255
 * hardcodes channels=2). Scalar fallback preserved for other channel
 * counts and non-AArch64 builds.
 *
 * Buffer sizing: the only producer is voice_resample_callback which
 * returns at most NUM_SAMPLES_PER_FRAME=32 frames per call. Worst-case
 * residue carried across a refill is < TAPS + 1 frames, so 64 frames is a
 * safe upper bound. We use 128 to give comfortable headroom and absorb any
 * future bumps.
 */
#define STUB_MAX_CHANNELS 2
#define TAPS 8          /* frames idx - BACK .. idx + TAPS - 1 - BACK */
#define BACK 3
#define PHASES 256
#ifndef KAISER
#define KAISER 4.0
#endif
static float s_fir[PHASES + 1][TAPS] __attribute__((aligned(16)));

static double bessel0(double x)
{
    double s = 1, t = 1;
    for (int k = 1; k < 30; k++) {
        t *= (x / 2) / k;
        s += t * t;
    }
    return s;
}

/* Before any voice runs, on one thread (src_callback_new's first call is
 * under the APU's lock). */
static void fir_init(void)
{
    static int done;
    if (done) {
        return;
    }
    for (int p = 0; p <= PHASES; p++) {
        double c[TAPS], sum = 0;
        for (int k = 0; k < TAPS; k++) {
            double x = (double)(k - BACK) - (double)p / PHASES, w = x / (TAPS / 2);
            double sinc = fabs(x) < 1e-9 ? 1 : sin(3.14159265358979 * x) / (3.14159265358979 * x);
            c[k] = w * w >= 1 ? 0 : sinc * bessel0(KAISER * sqrt(1 - w * w)) / bessel0(KAISER);
            sum += c[k];
        }
        for (int k = 0; k < TAPS; k++) {
            s_fir[p][k] = (float)(c[k] / sum);
        }
    }
    done = 1;
}
#define STUB_BUFFER_FRAMES 128

struct SRC_STATE {
    src_callback_t cb;
    void *cb_data;
    int channels;

    /* Inline buffer. Layout: interleaved frames, frame i at
     * input_buf[i * channels + c]. After every refill, the live region
     * starts at index 0 and runs for input_len frames. */
    float input_buf[STUB_BUFFER_FRAMES * STUB_MAX_CHANNELS];
    int input_len;     /* frames currently live in input_buf */
    float input_pos;   /* fractional read cursor in frames; >=0, < input_len */
};

int src_reset(SRC_STATE *state);

SRC_STATE *src_callback_new(src_callback_t cb, int converter_type, int channels,
                            int *error, void *cb_data)
{
    (void)converter_type;
    if (error) {
        *error = 0;
    }
    if (channels < 1 || channels > STUB_MAX_CHANNELS) {
        if (error) {
            *error = -1;
        }
        return NULL;
    }
    SRC_STATE *state = (SRC_STATE *)calloc(1, sizeof(*state));
    if (!state) {
        if (error) {
            *error = -1;
        }
        return NULL;
    }
    state->cb = cb;
    state->cb_data = cb_data;
    state->channels = channels;
    fir_init();
    src_reset(state);
    return state;
}

/*
 * Compact already-consumed frames out of the buffer and pull new data
 * from the callback.
 *
 * Returns 1 if there was new data, 0 otherwise.
 */
static int src_refill_input(SRC_STATE *state)
{
    int ch = state->channels;

    /* Number of whole frames already consumed. The fractional part of
     * input_pos stays with us; we will rebase it onto frame 0. */
    int consumed = (int)state->input_pos - BACK;
    if (consumed < 0) {
        consumed = 0;
    }
    if (consumed > state->input_len) {
        consumed = state->input_len;
    }

    int residue = state->input_len - consumed;
    if (residue < 0) {
        residue = 0;
    }

    /* Compact residue to slot 0. memmove because the regions may
     * overlap when consumed < residue. */
    if (residue > 0 && consumed > 0) {
        memmove(state->input_buf,
                state->input_buf + consumed * ch,
                sizeof(float) * residue * ch);
    }
    state->input_len = residue;
    state->input_pos -= (float)consumed;
    if (state->input_pos < 0.0f) {
        state->input_pos = 0.0f;
    }

    /* Pull new data. Caller (voice_resample_callback) returns at most
     * NUM_SAMPLES_PER_FRAME=32 frames; the buffer always has room. */
    float *new_data = NULL;
    long got = state->cb(state->cb_data, &new_data);
    if (got <= 0 || new_data == NULL) {
        return 0; /* End-of-stream */
    }

    int max_new = STUB_BUFFER_FRAMES - residue;
    if (got > max_new) {
        /* Defensive clamp; the callsite never produces this in
         * practice, but we must not overrun the inline buffer. */
        got = max_new;
    }

    if (got > 0) {
        memcpy(state->input_buf + residue * ch,
               new_data,
               sizeof(float) * (size_t)got * (size_t)ch);
        state->input_len = residue + (int)got;
    }

    return got > 0;
}

long src_callback_read(SRC_STATE *state, double ratio, long frames, float *data)
{
    if (!state || !state->cb || !data || frames <= 0) {
        return 0;
    }

    if (ratio <= 0.0) {
        ratio = 1.0;
    }

    int ch = state->channels;
    float step = (float)(1.0 / ratio);
    long out_frames = 0;

    float pos = state->input_pos;
    while (out_frames < frames) {
        int idx = (int)pos;
        if (idx + TAPS - BACK > state->input_len) {
            /* Flush pos back to state before refill so refill's
             * consumed-frame math sees the latest cursor. */
            state->input_pos = pos;
            int more = src_refill_input(state);
            pos = state->input_pos;
            if (!more) {
                break;
            }
            continue;
        }
        const float *c = s_fir[(int)((pos - (float)idx) * PHASES + 0.5f)];
        const float *x = state->input_buf + (idx - BACK) * ch;
#if defined(__aarch64__)
        if (ch == 2) {
            float32x4x2_t a = vld2q_f32(x), b = vld2q_f32(x + 8);
            float32x4_t c0 = vld1q_f32(c), c1 = vld1q_f32(c + 4);
            float32x4_t l = vfmaq_f32(vmulq_f32(a.val[0], c0), b.val[0], c1);
            float32x4_t r = vfmaq_f32(vmulq_f32(a.val[1], c0), b.val[1], c1);
            l = vpaddq_f32(l, r);
            l = vpaddq_f32(l, l);
            vst1_f32(data + out_frames * 2, vget_low_f32(l));
        } else
#endif
        for (int h = 0; h < ch; h++) {
            float v = 0;
            for (int k = 0; k < TAPS; k++) {
                v += x[k * ch + h] * c[k];
            }
            data[out_frames * ch + h] = v;
        }
        out_frames++;
        pos += step;
    }
    state->input_pos = pos;

    return out_frames;
}

int src_reset(SRC_STATE *state)
{
    if (state) { /* silence before the first frame, and the cursor on it */
        memset(state->input_buf, 0, sizeof(float) * BACK * STUB_MAX_CHANNELS);
        state->input_len = BACK;
        state->input_pos = (float)BACK;
    }
    return 0;
}

const char *src_strerror(int error)
{
    (void)error;
    return "libsamplerate stub";
}

void src_float_to_short_array(const float *in, short *out, int len)
{
    if (!in || !out || len <= 0) {
        return;
    }

#if defined(__aarch64__)
    float32x4_t scale = vdupq_n_f32(32767.0f);
    float32x4_t hi = vdupq_n_f32(1.0f);
    float32x4_t lo = vdupq_n_f32(-1.0f);
    int i = 0;
    for (; i + 4 <= len; i += 4) {
        float32x4_t v = vld1q_f32(&in[i]);
        v = vminq_f32(vmaxq_f32(v, lo), hi);
        v = vmulq_f32(v, scale);
        int32x4_t iv = vcvtnq_s32_f32(v); /* v0.20.68: al más cercano */
        int16x4_t sv = vqmovn_s32(iv);
        vst1_s16(&out[i], sv);
    }
    for (; i < len; i++) {
        float v = in[i];
        if (v > 1.0f) v = 1.0f;
        else if (v < -1.0f) v = -1.0f;
        out[i] = (short)lrintf(v * 32767.0f);
    }
#else
    for (int i = 0; i < len; ++i) {
        float v = in[i];
        if (v > 1.0f) {
            v = 1.0f;
        } else if (v < -1.0f) {
            v = -1.0f;
        }
        out[i] = (short)lrintf(v * 32767.0f);
    }
#endif
}
