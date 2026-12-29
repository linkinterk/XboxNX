/*
 * XboxNX — SHA-1 (FIPS 180-4), implementación propia y mínima.
 * v0.20.58: en ARM, con las instrucciones que trae el procesador de la Switch
 * (unas diez veces más rápido): Halo 2 firma varios MB en cada punto de control.
 */
#include "sha1.h"

#include <string.h>

#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_CRYPTO) && !defined(__ARM_FEATURE_SHA2)
#pragma GCC target("+crypto") /* las pruebas; la app ya se compila así */
#endif
#include <arm_neon.h>

void sha1_blocks(uint32_t h[5], const uint8_t *p, size_t n)
{
    uint32x4_t abcd = vld1q_u32(h);
    uint32_t e0 = h[4];
    const uint32x4_t k0 = vdupq_n_u32(0x5A827999), k1 = vdupq_n_u32(0x6ED9EBA1), k2 = vdupq_n_u32(0x8F1BBCDC), k3 = vdupq_n_u32(0xCA62C1D6);
    for (; n; n--, p += 64) {
        const uint32x4_t abcd0 = abcd;
        const uint32_t e = e0;
        uint32x4_t w[4];
        for (int i = 0; i < 4; i++) {
            w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16 * i)));
        }
        /* cuatro rondas: la e que sigue sale de la a de ahora */
#define R(op, k, i) do { \
        const uint32x4_t t = vaddq_u32(w[(i) & 3], k); \
        const uint32_t s = vsha1h_u32(vgetq_lane_u32(abcd, 0)); \
        abcd = op(abcd, e0, t); \
        e0 = s; \
        w[(i) & 3] = vsha1su1q_u32(vsha1su0q_u32(w[(i) & 3], w[((i) + 1) & 3], w[((i) + 2) & 3]), w[((i) + 3) & 3]); \
    } while (0)
        R(vsha1cq_u32, k0, 0); R(vsha1cq_u32, k0, 1); R(vsha1cq_u32, k0, 2); R(vsha1cq_u32, k0, 3); R(vsha1cq_u32, k0, 4);
        R(vsha1pq_u32, k1, 5); R(vsha1pq_u32, k1, 6); R(vsha1pq_u32, k1, 7); R(vsha1pq_u32, k1, 8); R(vsha1pq_u32, k1, 9);
        R(vsha1mq_u32, k2, 10); R(vsha1mq_u32, k2, 11); R(vsha1mq_u32, k2, 12); R(vsha1mq_u32, k2, 13); R(vsha1mq_u32, k2, 14);
        R(vsha1pq_u32, k3, 15); R(vsha1pq_u32, k3, 16); R(vsha1pq_u32, k3, 17); R(vsha1pq_u32, k3, 18); R(vsha1pq_u32, k3, 19);
#undef R
        abcd = vaddq_u32(abcd, abcd0);
        e0 += e;
    }
    vst1q_u32(h, abcd);
    h[4] = e0;
}
#else
static uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

void sha1_blocks(uint32_t h[5], const uint8_t *p, size_t n)
{
    for (; n; n--, p += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; i++) {
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
#define R(f, k) do { \
        if (i >= 16) { \
            w[i & 15] = rol(w[(i + 13) & 15] ^ w[(i + 8) & 15] ^ w[(i + 2) & 15] ^ w[i & 15], 1); \
        } \
        const uint32_t t = rol(a, 5) + (f) + e + (k) + w[i & 15]; \
        e = d, d = c, c = rol(b, 30), b = a, a = t; \
    } while (0)
        int i = 0;
        for (; i < 20; i++) R(d ^ (b & (c ^ d)), 0x5A827999);
        for (; i < 40; i++) R(b ^ c ^ d, 0x6ED9EBA1);
        for (; i < 60; i++) R((b & c) | (d & (b | c)), 0x8F1BBCDC);
        for (; i < 80; i++) R(b ^ c ^ d, 0xCA62C1D6);
#undef R
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
}
#endif

void sha1_init(Sha1 *s)
{
    static const uint32_t iv[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    memcpy(s->h, iv, sizeof(iv));
    s->len = 0;
    s->n = 0;
}

void sha1_update(Sha1 *s, const void *data, size_t len)
{
    const uint8_t *p = data;
    s->len += len;
    while (len) {
        if (!s->n && len >= 64) { /* enteros: de donde están */
            const size_t b = len / 64;
            sha1_blocks(s->h, p, b);
            p += b * 64;
            len -= b * 64;
            continue;
        }
        size_t take = 64 - s->n;
        if (take > len) {
            take = len;
        }
        memcpy(s->buf + s->n, p, take);
        s->n += take;
        p += take;
        len -= take;
        if (s->n == 64) {
            sha1_blocks(s->h, s->buf, 1);
            s->n = 0;
        }
    }
}

void sha1_final(Sha1 *s, uint8_t out[20])
{
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80;
    sha1_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->n != 56) {
        sha1_update(s, &zero, 1);
    }
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) {
        lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha1_update(s, lenb, 8);
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(s->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)s->h[i];
    }
}
