/* XboxNX — sacar una ISO de un .zip o de un .7z. Ver descomprime.h.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "descomprime.h"
#include "idioma.h"
#include "7z/7z.h"
#include "7z/7zCrc.h"
#include "7z/Lzma2Dec.h"
#include "7z/LzmaDec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define ENTRA (1u << 20)     /* lo que se lee de una vez */
#define VENTANA 65536u       /* deflate64 mira 64 KB atrás */
#define COPIA_MAX 65538u     /* y copia hasta esto de una vez */
#define SALE (VENTANA + (1u << 20))
#define ATRAS 8u             /* infla puede devolver hasta 7 bytes */
#define COLCHON 64u           /* después de lo leído: se mira de a 8 bytes */

bool arc_nombre(const char *n)
{
    const char *e = strrchr(n, '.');
    return e && e != n && (!strcasecmp(e, ".zip") || !strcasecmp(e, ".7z"));
}

static uint32_t l16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t l32(const uint8_t *p) { return l16(p) | l16(p + 2) << 16; }
static uint64_t l64(const uint8_t *p) { return l32(p) | (uint64_t)l32(p + 4) << 32; }

/* ---- lo que sale ---- */

/* Un archivo que se está sacando: solo le interesan los bytes desde..desde+largo. */
typedef struct Saca {
    const ArcSalida *s;
    uint64_t van, desde, largo; /* de la secuencia descomprimida */
    uint32_t crc;
    bool parado;
} Saca;

static bool sale(Saca *x, const uint8_t *b, size_t n)
{
    uint64_t a = x->van, z = x->van + n;
    x->van = z;
    a = a < x->desde ? x->desde : a;
    z = z > x->desde + x->largo ? x->desde + x->largo : z;
    if (a < z) {
        const uint8_t *p = b + (a - (x->van - n));
        x->crc = CrcUpdate(x->crc, p, (size_t)(z - a));
        x->parado = !x->s->pone(x->s->u, p, (size_t)(z - a));
    } else {
        x->parado = !x->s->sigue(x->s->u);
    }
    return !x->parado;
}

/* ---- lo que entra ---- */

typedef struct Entra {
    const ArcFuente *f;
    uint64_t off, queda; /* de la fuente, sin leer */
    uint8_t *b;          /* ATRAS + ENTRA + COLCHON */
    const uint8_t *p, *fin;
    bool mal;
} Entra;

static void desde(Entra *e, uint64_t off, uint64_t n)
{
    e->off = off, e->queda = n;
    e->p = e->fin = e->b + ATRAS;
    e->mal = false;
}

/* Más, después de lo que quede sin usar. false: no se pudo leer. */
static bool entra(Entra *e)
{
    size_t q = e->fin > e->p ? (size_t)(e->fin - e->p) : 0, n = ENTRA - q;
    uint8_t *b = e->b + ATRAS;
    memmove(e->b, e->p - ATRAS, ATRAS + q);
    n = n > e->queda ? (size_t)e->queda : n;
    if (n && !e->f->lee(e->f->u, e->off, b + q, n)) {
        e->mal = true;
        n = 0;
    }
    e->off += n;
    e->queda -= n;
    e->p = b;
    e->fin = b + q + n;
    memset(b + q + n, 0, COLCHON);
    return !e->mal;
}

/* ---- deflate y deflate64 ---- */

#define L_BITS 10u
#define L_SUB 5u
#define D_BITS 9u
#define D_SUB 6u
#define SUBTABLA 0x80000000u

typedef struct Infla {
    uint32_t l[(1u << L_BITS) + (288u << L_SUB)], d[(1u << D_BITS) + (32u << D_SUB)];
    uint64_t bits;
    unsigned n;
} Infla;

