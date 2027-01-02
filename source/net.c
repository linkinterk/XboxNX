/*
 * XboxNX — la red del Xbox (v0.23.0).
 *
 * El XDK lleva su pila de red (XNet) dentro de cada juego: maneja sola la
 * tarjeta del MCPX (0xFEF00000), así que con emular la tarjeta basta para que
 * System Link y Xbox Live corran con el código del propio juego.
 *
 *   tarjeta    registros y anillos, en el hilo del juego
 *   enlace     cada trama entera en un datagrama UDP ("XBL1" + trama, puerto
 *              30740) a la dirección de difusión del Wi-Fi: todas las consolas
 *              de la casa quedan en un mismo cable. Es el formato de h2nx.
 *   enrutador  10.0.0.1: UDP y TCP a Internet, para Insignia
 *
 * Adaptado de h2nx (xboxrecomp-toolkit/src/kernel/nvnet.c, nvnet_link.c y
 * nvnet_nat.c, Copyright (c) 2026 sp00nz, licencia MIT), que sigue a forcedeth
 * y a xemu. Aquí un solo hilo hace todos los sockets: no hay candados
 * cruzados, y el juego solo toca dos colas.
 *
 * Nada sale a Internet sin la EEPROM de la consola del usuario, comprobada
 * (ksys.c). En red.txt no van contenidos, ni la MAC, ni la serie, ni claves.
 */
#include "net.h"
#include "idioma.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "kernel.h"
#include "vm.h"

#ifdef __SWITCH__
#include <switch.h>
#endif

#define FRAME_MAX 1600
#ifndef NET_PRUEBA
#define NET_PRUEBA 0 /* tests/net_test.c: Internet es esta PC */
#endif
#define LINK_PORT 30740
#define ROUTER_IP 0x0A000001u /* 10.0.0.1 */

typedef struct {
    int len;
    uint8_t d[FRAME_MAX];
} Frame;

/* Una cola de tramas entre el hilo del juego y el de la red. */
#define QN 128
typedef struct {
    pthread_mutex_t m;
    unsigned head, n, lost;
    Frame f[QN];
} Queue;

static bool q_push(Queue *q, const uint8_t *d, int len)
{
    if (len <= 0 || len > FRAME_MAX) {
        return false;
    }
    pthread_mutex_lock(&q->m);
    bool ok = q->n < QN;
    if (ok) {
        Frame *f = &q->f[(q->head + q->n) % QN];
        memcpy(f->d, d, (size_t)len);
        f->len = len;
        __atomic_store_n(&q->n, q->n + 1, __ATOMIC_RELEASE);
    } else {
        q->lost++;
    }
    pthread_mutex_unlock(&q->m);
    return ok;
}

static bool q_pop(Queue *q, Frame *out)
{
    if (!__atomic_load_n(&q->n, __ATOMIC_ACQUIRE)) {
        return false;
    }
    pthread_mutex_lock(&q->m);
    bool ok = q->n > 0;
    if (ok) {
        out->len = q->f[q->head].len;
        memcpy(out->d, q->f[q->head].d, (size_t)out->len);
        q->head = (q->head + 1) % QN;
        __atomic_store_n(&q->n, q->n - 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&q->m);
    return ok;
}

static void q_clear(Queue *q)
{
    pthread_mutex_lock(&q->m);
    q->head = q->lost = 0;
    __atomic_store_n(&q->n, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&q->m);
}

static Queue g_tx = {.m = PTHREAD_MUTEX_INITIALIZER}; /* del juego a la red */
static Queue g_rx = {.m = PTHREAD_MUTEX_INITIALIZER}; /* de la red al juego */

static struct {
    int want, mode;       /* lo elegido; lo que usa el juego en marcha */
    bool on, thread, live; /* live: con salida a Internet */
    volatile bool quit;
    Kernel *k;
    char log[260];
    unsigned lines;
    uint8_t mac[6];
    unsigned sent, got, links, inet_out, inet_in;
    int state;            /* 0 sin enlace, 1 bien, -1 sin Wi-Fi */
    uint8_t peer[8][6];   /* otras consolas oídas */
    unsigned npeer;
    uint32_t peer_ms;     /* la última vez */
} N;

static uint32_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u);
}

/* red.txt: lo que pasa, a lo más 600 líneas por juego. Quien anota no toca la
 * SD: lo escribe el hilo de la red (log_flush). */
static char g_logb[8192];
static size_t g_logn;
static bool g_log_new, g_log_keep;
void net_log_keep(void) { g_log_keep = true; }
static pthread_mutex_t g_logm = PTHREAD_MUTEX_INITIALIZER;
static void __attribute__((format(printf, 1, 2))) nlog(const char *fmt, ...)
{
    if (!N.log[0]) {
        return;
    }
    char b[560];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    int n = snprintf(b, sizeof(b), "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list a;
    va_start(a, fmt);
    vsnprintf(b + n, sizeof(b) - (size_t)n - 1, fmt, a);
    va_end(a);
    strcat(b, "\n");
    size_t l = strlen(b);
    pthread_mutex_lock(&g_logm);
    if (N.lines < 600 && g_logn + l < sizeof(g_logb)) {
        memcpy(g_logb + g_logn, b, l);
        g_logn += l;
        N.lines++;
    }
    pthread_mutex_unlock(&g_logm);
}

static void log_flush(void)
{
    static char b[sizeof(g_logb)];
    pthread_mutex_lock(&g_logm);
    size_t n = g_logn;
    memcpy(b, g_logb, n);
    g_logn = 0;
    bool first = g_log_new;
    g_log_new = g_log_new && !n;
    pthread_mutex_unlock(&g_logm);
    FILE *f = n ? fopen(N.log, first ? "w" : "a") : NULL;
    if (f) {
        fwrite(b, 1, n, f);
        fclose(f);
    }
}

/* ---- bytes ---- */
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16), put16(p + 2, v & 0xFFFF); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }

static uint16_t csum(const uint8_t *p, int n, uint32_t s)
{
    for (int i = 0; i + 1 < n; i += 2) {
        s += get16(p + i);
    }
    if (n & 1) {
        s += (uint32_t)p[n - 1] << 8;
    }
    while (s >> 16) {
        s = (s & 0xFFFFu) + (s >> 16);
    }
    return (uint16_t)~s;
}

