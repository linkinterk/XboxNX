/* XboxNX — el hash de bytes que usan gpu_vk.c (texturas) y nv2a_sw.c (vértices). */
#ifndef XBOXNX_HASH64_H
#define XBOXNX_HASH64_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef __ARM_FEATURE_CRC32
#include <arm_acle.h>
#endif

/* v0.20.23: de a 32 bytes, en cuatro cadenas que no se esperan entre sí. En la
 * Switch, con el CRC del procesador (una palabra por ciclo; de a una, cada
 * multiplicación esperaba a la anterior: ocho ciclos). Los valores no son los
 * mismos en la PC, y no importa: solo se comparan entre ellos. */
static inline uint64_t hash64(const uint8_t *p, size_t n, uint64_t h)
{
    h ^= 0x9E3779B97F4A7C15ull * (n + 1);
    if (n >= 64) {
#ifdef __ARM_FEATURE_CRC32
        uint32_t a = 0x9E3779B9u, b = 0x7F4A7C15u, c = 0xF39CC060u, d = 0x5CEDC834u;
        for (; n >= 32; p += 32, n -= 32) {
            uint64_t v[4];
            memcpy(v, p, 32);
            a = __crc32cd(a, v[0]), b = __crc32cd(b, v[1]), c = __crc32cd(c, v[2]), d = __crc32cd(d, v[3]);
        }
        uint64_t w[2] = {(uint64_t)a << 32 | b, (uint64_t)c << 32 | d};
#else
        uint64_t a = 1, b = 2, c = 3, d = 4;
        for (; n >= 32; p += 32, n -= 32) {
            uint64_t v[4];
            memcpy(v, p, 32);
            a = (a ^ v[0]) * 0x100000001B3ull, b = (b ^ v[1]) * 0x100000001B3ull;
            c = (c ^ v[2]) * 0x100000001B3ull, d = (d ^ v[3]) * 0x100000001B3ull;
            a ^= a >> 29, b ^= b >> 29, c ^= c >> 29, d ^= d >> 29;
        }
        uint64_t w[2] = {a * 0x9E3779B97F4A7C15ull ^ b, c * 0xC2B2AE3D27D4EB4Full ^ d};
#endif
        for (int i = 0; i < 2; i++) {
            h = (h ^ w[i]) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 32;
        }
    }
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

#endif