/* Códigos de Huffman: por los primeros `bits` bits; los más largos, por otra tabla. */
static bool tabla(const uint8_t *len, unsigned n, uint32_t *t, unsigned bits, unsigned sub)
{
    unsigned cuantos[16] = {0}, sig[16], usa = 0;
    for (unsigned i = 0; i < n; i++) {
        cuantos[len[i]]++;
        usa += len[i] != 0;
    }
    int libre = 1;
    unsigned c = 0;
    cuantos[0] = 0;
    for (unsigned i = 1; i < 16; i++) {
        c = (c + cuantos[i - 1]) << 1;
        sig[i] = c;
        libre = libre * 2 - (int)cuantos[i];
        if (libre < 0) {
            return false;
        }
    }
    if (libre && usa > 1) {
        return false; /* incompleto: solo vale con un código, o con ninguno */
    }
    memset(t, 0, sizeof(*t) << bits);
    unsigned otra = 1u << bits;
    for (unsigned i = 0; i < n; i++) {
        unsigned k = len[i];
        if (!k) {
            continue;
        }
        unsigned v = sig[k]++, r = 0;
        for (unsigned j = 0; j < k; j++) {
            r |= (v >> j & 1) << (k - 1 - j);
        }
        uint32_t e = i << 8 | k;
        if (k <= bits) {
            for (unsigned j = r; j < 1u << bits; j += 1u << k) {
                t[j] = e;
            }
        } else {
            uint32_t *p = &t[r & ((1u << bits) - 1)];
            if (!*p) {
                memset(&t[otra], 0, sizeof(*t) << sub);
                *p = SUBTABLA | otra;
                otra += 1u << sub;
            }
            for (unsigned j = r >> bits; j < 1u << sub; j += 1u << (k - bits)) {
                t[(*p & ~SUBTABLA) + j] = e;
            }
        }
    }
    return true;
}

#define LLENA() do { \
        uint64_t w_; \
        memcpy(&w_, e->p, 8); \
        z->bits |= w_ << z->n; \
        e->p += (63 - z->n) >> 3; \
        z->n |= 56; \
    } while (0)
#define TIRA(k) (z->bits >>= (k), z->n -= (k))
#define TOMA(k) (uint32_t)(z->bits & ((1ull << (k)) - 1))