static const char *ipstr(uint32_t ip)
{
    static __thread char b[4][20];
    static __thread int i;
    char *o = b[i++ & 3];
    snprintf(o, 20, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    return o;
}

/* ================================================================ la tarjeta */

#define R_IRQ_STATUS 0x000
#define R_IRQ_MASK 0x004
#define R_TX_CONTROL 0x084
#define R_TX_STATUS 0x088
#define R_PACKET_FILTER 0x08C
#define R_RX_CONTROL 0x094
#define R_RX_STATUS 0x098
#define R_MAC_A 0x0A8
#define R_MAC_B 0x0AC
#define R_MCAST_ADDR_A 0x0B0
#define R_MCAST_ADDR_B 0x0B4
#define R_MCAST_MASK_A 0x0B8
#define R_MCAST_MASK_B 0x0BC
#define R_TX_RING 0x100
#define R_RX_RING 0x104
#define R_RING_SIZE 0x108
#define R_LINKSPEED 0x110
#define R_TX_CUR 0x11C
#define R_RX_CUR 0x120
#define R_SETUP5 0x130
#define R_TX_NEXT 0x134
#define R_RX_NEXT 0x138
#define R_TXRX_CONTROL 0x144
#define R_MII_STATUS 0x180
#define R_ADAPTER_CONTROL 0x188
#define R_MDIO_ADDR 0x190
#define R_MDIO_DATA 0x194
#define R_POWERSTATE 0x26C
#define NIC_REGS 0x400u

#define IRQ_RX 0x02u
#define IRQ_TX 0x10u
#define TXRX_KICK 0x01u
#define TXRX_BIT1 0x02u
#define TXRX_DMA_OFF 0x04u
#define TXRX_IDLE 0x08u
#define TXRX_RESET 0x10u
#define ADAPTER_LINKUP 0x04u
#define MDIO_INUSE 0x8000u
#define MDIO_WRITE 0x0400u
#define FILTER_MYADDR 0x20u
#define TX_VALID 0x8000u
#define TX_LASTS 0x0101u
#define TX_ERRBITS 0x7C08u
#define RX_DONE 0x0011u /* DESCVALID y BIT4 */
#define RX_AVAIL 0x8000u

static uint32_t g_reg[NIC_REGS / 4];
#define REG(o) g_reg[(o) / 4]
static uint16_t g_phy[32];
static uint8_t g_txb[FRAME_MAX];
static int g_txlen;
static Frame g_cur; /* recibida, esperando un hueco en el anillo */
static bool g_cur_on;
static unsigned g_shown_tx, g_shown_rx;

static void nic_reset(void)
{
    memset(g_reg, 0, sizeof(g_reg));
    REG(R_TXRX_CONTROL) = TXRX_IDLE;
    REG(R_ADAPTER_CONTROL) = ADAPTER_LINKUP;
    REG(R_LINKSPEED) = 100;
    REG(R_POWERSTATE) = 0x8000u;
    memset(g_phy, 0, sizeof(g_phy));
    g_phy[0] = 0x1100; /* autonegociación, full dúplex */
    g_phy[1] = 0x782D; /* 10/100, terminada, con enlace */
    g_phy[4] = 0x01E1;
    g_phy[5] = 0x45E1;
    g_txlen = 0;
    g_cur_on = false;
    g_shown_tx = g_shown_rx = 0;
}

static uint8_t *ram(Kernel *k, uint32_t pa, uint32_t len)
{
    pa &= VM_RAM_SIZE - 1;
    return len <= VM_RAM_SIZE && pa <= VM_RAM_SIZE - len ? k->vm->ram + pa : NULL;
}

/* Lo que se escribe en la RAM, por si una página tenía código traducido. */
static void ram_wrote(Kernel *k, uint32_t pa, uint32_t len)
{
    pa &= VM_RAM_SIZE - 1;
    while (len) {
        uint32_t o = pa & 4095, n = 4096 - o < len ? 4096 - o : len;
        vm_touch_range(k->vm, pa >> 12, o, n);
        pa += n, len -= n;
    }
}

static uint32_t ring_at(bool tx)
{
    uint32_t n = (tx ? REG(R_RING_SIZE) & 0xFFFFu : REG(R_RING_SIZE) >> 16) + 1;
    uint32_t base = REG(tx ? R_TX_RING : R_RX_RING), next = REG(tx ? R_TX_NEXT : R_RX_NEXT);
    if (next < base || next + 8 > base + n * 8) {
        next = base;
    }
    REG(tx ? R_TX_NEXT : R_RX_NEXT) = REG(tx ? R_TX_CUR : R_RX_CUR) = next;
    return next;
}

static void ring_advance(bool tx)
{
    uint32_t n = (tx ? REG(R_RING_SIZE) & 0xFFFFu : REG(R_RING_SIZE) >> 16) + 1;
    uint32_t base = REG(tx ? R_TX_RING : R_RX_RING), next = REG(tx ? R_TX_CUR : R_RX_CUR) + 8;
    REG(tx ? R_TX_NEXT : R_RX_NEXT) = next >= base + n * 8 ? base : next;
}

/* Qué es una trama, para red.txt (sin la MAC ni la dirección de la consola). */
static void show(const char *what, const uint8_t *f, int n)
{
    if (n < 34 || get16(f + 12) != 0x0800) {
        nlog("%s: %d bytes, tipo %04X%s", what, n, n >= 14 ? get16(f + 12) : 0, f[0] == 0xFF ? ", a todos" : "");
        return;
    }
    const uint8_t *ip = f + 14;
    int ihl = (ip[0] & 15) * 4;
    uint32_t dst = get32(ip + 16);
    const uint8_t *u = ip + ihl;
    nlog("%s: %d bytes, IP proto %u%s, puertos %u -> %u", what, n, ip[9],
         dst == 0xFFFFFFFFu || f[0] == 0xFF ? ", a todos" : dst >> 24 == 10 ? ", a una consola" : "",
         n >= 14 + ihl + 4 ? get16(u) : 0, n >= 14 + ihl + 4 ? get16(u + 2) : 0);
}

/* DHCP, contestado aquí mismo: 10.x.y.z/8 según la MAC (como h2nx: todas las
 * consolas en una subred). Con Insignia, además el enrutador y su DNS. */
static bool dhcp(const uint8_t *f, int len)
{
    if (len < 14 + 20 + 8 + 240 || get16(f + 12) != 0x0800 || f[14 + 9] != 17) {
        return false;
    }
    int ihl = (f[14] & 15) * 4;
    const uint8_t *u = f + 14 + ihl, *bp = u + 8;
    if (len < 14 + ihl + 8 + 240 || get16(u) != 68 || get16(u + 2) != 67 || bp[0] != 1 || get32(bp + 236) != 0x63825363u) {
        return false;
    }
    int type = 0;
    for (const uint8_t *o = bp + 240; o + 2 < f + len && *o != 255;) {
        if (*o == 0) {
            o++;
            continue;
        }
        if (o[0] == 53) {
            type = o[2];
        }
        o += 2 + o[1];
    }
    if (type != 1 && type != 3) {
        return type != 0;
    }
    uint8_t r[400];
    memset(r, 0, sizeof(r));
    memset(r, 0xFF, 6);
    static const uint8_t rmac[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
    memcpy(r + 6, rmac, 6);
    put16(r + 12, 0x0800);
    uint8_t *h = r + 14, *v = r + 34, *b = r + 42;
    b[0] = 2, b[1] = 1, b[2] = 6;
    memcpy(b + 4, bp + 4, 4);
    memcpy(b + 10, bp + 10, 2);
    const uint8_t *m = N.mac;
    b[16] = 10, b[17] = m[3], b[18] = m[4], b[19] = (uint8_t)(2 + m[5] % 252);
    put32(b + 20, ROUTER_IP);
    memcpy(b + 28, bp + 28, 16);
    put32(b + 236, 0x63825363u);
    uint8_t *o = b + 240;
#define OPT4(c, x) (*o++ = (c), *o++ = 4, put32(o, (x)), o += 4)
    *o++ = 53, *o++ = 1, *o++ = type == 1 ? 2 : 5;
    OPT4(54, ROUTER_IP);
    OPT4(51, 0xFFFFFFFFu);
    OPT4(1, 0xFF000000u);
    if (N.live) {
        OPT4(3, ROUTER_IP);
        *o++ = 6, *o++ = 8;
        put32(o, 0x2E6540AFu), put32(o + 4, 0x01010101u); /* 46.101.64.175 (Insignia) y 1.1.1.1 */
        o += 8;
    }
#undef OPT4
    *o++ = 255;
    int blen = (int)(o - b) < 300 ? 300 : (int)(o - b);
    put16(v, 67), put16(v + 2, 68), put16(v + 4, 8 + (uint32_t)blen);
    h[0] = 0x45, h[8] = 64, h[9] = 17;
    put16(h + 2, 28 + (uint32_t)blen);
    put32(h + 12, ROUTER_IP), put32(h + 16, 0xFFFFFFFFu);
    put16(h + 10, csum(h, 20, 0));
    q_push(&g_rx, r, 42 + blen);
    nlog("DHCP: dirección dada al juego%s", N.live ? ", con salida a Internet" : "");
    return true;
}

static void tx_kick(Kernel *k)
{
    if (!(REG(R_TX_CONTROL) & 1) || (REG(R_TXRX_CONTROL) & TXRX_DMA_OFF) || !REG(R_TX_RING)) {
        return;
    }
    uint32_t n = (REG(R_RING_SIZE) & 0xFFFFu) + 1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t at = ring_at(true), buf;
        uint8_t *d = ram(k, at, 8);
        uint16_t ln, fl;
        if (!d) {
            break;
        }
        memcpy(&buf, d, 4), memcpy(&ln, d + 4, 2), memcpy(&fl, d + 6, 2);
        if (!(fl & TX_VALID)) {
            break;
        }
        uint32_t len = (uint32_t)ln + 1;
        const uint8_t *src = ram(k, buf, len);
        if (src && g_txlen + len <= FRAME_MAX) {
            memcpy(g_txb + g_txlen, src, len);
            g_txlen += (int)len;
        }
        fl &= (uint16_t)~(TX_VALID | TX_ERRBITS);
        memcpy(d + 6, &fl, 2);
        ram_wrote(k, at + 6, 2);
        ring_advance(true);
        if (fl & TX_LASTS) {
            if (g_shown_tx < 60) {
                g_shown_tx++;
                show("el juego manda", g_txb, g_txlen);
            }
            if (g_txlen >= 14 && !dhcp(g_txb, g_txlen)) {
                q_push(&g_tx, g_txb, g_txlen);
            }
            g_txlen = 0;
            __atomic_fetch_or(&REG(R_IRQ_STATUS), IRQ_TX, __ATOMIC_RELAXED);
        }
    }
}

static bool rx_accept(const uint8_t *f, int len)
{
    static const uint8_t bc[6] = {255, 255, 255, 255, 255, 255};
    if (len < 14) {
        return false;
    }
    if (!memcmp(f, bc, 6) || !(REG(R_PACKET_FILTER) & FILTER_MYADDR)) {
        return true;
    }
    uint32_t a = (uint32_t)f[0] | (uint32_t)f[1] << 8 | (uint32_t)f[2] << 16 | (uint32_t)f[3] << 24;
    uint32_t b = (uint32_t)f[4] | (uint32_t)f[5] << 8;
    if (f[0] & 1) {
        uint32_t ka = REG(R_MCAST_MASK_A), kb = REG(R_MCAST_MASK_B) & 0xFFFF;
        return (a & ka) == (REG(R_MCAST_ADDR_A) & ka) && (b & kb) == (REG(R_MCAST_ADDR_B) & kb);
    }
    return a == REG(R_MAC_A) && b == (REG(R_MAC_B) & 0xFFFF);
}

/* Lo recibido, a los descriptores que el juego dejó libres. */
static void rx_deliver(Kernel *k)
{
    while ((REG(R_RX_CONTROL) & 1) && !(REG(R_TXRX_CONTROL) & TXRX_DMA_OFF) && REG(R_RX_RING)) {
        if (!g_cur_on) {
            if (!q_pop(&g_rx, &g_cur)) {
                return;
            }
            if (!rx_accept(g_cur.d, g_cur.len)) {
                continue;
            }
            g_cur_on = true;
        }
        uint32_t at = ring_at(false), buf;
        uint8_t *d = ram(k, at, 8);
        uint16_t cap, fl;
        if (!d) {
            return;
        }
        memcpy(&buf, d, 4), memcpy(&cap, d + 4, 2), memcpy(&fl, d + 6, 2);
        if (!(fl & RX_AVAIL)) {
            return; /* sin hueco: espera */
        }
        uint8_t *dst = g_cur.len <= cap + 1 ? ram(k, buf, (uint32_t)g_cur.len) : NULL;
        if (dst) {
            memcpy(dst, g_cur.d, (size_t)g_cur.len);
            ram_wrote(k, buf, (uint32_t)g_cur.len);
            cap = (uint16_t)g_cur.len;
            memcpy(d + 4, &cap, 2);
            if (g_shown_rx < 60) {
                g_shown_rx++;
                show("al juego", g_cur.d, g_cur.len);
            }
        }
        fl = dst ? RX_DONE : RX_DONE | 0x4000u;
        memcpy(d + 6, &fl, 2);
        ram_wrote(k, at, 8);
        g_cur_on = false;
        ring_advance(false);
        __atomic_fetch_or(&REG(R_IRQ_STATUS), IRQ_RX, __ATOMIC_RELAXED);
    }
}

static uint32_t rd32(uint32_t off)
{
    uint32_t v = off < NIC_REGS ? g_reg[off / 4] : 0;
    switch (off) {
    case R_TXRX_CONTROL: return v | TXRX_IDLE;
    case R_ADAPTER_CONTROL: return v | ADAPTER_LINKUP;
    case R_MDIO_ADDR: return v & ~MDIO_INUSE;
    case R_TX_STATUS: case R_RX_STATUS: return 0;
    default: return v;
    }
}

uint32_t net_read(uint32_t off, int size)
{
    uint32_t v = rd32(off & ~3u) >> (8 * (off & 3));
    return size == 1 ? v & 0xFF : size == 2 ? v & 0xFFFF : v;
}

void net_write(Kernel *k, uint32_t off, int size, uint32_t v)
{
    uint32_t w = off & ~3u;
    if (w >= NIC_REGS) {
        return;
    }
    if (size != 4) {
        uint32_t sh = 8 * (off & 3), m = (size == 1 ? 0xFFu : 0xFFFFu) << sh;
        bool w1c = w == R_IRQ_STATUS || w == R_MII_STATUS;
        v = ((w1c ? 0 : g_reg[w / 4]) & ~m) | ((v << sh) & m);
    }
    switch (w) {
    case R_IRQ_STATUS: case R_MII_STATUS: /* 1 borra */
        g_reg[w / 4] &= ~v;
        return;
    case R_MDIO_ADDR: {
        uint32_t phy = (v >> 5) & 31, r = v & 31;
        if (v & MDIO_WRITE) {
            if (phy == 1) {
                g_phy[r] = (uint16_t)REG(R_MDIO_DATA);
            }
        } else {
            REG(R_MDIO_DATA) = phy == 1 ? g_phy[r] : 0xFFFFFFFFu;
        }
        REG(w) = v & ~MDIO_INUSE;
        return;
    }
    case R_TXRX_CONTROL:
        if (!v) {
            REG(R_SETUP5) |= 0x80000000u;
        }
        if (v & TXRX_BIT1) {
            REG(R_IRQ_STATUS) = 0;
        }
        if (v & TXRX_RESET) {
            REG(R_TX_CUR) = REG(R_TX_NEXT) = REG(R_TX_RING);
            REG(R_RX_CUR) = REG(R_RX_NEXT) = REG(R_RX_RING);
            g_txlen = 0;
        }
        REG(w) = v & ~(TXRX_KICK | TXRX_IDLE);
        if (N.on) {
            if (v & TXRX_KICK) {
                tx_kick(k);
            }
            rx_deliver(k);
        }
        return;
    case R_TX_RING:
        REG(R_TX_RING) = REG(R_TX_CUR) = REG(R_TX_NEXT) = v;
        return;
    case R_RX_RING:
        REG(R_RX_RING) = REG(R_RX_CUR) = REG(R_RX_NEXT) = v;
        return;
    default:
        g_reg[w / 4] = v;
        if (w == R_RX_CONTROL && N.on) {
            rx_deliver(k);
        }
        return;
    }
}

void net_tick(Kernel *k)
{
    if (N.on && (g_cur_on || __atomic_load_n(&g_rx.n, __ATOMIC_ACQUIRE))) {
        rx_deliver(k);
    }
}

bool net_irq(void) { return N.on && (REG(R_IRQ_STATUS) & REG(R_IRQ_MASK)); }
bool net_on(void) { return N.on; }

/* ================================================================ sockets */

static void to_game(const uint8_t *f, int len)
{
    q_push(&g_rx, f, len);
    Kernel *k = N.k;
    if (k) {
        __atomic_store_n(&k->irq_kick, 1, __ATOMIC_RELEASE);
    }
}

static int sock_new(int type)
{
    int s = socket(AF_INET, type, 0);
    if (s >= 0) {
        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    }
    return s;
}

static struct sockaddr_in addr_of(uint32_t ip, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    a.sin_port = htons(port);
    return a;
}

/* ---- el enlace local ---- */
static int g_link = -1;
static uint32_t g_dest[4]; /* a quién se manda (difusión) */
static int g_ndest;
static uint32_t g_scan_ms;

static void link_scan(void)
{
    g_scan_ms = now_ms();
    g_ndest = 0;
#ifdef __SWITCH__
    u32 ip = 0, mask = 0, gw, d1, d2;
    if (R_SUCCEEDED(nifmGetCurrentIpConfigInfo(&ip, &mask, &gw, &d1, &d2)) && ip) {
        g_dest[g_ndest++] = ntohl(ip | ~mask);
    }
#else
    const char *e = getenv("XBOXNX_NET_DEST"); /* pruebas */
    g_dest[g_ndest++] = e ? ntohl(inet_addr(e)) : 0x7FFFFFFFu;
#endif
    int st = g_ndest ? 1 : -1;
    if (st != N.state) {
        nlog(st > 0 ? "enlace: Wi-Fi listo" : "enlace: la Switch no está en ninguna red");
        N.state = st;
    }
}

static void link_open(void)
{
    g_link = sock_new(SOCK_DGRAM);
    if (g_link < 0) {
        nlog("no se pudo abrir la red (error %d)", errno);
        return;
    }
    int on = 1;
    setsockopt(g_link, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    setsockopt(g_link, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    struct sockaddr_in a = addr_of(INADDR_ANY, LINK_PORT);
    if (bind(g_link, (struct sockaddr *)&a, sizeof(a)) != 0) {
        nlog("el puerto UDP %d está ocupado (error %d)", LINK_PORT, errno);
    }
    link_scan();
}

/* v0.20.50: si la consola se durmió con el juego abierto, al despertar los sockets
 * ya no sirven (en la Switch, error 32 a cada envío) y hay que abrirlos otra vez.
 * Antes la partida se quedaba sin red hasta volver a abrir el juego. */
static bool sock_muerto(int e)
{
    return e == EPIPE || e == ENOTCONN || e == ENETDOWN || e == ENETRESET || e == EBADF || e == ENOTSOCK;
}

static void link_send(const uint8_t *f, int len)
{
    uint8_t b[4 + FRAME_MAX];
    if (g_link < 0) {
        return;
    }
    memcpy(b, "XBL1", 4);
    memcpy(b + 4, f, (size_t)len);
    for (int i = 0; i < g_ndest; i++) {
        struct sockaddr_in a = addr_of(g_dest[i], LINK_PORT);
        if (sendto(g_link, b, (size_t)len + 4, 0, (struct sockaddr *)&a, sizeof(a)) < 0) {
            static int said;
            static uint32_t otra;
            const int e = errno;
            if (said++ < 5) {
                nlog("enlace: no se pudo mandar (error %d)", e);
            }
            if (sock_muerto(e) && now_ms() - otra > 2000) {
                otra = now_ms();
                nlog("enlace: se abre otra vez");
                close(g_link);
                link_open();
                break; /* los destinos se buscaron de nuevo: el juego repite */
            }
        }
    }
    N.links++;
}

static void link_recv(void)
{
    uint8_t b[4 + FRAME_MAX];
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(g_link, b, sizeof(b), 0);
        if (n <= 0) {
            return;
        }
        if (n < 18 || memcmp(b, "XBL1", 4) || !memcmp(b + 10, N.mac, 6)) {
            continue; /* no es una trama, o es la nuestra de vuelta */
        }
        N.got++;
        N.peer_ms = now_ms();
        unsigned p = 0;
        while (p < N.npeer && memcmp(N.peer[p], b + 10, 6)) {
            p++;
        }
        if (p == N.npeer && N.npeer < 8) {
            memcpy(N.peer[N.npeer++], b + 10, 6);
            nlog("enlace: se oye otra consola (%u en total)", N.npeer);
        }
        to_game(b + 4, (int)n - 4);
    }
}

/* ---- el enrutador ---- */
static const uint8_t g_rmac[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
static uint8_t g_cmac[6];  /* la consola */
static uint32_t g_cip;
static uint16_t g_ipid = 1;

static void send_ip(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *p, int plen)
{
    uint8_t f[14 + 1500];
    uint16_t id = g_ipid++;
    int off = 0;
    do {
        int n = plen - off, more = 0;
        if (n > 1480) {
            n = 1480, more = 1;
        }
        memcpy(f, g_cmac, 6);
        memcpy(f + 6, g_rmac, 6);
        put16(f + 12, 0x0800);
        memset(f + 14, 0, 20);
        f[14] = 0x45;
        put16(f + 16, 20 + (uint32_t)n);
        put16(f + 18, id);
        put16(f + 20, (more ? 0x2000u : 0) | (uint32_t)(off / 8));
        f[22] = 64, f[23] = proto;
        put32(f + 26, src), put32(f + 30, dst);
        put16(f + 24, csum(f + 14, 20, 0));
        memcpy(f + 34, p + off, (size_t)n);
        to_game(f, 34 + n);
        off += n;
    } while (off < plen);
}

#define MAX_UDP 32
static struct {
    int s;
    uint16_t port;
    uint32_t used;
} g_udp[MAX_UDP];

static int udp_for(uint16_t port)
{
    uint32_t t = now_ms();
    int fr = -1;
    for (int i = 0; i < MAX_UDP; i++) {
        if (g_udp[i].s >= 0 && g_udp[i].port == port) {
            g_udp[i].used = t;
            return g_udp[i].s;
        }
        if (g_udp[i].s >= 0 && t - g_udp[i].used > 300000) {
            close(g_udp[i].s);
            g_udp[i].s = -1;
        }
        if (g_udp[i].s < 0 && fr < 0) {
            fr = i;
        }
    }
    int s = fr < 0 ? -1 : sock_new(SOCK_DGRAM);
    if (s < 0) {
        nlog("Internet: no hay más sockets UDP (error %d)", errno);
        return -1;
    }
    /* v0.20.2: solo la puerta de Xbox Live (3074) sale por su mismo puerto; los
     * demás (preguntas al DNS y a la entrada), por uno libre, como hace la
     * prueba del arranque, que sí recibe sus respuestas. */
    struct sockaddr_in a = addr_of(INADDR_ANY, port == 3074 || NET_PRUEBA ? port : 0);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) { /* el mismo puerto; si no, cualquiera */
        a.sin_port = 0;
        if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
            nlog("Internet: puerto %u sin abrir (error %d)", port, errno);
        }
    }
    g_udp[fr].s = s, g_udp[fr].port = port, g_udp[fr].used = t;
    return s;
}

static void udp_cierra(uint16_t port)
{
    for (int i = 0; i < MAX_UDP; i++) {
        if (g_udp[i].s >= 0 && g_udp[i].port == port) {
            close(g_udp[i].s);
            g_udp[i].s = -1;
        }
    }
}

/* Los nombres *.xboxlive.com siempre al DNS de Insignia (el primero): si uno
 * se pierde, el juego pregunta al segundo, que daría los servidores viejos de
 * Microsoft. La respuesta vuelve como si fuera del que se preguntó. */
#define DNS1 0x2E6540AFu
static struct { uint16_t port, id; uint32_t asked, at; } g_redir[16];
static unsigned g_redir_n;

static bool dns_name(const uint8_t *q, int n, char *o, size_t cap)
{
    size_t k = 0;
    int i = 12;
    while (i < n && q[i] && k + 2 < cap) {
        int l = q[i++];
        if (k) {
            o[k++] = '.';
        }
        while (l-- > 0 && i < n && k + 1 < cap) {
            o[k++] = isprint(q[i]) ? (char)tolower(q[i]) : '?';
            i++;
        }
    }
    o[k] = 0;
    return k > 0;
}

/* v0.20.1: hay proveedores de Internet que no dejan preguntar a un DNS propio
 * (visto: 8 preguntas y ninguna respuesta) o que contestan ellos, vacío o con
 * los servidores viejos de Microsoft. Los tres nombres con los que empieza
 * Xbox Live van todos al mismo servidor de Insignia (así lo configura su guía
 * en PiHole y dnsmasq): los contesta el enrutador, sin preguntar fuera. */
#define NLIVE 3
static const char *const k_live[NLIVE] = {"as.xboxlive.com", "tgs.xboxlive.com", "macs.xboxlive.com"};
/* v0.20.2: la dirección que da hoy el DNS de Insignia (la prueba del arranque
 * la pregunta); mientras no conteste, la de su guía */
static uint32_t g_live_ip[NLIVE];

static int dns_known(const char *nm)
{
    for (int i = 0; i < NLIVE; i++) {
        if (!strcmp(nm, k_live[i])) {
            return i;
        }
    }
    return -1;
}

/* La primera dirección (tipo A) de una respuesta del DNS; 0 si no trae */
static uint32_t dns_answer(const uint8_t *r, int n)
{
    if (n < 12) {
        return 0;
    }
    int i = 12, nq = get16(r + 4), na = get16(r + 6);
    for (int k = 0; k < nq + na; k++) {
        while (i < n && r[i] && r[i] < 0xC0) {
            i += r[i] + 1;
        }
        i += i < n && r[i] ? 2 : 1;
        if (k < nq) {
            i += 4;
            continue;
        }
        if (i + 10 > n) {
            return 0;
        }
        int t = get16(r + i), l = get16(r + i + 8);
        i += 10;
        if (t == 1 && l == 4 && i + 4 <= n) {
            return get32(r + i);
        }
        i += l;
    }
    return 0;
}

static bool dns_local(uint16_t port, uint32_t asked, const uint8_t *q, int n, uint32_t ip)
{
    int e = 12; /* solo la pregunta, sin lo que siga */
    while (e < n && q[e]) {
        e += q[e] + 1;
    }
    e += 5;
    uint8_t b[8 + 256];
    if (e > n || e > 256 - 16) {
        return false;
    }
    uint8_t *r = b + 8, *a = r + e;
    memcpy(r, q, (size_t)e);
    put16(r + 2, 0x8180), put16(r + 4, 1), put16(r + 6, 1), put16(r + 8, 0), put16(r + 10, 0);
    put16(a, 0xC00C), put16(a + 2, 1), put16(a + 4, 1), put32(a + 6, 300), put16(a + 10, 4), put32(a + 12, ip);
    put16(b, 53), put16(b + 2, port), put16(b + 4, 8 + (uint32_t)e + 16), put16(b + 6, 0);
    send_ip(asked, g_cip, 17, b, 8 + e + 16);
    return true;
}

static uint32_t dns_from(uint16_t port, const uint8_t *r, int n, uint32_t ip)
{
    for (int i = 0; n >= 2 && i < 16; i++) {
        if (g_redir[i].asked && g_redir[i].port == port && g_redir[i].id == get16(r) && now_ms() - g_redir[i].at < 10000) {
            ip = g_redir[i].asked;
            g_redir[i].asked = 0;
            break;
        }
    }
    return ip;
}

/* TCP: el juego trae su propia pila; el enrutador termina la conexión aquí y
 * pasa los bytes por un socket al mismo servidor (los contenidos de Halo 2). */
#define MAX_TCP 16
#define TCP_BUF 65536u
#define TCP_MSS 1460u
enum { F_FIN = 1, F_SYN = 2, F_RST = 4, F_PSH = 8, F_ACK = 16 };
enum { TC_FREE, TC_CONNECTING, TC_SYNACK, TC_OPEN };
typedef struct {
    int st, s;
    uint32_t cip, rip, c_next, r_una, r_nxt, c_win, mss, len, tx_ms, use_ms;
    uint16_t cport, rport;
    bool eof, fin, cfin;
    uint64_t up, down;
    uint8_t *buf; /* lo del servidor desde r_una */
} Tcp;
static Tcp g_tcp[MAX_TCP];

static void tcp_seg(Tcp *c, uint32_t seq, uint8_t fl, const uint8_t *d, uint32_t n, bool mss)
{
    uint8_t g[24 + TCP_MSS], ph[12];
    uint32_t hl = mss ? 24 : 20, s = 0;
    memset(g, 0, hl);
    put16(g, c->rport), put16(g + 2, c->cport);
    put32(g + 4, seq), put32(g + 8, fl & F_ACK ? c->c_next : 0);
    g[12] = (uint8_t)(hl / 4 << 4), g[13] = fl;
    put16(g + 14, 65535);
    if (mss) {
        g[20] = 2, g[21] = 4, put16(g + 22, TCP_MSS);
    }
    if (n) {
        memcpy(g + hl, d, n);
    }
    put32(ph, c->rip), put32(ph + 4, c->cip), ph[8] = 0, ph[9] = 6, put16(ph + 10, hl + n);
    for (int i = 0; i < 12; i += 2) {
        s += get16(ph + i);
    }
    put16(g + 16, csum(g, (int)(hl + n), s));
    c->tx_ms = now_ms();
    send_ip(c->rip, c->cip, 6, g, (int)(hl + n));
}

static void tcp_free(Tcp *c, const char *why)
{
    nlog("Internet: TCP %s:%u cerrada (%s), %llu bytes subidos y %llu bajados", ipstr(c->rip), c->rport, why,
         (unsigned long long)c->up, (unsigned long long)c->down);
    if (c->s >= 0) {
        close(c->s);
    }
    free(c->buf);
    memset(c, 0, sizeof(*c));
    c->s = -1;
}

static void tcp_refuse(uint32_t src, uint32_t dst, const uint8_t *p, int n)
{
    if (p[13] & F_RST) {
        return;
    }
    Tcp t = {.rip = dst, .cip = src, .rport = get16(p + 2), .cport = get16(p)};
    int pay = n - (p[12] >> 4) * 4;
    if (p[13] & F_ACK) {
        tcp_seg(&t, get32(p + 8), F_RST, NULL, 0, false);
    } else {
        t.c_next = get32(p + 4) + (pay > 0 ? (uint32_t)pay : 0) + !!(p[13] & F_SYN) + !!(p[13] & F_FIN);
        tcp_seg(&t, 0, F_RST | F_ACK, NULL, 0, false);
    }
}

static void tcp_in(uint32_t src, uint32_t dst, const uint8_t *p, int n)
{
    uint16_t sp = get16(p), dp = get16(p + 2);
    uint32_t seq = get32(p + 4), ack = get32(p + 8);
    uint8_t fl = p[13];
    int hl = (p[12] >> 4) * 4;
    if (hl < 20 || hl > n) {
        return;
    }
    int plen = n - hl;
    Tcp *c = NULL, *fr = NULL;
    for (int i = 0; i < MAX_TCP; i++) {
        Tcp *t = &g_tcp[i];
        if (t->st == TC_FREE) {
            fr = fr ? fr : t;
        } else if (t->cport == sp && t->rport == dp && t->rip == dst) {
            c = t;
        }
    }
    if (!c) {
        if (!(fl & F_SYN) || (fl & F_ACK) || !fr || dst == ROUTER_IP || !(fr->buf = malloc(TCP_BUF))) {
            tcp_refuse(src, dst, p, n);
            return;
        }
        c = fr;
        c->s = sock_new(SOCK_STREAM);
        if (c->s < 0) {
            free(c->buf), c->buf = NULL;
            tcp_refuse(src, dst, p, n);
            return;
        }
        struct sockaddr_in a = addr_of(dst, dp);
        int r = connect(c->s, (struct sockaddr *)&a, sizeof(a));
        (void)r; /* en curso */
        c->cip = src, c->rip = dst, c->cport = sp, c->rport = dp;
        c->c_next = seq + 1;
        c->r_una = c->r_nxt = (now_ms() << 10) ^ 0x5A3C0000u;
        c->c_win = get16(p + 14);
        c->mss = 536;
        for (int i = 20; i + 3 < hl && p[i];) {
            if (p[i] == 1) {
                i++;
                continue;
            }
            if (p[i] == 2) {
                c->mss = get16(p + i + 2);
            }
            if (p[i + 1] < 2) {
                break;
            }
            i += p[i + 1];
        }
        c->mss = c->mss > TCP_MSS || !c->mss ? TCP_MSS : c->mss;
        c->st = TC_CONNECTING;
        c->use_ms = now_ms();
        nlog("Internet: TCP a %s:%u", ipstr(dst), dp);
        return;
    }
    c->use_ms = now_ms();
    if (fl & F_RST) {
        tcp_free(c, "el juego la cortó");
        return;
    }
    if (fl & F_SYN) {
        if (c->st == TC_SYNACK) {
            tcp_seg(c, c->r_una, F_SYN | F_ACK, NULL, 0, true);
        }
        return;
    }
    if (c->st == TC_CONNECTING) {
        return;
    }
    c->c_win = get16(p + 14);
    uint32_t adv = ack - c->r_una;
    if ((fl & F_ACK) && adv && adv <= c->r_nxt - c->r_una) { /* lo que ya le llegó */
        c->r_una = ack;
        if (c->st == TC_SYNACK) {
            adv--;
            c->st = TC_OPEN;
        }
        if (adv > c->len) {
            adv = c->len; /* el FIN */
        }
        memmove(c->buf, c->buf + adv, c->len - adv);
        c->len -= adv;
    }
    if (plen > 0 || (fl & F_FIN)) {
        if (seq == c->c_next && c->st == TC_OPEN && !c->cfin) {
            ssize_t s = plen > 0 ? send(c->s, p + hl, (size_t)plen, 0) : 0;
            s = s < 0 ? 0 : s; /* lleno: el juego lo repite */
            c->up += (uint64_t)s;
            c->c_next += (uint32_t)s;
            if ((fl & F_FIN) && s == plen) {
                c->c_next++;
                c->cfin = true;
                shutdown(c->s, SHUT_WR);
            }
        }
        tcp_seg(c, c->r_nxt, F_ACK, NULL, 0, false);
    }
    if (c->cfin && c->fin && c->r_una == c->r_nxt) {
        tcp_free(c, "terminada");
    }
}

/* ev: lo que poll dijo de su socket. */
static void tcp_run(Tcp *c, short ev)
{
    uint32_t t = now_ms();
    if (c->st == TC_CONNECTING) {
        int err = 0;
        socklen_t l = sizeof(err);
        if (ev & (POLLOUT | POLLERR | POLLHUP)) {
            getsockopt(c->s, SOL_SOCKET, SO_ERROR, &err, &l);
            if (!err && !(ev & (POLLERR | POLLHUP))) {
                c->st = TC_SYNACK;
                tcp_seg(c, c->r_nxt++, F_SYN | F_ACK, NULL, 0, true);
                return;
            }
        } else if (t - c->use_ms <= 20000) {
            return;
        }
        tcp_seg(c, 0, F_RST | F_ACK, NULL, 0, false);
        tcp_free(c, "el servidor no contesta");
        return;
    }
    if ((ev & (POLLIN | POLLHUP | POLLERR)) && !c->eof && c->len < TCP_BUF) {
        ssize_t n = recv(c->s, c->buf + c->len, TCP_BUF - c->len, 0);
        if (n > 0) {
            c->len += (uint32_t)n;
            c->down += (uint64_t)n;
            c->use_ms = t;
        } else if (n == 0) {
            c->eof = true;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            tcp_seg(c, c->r_nxt, F_RST | F_ACK, NULL, 0, false);
            tcp_free(c, "error del servidor");
            return;
        }
    }
    if (c->st == TC_SYNACK) {
        if (t - c->tx_ms > 500) {
            tcp_seg(c, c->r_una, F_SYN | F_ACK, NULL, 0, true);
        }
        return;
    }
    if (c->r_nxt != c->r_una && t - c->tx_ms > 400) { /* se perdió: otra vez */
        c->r_nxt = c->r_una;
        c->fin = false;
    }
    uint32_t fly = c->r_nxt - c->r_una;
    fly = fly > c->len ? c->len : fly;
    while (fly < c->len && fly < c->c_win && __atomic_load_n(&g_rx.n, __ATOMIC_RELAXED) < QN / 2) {
        uint32_t n = c->len - fly;
        n = n > c->mss ? c->mss : n;
        n = n > c->c_win - fly ? c->c_win - fly : n;
        tcp_seg(c, c->r_nxt, F_ACK | F_PSH, c->buf + fly, n, false);
        c->r_nxt += n, fly += n;
    }
    if (c->eof && fly == c->len && !c->fin) {
        tcp_seg(c, c->r_nxt++, F_FIN | F_ACK, NULL, 0, false);
        c->fin = true;
    }
    if (c->cfin && c->fin && c->r_una == c->r_nxt) {
        tcp_free(c, "terminada");
    } else if (t - c->use_ms > 300000) {
        tcp_free(c, "5 minutos sin uso");
    }
}

static uint32_t g_seen_host[48];
static unsigned g_nseen;
static void host_note(const char *dir, uint32_t ip, uint16_t port, int n)
{
    uint32_t key = ip ^ ((uint32_t)port << 16) ^ (uint32_t)(dir[0] == 'd');
    for (unsigned i = 0; i < g_nseen; i++) {
        if (g_seen_host[i] == key) {
            return;
        }
    }
    if (g_nseen < 48) {
        g_seen_host[g_nseen++] = key;
        nlog("Internet: UDP %s %s:%u (%d bytes)", dir, ipstr(ip), port, n);
    }
}

static void ip_out(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *p, int n)
{
    g_cip = src;
    if (proto == 1 && dst == ROUTER_IP && n >= 8 && n <= 1480 && p[0] == 8) { /* ping al enrutador */
        uint8_t r[1480];
        memcpy(r, p, (size_t)n);
        r[0] = r[2] = r[3] = 0;
        put16(r + 2, csum(r, n, 0));
        send_ip(ROUTER_IP, src, 1, r, n);
        return;
    }
    uint32_t top = dst >> 24;
    if (!N.live || (proto == 17 && dst == ROUTER_IP) || (!NET_PRUEBA && (top == 10 || top == 127)) || top >= 224) {
        return;
    }
    if (proto == 6 && n >= 20) {
        tcp_in(src, dst, p, n);
        return;
    }
    if (proto != 17 || n < 8) {
        return;
    }
    uint16_t sp = get16(p), dp = get16(p + 2);
    int len = get16(p + 4) - 8;
    if (len < 0 || len > n - 8) {
        len = n - 8;
    }
    if (dp == 53) {
        char nm[128];
        if (dns_name(p + 8, len, nm, sizeof(nm))) {
            static const char tail[] = "xboxlive.com";
            size_t l = strlen(nm), tl = sizeof(tail) - 1;
            nlog("Internet: busca %s", nm);
            int kn = dns_known(nm);
            if (kn >= 0 && dns_local(sp, dst, p + 8, len, g_live_ip[kn] ? g_live_ip[kn] : DNS1)) {
                return;
            }
            if (dst != DNS1 && l >= tl && !strcmp(nm + l - tl, tail)) {
                unsigned i = g_redir_n++ % 16;
                g_redir[i].port = sp, g_redir[i].id = get16(p + 8), g_redir[i].asked = dst, g_redir[i].at = now_ms();
                dst = DNS1;
            }
        }
    } else {
        host_note("a", dst, dp, len);
    }
    int s = udp_for(sp);
    if (s < 0) {
        return;
    }
    struct sockaddr_in a = addr_of(dst, dp);
    if (sendto(s, p + 8, (size_t)len, 0, (struct sockaddr *)&a, sizeof(a)) < 0) {
        static int said;
        const int e = errno;
        if (said++ < 5) {
            nlog("Internet: no se pudo mandar (error %d)", e);
        }
        if (sock_muerto(e)) {
            udp_cierra(sp);
            s = udp_for(sp);
            if (s >= 0 && sendto(s, p + 8, (size_t)len, 0, (struct sockaddr *)&a, sizeof(a)) >= 0 && said < 40) {
                nlog("Internet: el puerto %u se abrió otra vez", sp);
            }
        }
    }
    N.inet_out++;
}

static void udp_recv(int i)
{
    static uint8_t b[8 + 16384];
    for (int j = 0; j < 32; j++) {
        struct sockaddr_in a;
        socklen_t l = sizeof(a);
        ssize_t n = recvfrom(g_udp[i].s, b + 8, sizeof(b) - 8, 0, (struct sockaddr *)&a, &l);
        if (n < 0) {
            static int bad;
            if (errno != EAGAIN && errno != EWOULDBLOCK && bad++ < 5) {
                nlog("Internet: no se pudo recibir en el puerto %u (error %d)", g_udp[i].port, errno);
            }
            return;
        }
        uint32_t ip = ntohl(a.sin_addr.s_addr);
        uint16_t port = ntohs(a.sin_port);
        if (port == 53) {
            static int said;
            if (said++ < 5) {
                nlog("Internet: el DNS contesta");
            }
            ip = ip == DNS1 ? dns_from(g_udp[i].port, b + 8, (int)n, ip) : ip;
        } else {
            host_note("de", ip, port, (int)n);
        }
        if (g_cip) {
            g_udp[i].used = now_ms();
            put16(b, port), put16(b + 2, g_udp[i].port), put16(b + 4, 8 + (uint32_t)n), put16(b + 6, 0);
            send_ip(ip, g_cip, 17, b, 8 + (int)n);
            N.inet_in++;
        }
    }
}

/* Una trama del juego: ¿era para el enrutador? */
static struct {
    uint32_t src, dst, ms;
    int have, total;
    uint16_t id;
    uint8_t proto, got[1024], d[8192];
} g_frag;

static bool router(const uint8_t *f, int len)
{
    if (get16(f + 12) == 0x0806 && len >= 42) {
        if (get16(f + 20) != 1 || get32(f + 38) != ROUTER_IP) {
            return false;
        }
        uint8_t r[42];
        memcpy(g_cmac, f + 6, 6);
        memcpy(r, f + 6, 6);
        memcpy(r + 6, g_rmac, 6);
        memcpy(r + 12, f + 12, 8);
        put16(r + 20, 2);
        memcpy(r + 22, g_rmac, 6);
        put32(r + 28, ROUTER_IP);
        memcpy(r + 32, f + 22, 10);
        to_game(r, 42);
        return true;
    }
    if (memcmp(f, g_rmac, 6) || get16(f + 12) != 0x0800 || len < 34) {
        return false;
    }
    const uint8_t *ip = f + 14;
    int ihl = (ip[0] & 15) * 4, tot = get16(ip + 2), off = get16(ip + 6);
    if (ihl < 20 || tot < ihl || 14 + tot > len) {
        return true;
    }
    uint32_t src = get32(ip + 12), dst = get32(ip + 16);
    memcpy(g_cmac, f + 6, 6);
    if (!(off & 0x3FFF)) {
        ip_out(src, dst, ip[9], ip + ihl, tot - ihl);
        return true;
    }
    int fo = (off & 0x1FFF) * 8, n = tot - ihl;
    uint32_t t = now_ms();
    if (g_frag.id != get16(ip + 4) || g_frag.src != src || g_frag.dst != dst || g_frag.proto != ip[9] || t - g_frag.ms > 5000) {
        memset(&g_frag, 0, sizeof(g_frag));
        g_frag.id = get16(ip + 4), g_frag.src = src, g_frag.dst = dst, g_frag.proto = ip[9], g_frag.ms = t;
    }
    if (fo + n <= (int)sizeof(g_frag.d)) {
        memcpy(g_frag.d + fo, ip + ihl, (size_t)n);
        for (int k = fo / 8; k < (fo + n + 7) / 8; k++) {
            if (!g_frag.got[k]) {
                g_frag.got[k] = 1, g_frag.have += 8;
            }
        }
        if (!(off & 0x2000)) {
            g_frag.total = fo + n;
        }
        if (g_frag.total && g_frag.have >= ((g_frag.total + 7) & ~7)) {
            ip_out(src, dst, g_frag.proto, g_frag.d, g_frag.total);
            memset(&g_frag, 0, sizeof(g_frag));
        }
    }
    return true;
}

/* Al arrancar con Insignia, preguntas propias: al DNS de Insignia, dónde
 * están sus tres servidores (v0.20.2: con eso se contesta al juego), y a uno
 * público, para saber desde red.txt qué deja pasar la conexión. La pública va
 * por un socket igual al de los paquetes del juego (puerto puesto, recvfrom
 * con un búfer grande): si contesta, ese camino recibe bien. */
#define NPROBE (NLIVE + 1)
#define PROBE_TRIES 5
static struct { int s, tries; uint32_t at; } g_probe[NPROBE];

static const char *probe_name(int i) { return i < NLIVE ? k_live[i] : "un DNS público"; }

static void probe_ask(int i)
{
    uint8_t q[64] = {0x58, (uint8_t)(0x40 + i), 1, 0, 0, 1};
    const char *nm = k_live[i < NLIVE ? i : 0];
    int n = 12;
    while (*nm) {
        int l = (int)strcspn(nm, ".");
        q[n++] = (uint8_t)l;
        memcpy(q + n, nm, (size_t)l);
        n += l;
        nm += l + (nm[l] == '.');
    }
    q[n + 2] = q[n + 4] = 1; /* fin del nombre; tipo A, clase IN */
    n += 5;
    struct sockaddr_in a = addr_of(i < NLIVE ? DNS1 : 0x01010101u, 53);
    g_probe[i].at = now_ms();
    g_probe[i].tries++;
    if (sendto(g_probe[i].s, q, (size_t)n, 0, (struct sockaddr *)&a, sizeof(a)) < 0 && g_probe[i].tries == 1) {
        nlog("prueba: no se pudo preguntar por %s (error %d)", probe_name(i), errno);
    }
}

static void probe_start(void)
{
    for (int i = 0; i < NPROBE; i++) {
        g_probe[i].s = sock_new(SOCK_DGRAM);
        g_probe[i].tries = 0;
        if (g_probe[i].s < 0) {
            continue;
        }
        if (i == NLIVE) {
            struct sockaddr_in a = addr_of(INADDR_ANY, 1257);
            if (bind(g_probe[i].s, (struct sockaddr *)&a, sizeof(a)) != 0) {
                nlog("prueba: puerto 1257 sin abrir (error %d)", errno);
            }
        }
        probe_ask(i);
    }
}

static void probe_run(void)
{
    static uint8_t b[16384];
    for (int i = 0; i < NPROBE; i++) {
        if (g_probe[i].s < 0) {
            continue;
        }
        struct sockaddr_in a;
        socklen_t l = sizeof(a);
        ssize_t n = i < NLIVE ? recv(g_probe[i].s, b, 512, 0)
                              : recvfrom(g_probe[i].s, b, sizeof(b), 0, (struct sockaddr *)&a, &l);
        uint32_t ms = now_ms() - g_probe[i].at;
        if (n >= 12) {
            uint32_t ip = dns_answer(b, (int)n);
            if (i < NLIVE) {
                g_live_ip[i] = ip;
            }
            nlog("prueba: %s: contesta en %u ms, %s (código %d)", probe_name(i), ms, ip ? ipstr(ip) : "sin dirección", b[3] & 15);
        } else if (ms < 1500) {
            continue;
        } else if (g_probe[i].tries < PROBE_TRIES) {
            probe_ask(i);
            continue;
        } else {
            nlog("prueba: %s: no contesta", probe_name(i));
        }
        close(g_probe[i].s);
        g_probe[i].s = -1;
    }
}

/* ---- el hilo ---- */
static void net_loop(void)
{
    static Frame f;
#ifdef __SWITCH__
    /* pedir la conexión: sin un pedido, el sistema puede soltar el Wi-Fi */
    NifmRequest rq;
    bool rq_ok = R_SUCCEEDED(nifmCreateRequest(&rq, true));
    if (rq_ok) {
        nifmRequestSubmitAndWait(&rq);
    }
#endif
    link_open();
    for (int i = 0; i < NPROBE; i++) {
        g_probe[i].s = -1;
    }
    memset(g_live_ip, 0, sizeof(g_live_ip));
    if (N.live) {
        probe_start();
    }
    uint32_t busy = now_ms(), logs = busy, sweep = busy;
    while (!N.quit) {
        struct pollfd pf[1 + MAX_UDP + MAX_TCP];
        int idx[1 + MAX_UDP + MAX_TCP], n = 0;
#define ADD(s, e, i) (pf[n].fd = (s), pf[n].events = (short)(e), pf[n].revents = 0, idx[n++] = (i))
        if (g_link >= 0) {
            ADD(g_link, POLLIN, -1);
        }
        for (int i = 0; i < MAX_UDP; i++) {
            if (g_udp[i].s >= 0) {
                ADD(g_udp[i].s, POLLIN, i);
            }
        }
        for (int i = 0; i < MAX_TCP; i++) {
            Tcp *c = &g_tcp[i];
            if (c->st == TC_CONNECTING) {
                ADD(c->s, POLLOUT, MAX_UDP + i);
            } else if (c->st != TC_FREE) {
                ADD(c->s, !c->eof && c->len < TCP_BUF ? POLLIN : 0, MAX_UDP + i);
            }
        }
#undef ADD
        /* 1 ms si hay movimiento; si no, 5 (el hilo comparte núcleo) */
        int ms = now_ms() - busy < 2000 ? 1 : 5;
        if (n) {
            if (poll(pf, (nfds_t)n, ms) < 0) {
                usleep(2000);
            }
        } else {
            usleep((useconds_t)ms * 1000);
        }
        for (int i = 0; i < n; i++) {
            if (pf[i].revents) {
                busy = now_ms();
            }
            if (idx[i] < 0) {
                if (pf[i].revents) {
                    link_recv();
                }
            } else if (idx[i] < MAX_UDP) {
                if (pf[i].revents) {
                    udp_recv(idx[i]);
                }
            } else {
                tcp_run(&g_tcp[idx[i] - MAX_UDP], pf[i].revents);
            }
        }
        /* por si poll no avisa: cada 20 ms se miran igual */
        if (now_ms() - sweep >= 20) {
            sweep = now_ms();
            if (g_link >= 0) {
                link_recv();
            }
            for (int i = 0; i < MAX_UDP; i++) {
                if (g_udp[i].s >= 0) {
                    udp_recv(i);
                }
            }
            probe_run();
        }
        while (q_pop(&g_tx, &f)) {
            busy = now_ms();
            N.sent++;
            if (!router(f.d, f.len)) {
                link_send(f.d, f.len);
            }
        }
        if (now_ms() - logs > 1000) {
            log_flush();
            logs = now_ms();
        }
        if (g_link >= 0 && now_ms() - g_scan_ms > 10000) {
            link_scan();
        }
    }
    for (int i = 0; i < NPROBE; i++) {
        if (g_probe[i].s >= 0) {
            close(g_probe[i].s);
            g_probe[i].s = -1;
        }
    }
#ifdef __SWITCH__
    if (rq_ok) {
        nifmRequestCancel(&rq);
        nifmRequestClose(&rq);
    }
#endif
    for (int i = 0; i < MAX_UDP; i++) {
        if (g_udp[i].s >= 0) {
            close(g_udp[i].s);
            g_udp[i].s = -1;
        }
    }
    for (int i = 0; i < MAX_TCP; i++) {
        if (g_tcp[i].st != TC_FREE) {
            tcp_free(&g_tcp[i], "fin del juego");
        }
    }
    if (g_link >= 0) {
        close(g_link);
        g_link = -1;
    }
}

#ifdef __SWITCH__
static Thread g_thr;
static bool g_sock_ok, g_nifm_ok;
static void net_entry(void *a) { (void)a; net_loop(); }
bool net_sockets(void)
{
    if (!g_sock_ok) {
        g_sock_ok = R_SUCCEEDED(socketInitializeDefault());
    }
    if (!g_nifm_ok) {
        g_nifm_ok = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));
    }
    return g_sock_ok;
}
static bool thread_start(void)
{
    if (!net_sockets()) {
        nlog("la Switch no dejó usar la red");
        return false;
    }
    return R_SUCCEEDED(threadCreate(&g_thr, net_entry, NULL, NULL, 0x20000, 0x2C, 2)) &&
           (svcSetThreadCoreMask(g_thr.handle, 2, 6), true) && R_SUCCEEDED(threadStart(&g_thr));
}
static void thread_stop(void)
{
    threadWaitForExit(&g_thr);
    threadClose(&g_thr);
}
#else
static pthread_t g_thr;
static void *net_entry(void *a) { net_loop(); return a; }
static bool thread_start(void) { return pthread_create(&g_thr, NULL, net_entry, NULL) == 0; }
static void thread_stop(void) { pthread_join(g_thr, NULL); }
#endif

void net_set_mode(int mode) { N.want = mode < NET_OFF || mode > NET_LIVE ? NET_OFF : mode; }
int net_mode(void) { return N.want; }
void net_set_log(const char *path) { snprintf(N.log, sizeof(N.log), "%s", path); }

void net_detach(void)
{
    N.on = false;
    if (N.thread) {
        N.quit = true;
        thread_stop();
        N.thread = false;
        nlog("fin: %u tramas del juego, %u de otras consolas, Internet %u y %u", N.sent, N.got, N.inet_out, N.inet_in);
        log_flush();
    }
    N.k = NULL;
    q_clear(&g_tx);
    q_clear(&g_rx);
}

void net_attach(Kernel *k)
{
    net_detach();
    nic_reset();
    bool keep = g_log_keep;
    g_log_keep = false;
    N.mode = N.want;
    if (N.mode == NET_OFF) {
        return;
    }
    N.lines = N.sent = N.got = N.links = N.inet_out = N.inet_in = N.npeer = 0;
    N.state = 0;
    N.quit = false;
    g_log_new = !keep;
    g_nseen = 0;
    g_cip = 0;
    for (int i = 0; i < MAX_UDP; i++) {
        g_udp[i].s = -1;
    }
    for (int i = 0; i < MAX_TCP; i++) {
        memset(&g_tcp[i], 0, sizeof(g_tcp[i]));
        g_tcp[i].s = -1;
    }
    bool id = kernel_net_identity(k, N.mode == NET_LIVE, N.mac);
    N.live = N.mode == NET_LIVE && id;
    nlog("red del Xbox: %s", N.mode == NET_LINK ? "System Link" : N.live ? "System Link e Insignia" :
                             "System Link; Insignia no, falta la EEPROM de tu consola");
    if (N.mode == NET_LIVE) {
        nlog("identidad: %s", kernel_live_info());
        const char *h = kernel_live_hint();
        if (h[0]) {
            nlog("en h2nx: %.400s", h);
        }
    }
    N.k = k;
    N.thread = thread_start();
    N.on = N.thread;
    if (!N.on) {
        log_flush();
    }
}

void net_exit(void)
{
    net_detach();
#ifdef __SWITCH__
    if (g_nifm_ok) {
        nifmExit();
        g_nifm_ok = false;
    }
    if (g_sock_ok) {
        socketExit();
        g_sock_ok = false;
    }
#endif
}

void net_status(char *o, size_t n)
{
    if (!N.on) {
        snprintf(o, n, N.want == NET_OFF ? TR("apagada") : TR("arranca con el juego"));
        return;
    }
    char p[64] = "";
    if (N.npeer) {
        snprintf(p, sizeof(p), "%s%u%s", TR(" · consolas cerca: "), N.npeer,
                 now_ms() - N.peer_ms > 15000 ? TR(" (ahora en silencio)") : "");
    }
    snprintf(o, n, "%s%s%s%s", N.state < 0 ? TR("sin Wi-Fi") : N.live ? TR("Insignia lista") : TR("System Link listo"), p,
             N.inet_in ? TR(" · Internet contesta") : N.inet_out ? TR(" · Internet aún no contesta") : "",
             N.mode == NET_LIVE && !N.live ? TR(" · falta la EEPROM") : "");
}