/* 0 bien, 1 parado, 2 mal. Lee de e, y deja en x. */
static int infla(Entra *e, bool d64, Saca *x)
{
    static const uint16_t lb[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t le[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint32_t db[32] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                                    4097, 6145, 8193, 12289, 16385, 24577, 32769, 49153};
    static const uint8_t orden[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int res = 2;
    Infla *z = malloc(sizeof(*z));
    uint8_t *o = malloc(SALE + COPIA_MAX + COLCHON);
    size_t n = 0, dado = 0; /* escrito en o, y entregado */
    if (!z || !o) {
        goto fin;
    }
    z->bits = 0, z->n = 0;
    for (bool ultimo = false; !ultimo;) {
#define MAS() (e->fin - e->p >= 1024 || !e->queda || entra(e))
        /* lo que quedó en z->bits ya se quitó de e->p: ver LLENA */
        if (!MAS() || e->p > e->fin + 8) {
            goto fin;
        }
        LLENA();
        ultimo = TOMA(1);
        TIRA(1);
        unsigned tipo = TOMA(2);
        TIRA(2);
        if (tipo == 0) {
            TIRA(z->n & 7);
            e->p -= z->n >> 3; /* de vuelta a bytes enteros */
            z->bits = 0, z->n = 0;
            if (e->fin - e->p < 4 || (l16(e->p) ^ l16(e->p + 2)) != 0xFFFF) {
                goto fin;
            }
            size_t k = l16(e->p);
            e->p += 4;
            while (k) {
                if (e->p >= e->fin && (!e->queda || !entra(e))) {
                    goto fin;
                }
                size_t q = (size_t)(e->fin - e->p);
                q = q > k ? k : q;
                memcpy(o + n, e->p, q);
                n += q, e->p += q, k -= q;
            }
            goto entrega;
        }
        uint8_t len[288 + 32];
        unsigned nl = 288, nd = 32;
        if (tipo == 1) {
            memset(len, 8, 144), memset(len + 144, 9, 112), memset(len + 256, 7, 24), memset(len + 280, 8, 8), memset(len + 288, 5, 32);
        } else if (tipo == 2) {
            uint8_t cl[19] = {0};
            uint32_t *t = z->d; /* prestada */
            nl = TOMA(5) + 257;
            TIRA(5);
            nd = TOMA(5) + 1;
            TIRA(5);
            unsigned nc = TOMA(4) + 4;
            TIRA(4);
            for (unsigned i = 0; i < nc; i++) {
                if (z->n < 3) {
                    LLENA();
                }
                cl[orden[i]] = (uint8_t)TOMA(3);
                TIRA(3);
            }
            if (nl > 286 || !tabla(cl, 19, t, D_BITS, D_SUB)) {
                goto fin;
            }
            for (unsigned i = 0; i < nl + nd;) {
                if (e->p > e->fin + 8) {
                    goto fin;
                }
                LLENA();
                uint32_t c = t[TOMA(D_BITS)];
                if (!c) {
                    goto fin;
                }
                TIRA(c & 0xFF);
                c >>= 8;
                if (c < 16) {
                    len[i++] = (uint8_t)c;
                    continue;
                }
                static const uint8_t mas[3] = {2, 3, 7}, base[3] = {3, 3, 11};
                unsigned r = base[c - 16] + TOMA(mas[c - 16]);
                TIRA(mas[c - 16]);
                if ((c == 16 && !i) || i + r > nl + nd) {
                    goto fin;
                }
                memset(len + i, c == 16 ? len[i - 1] : 0, r);
                i += r;
            }
            if (!len[256]) {
                goto fin;
            }
        } else {
            goto fin;
        }
        if (!tabla(len, nl, z->l, L_BITS, L_SUB) || !tabla(len + nl, nd, z->d, D_BITS, D_SUB)) {
            goto fin;
        }
        for (;;) {
            if (e->fin - e->p < 32) {
                if (!MAS() || e->p > e->fin + 8) {
                    goto fin;
                }
            }
            LLENA();
            uint32_t c = z->l[TOMA(L_BITS)];
            if (c & SUBTABLA) {
                c = z->l[(c & ~SUBTABLA) + (uint32_t)(z->bits >> L_BITS & ((1u << L_SUB) - 1))];
            }
            TIRA(c & 0xFF);
            if (c < 256u << 8) { /* una letra, y casi siempre otra detrás */
                if (!c) {
                    goto fin;
                }
                o[n++] = (uint8_t)(c >> 8);
                c = z->l[TOMA(L_BITS)];
                if (c && c < 256u << 8) {
                    TIRA(c & 0xFF);
                    o[n++] = (uint8_t)(c >> 8);
                }
            } else if ((c >>= 8) == 256) {
                break;
            } else {
                size_t k, dist;
                if ((c -= 257) > 28) {
                    goto fin;
                }
                if (d64 && c == 28) {
                    k = 3 + TOMA(16);
                    TIRA(16);
                } else {
                    k = lb[c] + TOMA(le[c]);
                    TIRA(le[c]);
                }
                if (z->n < 32) {
                    LLENA();
                }
                c = z->d[TOMA(D_BITS)];
                if (c & SUBTABLA) {
                    c = z->d[(c & ~SUBTABLA) + (uint32_t)(z->bits >> D_BITS & ((1u << D_SUB) - 1))];
                }
                if (!c) {
                    goto fin;
                }
                TIRA(c & 0xFF);
                c >>= 8;
                if (c > (d64 ? 31u : 29u)) {
                    goto fin;
                }
                unsigned m = c < 4 ? 0 : c / 2 - 1;
                dist = db[c] + TOMA(m);
                TIRA(m);
                if (dist > n) {
                    goto fin;
                }
                uint8_t *a = o + n;
                const uint8_t *b = a - dist;
                n += k;
                if (dist >= 8) {
                    for (; k > 8; k -= 8, a += 8, b += 8) {
                        memcpy(a, b, 8);
                    }
                }
                while (k--) {
                    *a++ = *b++;
                }
            }
            if (n >= SALE) {
                if (!sale(x, o + dado, n - dado)) {
                    res = 1;
                    goto fin;
                }
                memmove(o, o + n - VENTANA, VENTANA);
                n = dado = VENTANA;
            }
        }
    entrega:
        if (n >= SALE) {
            if (!sale(x, o + dado, n - dado)) {
                res = 1;
                goto fin;
            }
            memmove(o, o + n - VENTANA, VENTANA);
            n = dado = VENTANA;
        }
    }
    if (e->p - (z->n >> 3) > e->fin) { /* se acabó antes que el código */
        goto fin;
    }
    res = n == dado || sale(x, o + dado, n - dado) ? 0 : 1;
fin:
    free(o);
    free(z);
    return e->mal ? 2 : res;
}

/* ---- copiado tal cual, LZMA y LZMA2 ---- */

static int copiado(Entra *e, Saca *x)
{
    while (e->queda) {
        e->p = e->fin;
        if (!entra(e)) {
            return 2;
        }
        if (!sale(x, e->p, (size_t)(e->fin - e->p))) {
            return 1;
        }
    }
    return 0;
}

static void *pide(ISzAllocPtr p, size_t n) { (void)p; return n ? malloc(n) : NULL; }
static void suelta(ISzAllocPtr p, void *a) { (void)p; free(a); }
static const ISzAlloc k_mem = {pide, suelta};

/* hasta: cuánto sale en total. *sin_memoria: el diccionario no cupo. */
static int lzma(Entra *e, bool dos, const uint8_t *props, unsigned np, uint64_t hasta, Saca *x, bool *sin_memoria)
{
    CLzmaDec una;
    CLzma2Dec otra;
    CLzmaDec *d = dos ? &otra.decoder : &una;
    SRes r;
    if (dos) {
        Lzma2Dec_CONSTRUCT(&otra)
        r = np == 1 ? Lzma2Dec_Allocate(&otra, props[0], &k_mem) : SZ_ERROR_UNSUPPORTED;
    } else {
        LzmaDec_CONSTRUCT(&una)
        r = LzmaDec_Allocate(&una, props, np, &k_mem);
    }
    if (r != SZ_OK) {
        *sin_memoria = r == SZ_ERROR_MEM;
        return 2;
    }
    if (dos) {
        Lzma2Dec_Init(&otra);
    } else {
        LzmaDec_Init(&una);
    }
    int res = 0;
    for (uint64_t van = 0; van < hasta && !res;) {
        if (e->p == e->fin && e->queda && !entra(e)) {
            res = 2;
            break;
        }
        if (d->dicPos == d->dicBufSize) {
            d->dicPos = 0;
        }
        SizeT ini = d->dicPos, tope = d->dicBufSize - ini, q = (SizeT)(e->fin - e->p);
        tope = tope > SALE ? SALE : tope;
        tope = tope > hasta - van ? (SizeT)(hasta - van) : tope;
        ELzmaStatus st;
        r = dos ? Lzma2Dec_DecodeToDic(&otra, ini + tope, e->p, &q, LZMA_FINISH_ANY, &st)
                : LzmaDec_DecodeToDic(&una, ini + tope, e->p, &q, LZMA_FINISH_ANY, &st);
        e->p += q;
        SizeT k = d->dicPos - ini;
        van += k;
        if (r != SZ_OK || (!q && !k)) {
            res = 2;
        } else if (k && !sale(x, d->dic + ini, k)) {
            res = 1;
        }
    }
    if (dos) {
        Lzma2Dec_Free(&otra, &k_mem);
    } else {
        LzmaDec_Free(&una, &k_mem);
    }
    return res;
}

/* ---- zip ---- */

typedef struct Zip {
    uint64_t dir, largo, n; /* dónde está la lista de archivos */
} Zip;

static bool zip_mira(const ArcFuente *f, Zip *z)
{
    size_t n = f->largo < 65557 ? (size_t)f->largo : 65557;
    uint8_t *b = malloc(n), c[56];
    bool bien = false;
    if (b && n >= 22 && f->lee(f->u, f->largo - n, b, n)) {
        for (size_t i = n - 22 + 1; i-- > 0 && !bien;) {
            if (l32(b + i) != 0x06054B50 || i + 22 + l16(b + i + 20) > n) {
                continue;
            }
            uint64_t aqui = f->largo - n + i;
            z->n = l16(b + i + 10), z->largo = l32(b + i + 12), z->dir = l32(b + i + 16);
            if (aqui >= 20 && f->lee(f->u, aqui - 20, c, 20) && l32(c) == 0x07064B50) {
                uint64_t d = l64(c + 8);
                if (d > f->largo - 56 || !f->lee(f->u, d, c, 56) || l32(c) != 0x06064B50) {
                    continue;
                }
                z->n = l64(c + 32), z->largo = l64(c + 40), z->dir = l64(c + 48);
            }
            bien = z->largo <= aqui && z->dir <= aqui - z->largo;
        }
    }
    free(b);
    return bien;
}

static bool utf8(const char *s)
{
    for (const uint8_t *p = (const uint8_t *)s; *p;) {
        unsigned n = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 && *p > 0xC1 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : 9;
        if (n == 9) {
            return false;
        }
        for (p++; n; n--, p++) {
            if ((*p & 0xC0) != 0x80) {
                return false;
            }
        }
    }
    return true;
}

static ArcRes zip_saca(const ArcFuente *f, const ArcSalida *s, Entra *e, char *mal, size_t cap)
{
    Zip z;
    if (!zip_mira(f, &z) || z.largo > 64u << 20) {
        snprintf(mal, cap, TR("El zip está dañado o incompleto"));
        return ARC_MAL;
    }
    uint8_t *d = malloc((size_t)z.largo + 1);
    ArcRes res = ARC_NADA;
    if (!d || !f->lee(f->u, z.dir, d, (size_t)z.largo)) {
        free(d);
        snprintf(mal, cap, TR("No se pudo leer el zip"));
        return ARC_MAL;
    }
    const uint8_t *p = d, *fin = d + z.largo;
    for (uint64_t i = 0; i < z.n && res <= ARC_NADA; i++) {
        if (fin - p < 46 || l32(p) != 0x02014B50) {
            snprintf(mal, cap, TR("El zip está dañado o incompleto"));
            res = ARC_MAL;
            break;
        }
        unsigned marcas = l16(p + 8), forma = l16(p + 10), nn = l16(p + 28), nx = l16(p + 30), nc = l16(p + 32);
        uint32_t crc = l32(p + 16);
        uint64_t mide = l32(p + 20), largo = l32(p + 24), off = l32(p + 42);
        if ((size_t)(fin - p) < 46u + nn + nx + nc) {
            snprintf(mal, cap, TR("El zip está dañado o incompleto"));
            res = ARC_MAL;
            break;
        }
        char nombre[512];
        snprintf(nombre, sizeof(nombre), "%.*s", (int)nn, (const char *)p + 46);
        for (char *q = nombre; *q && !utf8(nombre); q++) { /* letras de MS-DOS */
            *q = (uint8_t)*q >= 0x80 ? '_' : *q;
        }
        for (const uint8_t *x = p + 46 + nn, *xf = x + nx; xf - x >= 4;) { /* zip64 */
            unsigned id = l16(x), k = l16(x + 2);
            const uint8_t *v = x + 4;
            x = v + k;
            if (id != 1 || x > xf) {
                continue;
            }
            uint64_t *campo[3] = {&largo, &mide, &off};
            for (int j = 0; j < 3; j++) {
                if (*campo[j] == 0xFFFFFFFFu && x - v >= 8) {
                    *campo[j] = l64(v);
                    v += 8;
                }
            }
        }
        p += 46 + nn + nx + nc;
        if (!largo || nombre[strlen(nombre) - (nombre[0] != 0)] == '/') {
            continue;
        }
        int q = s->quiere(s->u, nombre, largo);
        if (q <= 0) {
            res = q < 0 ? ARC_PARADO : res;
            continue;
        }
        uint8_t c[30];
        if (marcas & 1) {
            snprintf(mal, cap, TR("El zip tiene contraseña: descomprímelo en la computadora"));
        } else if (forma != 0 && forma != 8 && forma != 9) {
            snprintf(mal, cap, TR("Ese zip usa una compresión que XboxNX no conoce (%u): hazlo normal (Deflate) o en 7z"), forma);
        } else if (off > f->largo - 30 || !f->lee(f->u, off, c, 30) || l32(c) != 0x04034B50 ||
                   (off += 30 + l16(c + 26) + l16(c + 28)) > f->largo || mide > f->largo - off) {
            snprintf(mal, cap, TR("El zip está dañado o incompleto"));
        } else {
            Saca x = {s, 0, 0, largo, CRC_INIT_VAL, false};
            desde(e, off, mide);
            int r = forma ? infla(e, forma == 9, &x) : copiado(e, &x);
            bool bien = !r && x.van == largo && CRC_GET_DIGEST(x.crc) == crc;
            bool guardado = s->acaba(s->u, bien);
            res = r == 1 || (bien && !guardado) ? ARC_PARADO : bien ? ARC_BIEN : ARC_MAL;
            if (res == ARC_MAL) {
                snprintf(mal, cap, e->mal ? TR("No se pudo leer el zip") : TR("El zip está dañado: vuelve a pasarlo"));
            }
            continue;
        }
        s->acaba(s->u, false);
        res = ARC_MAL;
    }
    free(d);
    return res;
}

/* ---- 7z ---- */

typedef struct Busca {
    ISeekInStream vt;
    const ArcFuente *f;
    uint64_t pos;
} Busca;

static SRes busca_lee(ISeekInStreamPtr p, void *b, size_t *n)
{
    Busca *u = (Busca *)(void *)((char *)(uintptr_t)p - offsetof(Busca, vt));
    uint64_t hay = u->pos < u->f->largo ? u->f->largo - u->pos : 0;
    *n = *n > hay ? (size_t)hay : *n;
    if (*n && !u->f->lee(u->f->u, u->pos, b, *n)) {
        return SZ_ERROR_READ;
    }
    u->pos += *n;
    return SZ_OK;
}

static SRes busca_va(ISeekInStreamPtr p, Int64 *pos, ESzSeek de)
{
    Busca *u = (Busca *)(void *)((char *)(uintptr_t)p - offsetof(Busca, vt));
    Int64 a = de == SZ_SEEK_SET ? 0 : de == SZ_SEEK_CUR ? (Int64)u->pos : (Int64)u->f->largo;
    if (a + *pos < 0) {
        return SZ_ERROR_PARAM;
    }
    *pos += a;
    u->pos = (uint64_t)*pos;
    return SZ_OK;
}

static void nombre16(const CSzArEx *a, UInt32 i, char *o, size_t cap)
{
    size_t n = SzArEx_GetFileNameUtf16(a, i, NULL), k = 0;
    UInt16 *w = malloc((n + 1) * sizeof(*w));
    o[0] = 0;
    if (!w) {
        return;
    }
    SzArEx_GetFileNameUtf16(a, i, w);
    for (size_t j = 0; j < n && w[j] && k + 5 < cap; j++) {
        uint32_t c = w[j];
        if (c >= 0xD800 && c < 0xDC00 && j + 1 < n && w[j + 1] >= 0xDC00 && w[j + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (w[++j] - 0xDC00u);
        }
        if (c < 0x80) {
            o[k++] = (char)c;
        } else if (c < 0x800) {
            o[k++] = (char)(0xC0 | c >> 6), o[k++] = (char)(0x80 | (c & 63));
        } else if (c < 0x10000) {
            o[k++] = (char)(0xE0 | c >> 12), o[k++] = (char)(0x80 | (c >> 6 & 63)), o[k++] = (char)(0x80 | (c & 63));
        } else {
            o[k++] = (char)(0xF0 | c >> 18), o[k++] = (char)(0x80 | (c >> 12 & 63)), o[k++] = (char)(0x80 | (c >> 6 & 63)), o[k++] = (char)(0x80 | (c & 63));
        }
    }
    o[k] = 0;
    free(w);
}

/* Un archivo de adentro, el i. */
static ArcRes siete_uno(const ArcFuente *f, const ArcSalida *s, Entra *e, const CSzArEx *a, UInt32 i, char *mal, size_t cap)
{
    const UInt32 c = a->FileToFolder[i];
    const CSzAr *db = &a->db;
    CSzFolder fo;
    CSzData sd = {db->CodersData + db->FoCodersOffsets[c], db->FoCodersOffsets[c + 1] - db->FoCodersOffsets[c]};
    const Byte *ini = sd.Data;
    ArcRes res = ARC_MAL;
    if (SzGetNextFolderItem(&fo, &sd) != SZ_OK) {
        snprintf(mal, cap, TR("Ese 7z usa una compresión que XboxNX no conoce: hazlo normal (LZMA2)"));
    } else {
        UInt32 m = fo.Coders[0].MethodID;
        bool clave = false;
        for (UInt32 j = 0; j < fo.NumCoders; j++) {
            clave |= fo.Coders[j].MethodID == 0x06F10701;
        }
        if (clave) {
            snprintf(mal, cap, TR("El 7z tiene contraseña: descomprímelo en la computadora"));
        } else if (fo.NumCoders != 1 || fo.NumPackStreams != 1 || (m != 0 && m != 0x21 && m != 0x30101 && m != 0x40108 && m != 0x40109)) {
            snprintf(mal, cap, TR("Ese 7z usa una compresión que XboxNX no conoce (%X): hazlo normal (LZMA2)"), (unsigned)m);
        } else {
            UInt32 pk = db->FoStartPackStreamIndex[c];
            uint64_t todo = SzAr_GetFolderUnpackSize(db, c);
            Saca x = {s, 0, a->UnpackPositions[i] - a->UnpackPositions[a->FolderToFile[c]], SzArEx_GetFileSize(a, i), CRC_INIT_VAL, false};
            bool memoria = false;
            desde(e, a->dataPos + db->PackPositions[pk], db->PackPositions[pk + 1] - db->PackPositions[pk]);
            uint64_t hasta = x.desde + x.largo; /* lo que sigue no hace falta */
            int r = 2;
            if (hasta <= todo && e->off <= f->largo && e->queda <= f->largo - e->off) {
                r = m == 0 ? copiado(e, &x) : m == 0x40108 || m == 0x40109 ? infla(e, m == 0x40109, &x) :
                    lzma(e, m == 0x21, ini + fo.Coders[0].PropsOffset, fo.Coders[0].PropsSize, hasta, &x, &memoria);
            }
            uint32_t crc = CRC_GET_DIGEST(x.crc);
            bool bien = !r && x.van >= hasta && (!SzBitWithVals_Check(&a->CRCs, i) || a->CRCs.Vals[i] == crc);
            bool guardado = s->acaba(s->u, bien);
            if (!bien && r != 1) {
                snprintf(mal, cap, "%s", memoria ? TR("No hay memoria: abre XboxNX desde un juego (con R apretado), no desde el Álbum") :
                                         e->mal ? TR("No se pudo leer el 7z") : TR("El 7z está dañado: vuelve a pasarlo"));
            }
            return r == 1 || (bien && !guardado) ? ARC_PARADO : bien ? ARC_BIEN : ARC_MAL;
        }
    }
    s->acaba(s->u, false);
    return res;
}

static ArcRes siete_saca(const ArcFuente *f, const ArcSalida *s, Entra *e, char *mal, size_t cap)
{
    Busca u = {{busca_lee, busca_va}, f, 0};
    CLookToRead2 l;
    CSzArEx a;
    memset(&l, 0, sizeof(l));
    LookToRead2_CreateVTable(&l, False);
    l.buf = malloc(1u << 18);
    l.bufSize = 1u << 18;
    l.realStream = &u.vt;
    LookToRead2_INIT(&l)
    SzArEx_Init(&a);
    SRes r = l.buf ? SzArEx_Open(&a, &l.vt, &k_mem, &k_mem) : SZ_ERROR_MEM;
    ArcRes res = ARC_NADA;
    if (r != SZ_OK) {
        snprintf(mal, cap, "%s", r == SZ_ERROR_UNSUPPORTED ? TR("Ese 7z tiene contraseña, o usa una compresión que XboxNX no conoce") :
                                 r == SZ_ERROR_MEM ? TR("No hay memoria para abrir el 7z") : TR("El 7z está dañado o incompleto"));
        res = ARC_MAL;
    }
    for (UInt32 i = 0; res <= ARC_NADA && i < a.NumFiles; i++) {
        if (SzArEx_IsDir(&a, i) || a.FileToFolder[i] == (UInt32)-1 || !SzArEx_GetFileSize(&a, i)) {
            continue;
        }
        char nombre[512];
        nombre16(&a, i, nombre, sizeof(nombre));
        int q = s->quiere(s->u, nombre, SzArEx_GetFileSize(&a, i));
        if (q) {
            res = q < 0 ? ARC_PARADO : siete_uno(f, s, e, &a, i, mal, cap);
        }
    }
    SzArEx_Free(&a, &k_mem);
    free(l.buf);
    return res;
}

/* ---- */

static const uint8_t k_siete[6] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};

ArcRes arc_saca(const ArcFuente *f, const ArcSalida *s, char *mal, size_t cap)
{
    uint8_t c[6];
    Entra e = {.f = f, .b = calloc(1, ATRAS + ENTRA + COLCHON)};
    ArcRes r = ARC_MAL;
    mal[0] = 0;
    CrcGenerateTable();
    if (!e.b) {
        snprintf(mal, cap, TR("No hay memoria"));
    } else if (f->largo < 32 || !f->lee(f->u, 0, c, 6)) {
        snprintf(mal, cap, TR("No se pudo leer lo que llegó"));
    } else {
        r = !memcmp(c, k_siete, 6) ? siete_saca(f, s, &e, mal, cap) : zip_saca(f, s, &e, mal, cap);
    }
    free(e.b);
    return r;
}

bool arc_completo(const ArcFuente *f)
{
    uint8_t c[32];
    Zip z;
    if (f->largo < 32 || !f->lee(f->u, 0, c, 32)) {
        return false;
    }
    if (!memcmp(c, k_siete, 6)) {
        uint64_t off = l64(c + 12), n = l64(c + 20);
        return off <= f->largo - 32 && n <= f->largo - 32 - off;
    }
    return zip_mira(f, &z);
}
