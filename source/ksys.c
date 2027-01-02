/*
 * XboxNX — kernel de Xbox, etapa 3d: sistema.
 *
 * Rtl (cadenas, memoria, tiempo, códigos de error), la configuración de la
 * consola (EEPROM: idioma, video, región...), cerrojos de lectura/escritura,
 * secciones del XBE que se cargan a pedido, HAL (SMBus, bandeja, apagado),
 * AV (modos de video), red (PHY) y la criptografía Xc (SHA-1, HMAC, RC4, DES,
 * RSA).
 *
 * Semántica según hakuX (native/kernel/rtl.c, ex.c, xc.c y ke.c,
 * GPL-3.0-or-later); implementación propia salvo xc_crypto.c, que es de hakuX.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* memmem */
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <sys/stat.h>
#include <strings.h>
#include <time.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#include "net.h"
#include "idioma.h"
#include "disc.h"
#include "kernel.h"
#include "hw.h"
#include "xc_crypto.h"

#define ST_BUFFER_OVERFLOW 0x80000005u
#define ST_ACCESS_DENIED   0xC0000022u
#define ST_BUFFER_TOO_SMALL 0xC0000023u
#define ST_NAME_NOT_FOUND  0xC0000034u
#define ST_DATA_ERROR      0xC000009Cu

static uint8_t g_buf[1u << 16];

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint8_t rd8(Kernel *k, uint32_t va)
{
    uint8_t *p = vm_host(k->vm, va);
    return p ? *p : 0;
}
static void wr8(Kernel *k, uint32_t va, uint8_t v)
{
    uint8_t *p = vm_host(k->vm, va);
    if (p) {
        *p = v;
    }
}
static uint16_t rd16(Kernel *k, uint32_t va) { return (uint16_t)(rd8(k, va) | (rd8(k, va + 1) << 8)); }
static void wr16(Kernel *k, uint32_t va, uint16_t v)
{
    wr8(k, va, (uint8_t)v);
    wr8(k, va + 1, (uint8_t)(v >> 8));
}

/* ======================================================= Rtl: cadenas */

/* STRING / UNICODE_STRING { Length, MaximumLength, Buffer } */
static uint16_t str_len(Kernel *k, uint32_t s) { return rd16(k, s); }
static uint16_t str_max(Kernel *k, uint32_t s) { return rd16(k, s + 2); }
static uint32_t str_buf(Kernel *k, uint32_t s) { return vm_rd32(k->vm, s + 4); }
static void str_set(Kernel *k, uint32_t s, uint16_t len, uint16_t max, uint32_t buf)
{
    wr16(k, s, len);
    wr16(k, s + 2, max);
    vm_wr32(k->vm, s + 4, buf);
}

/* bloque del pool con su tamaño delante (para liberarlo) */
static uint32_t str_alloc(Kernel *k, uint32_t size)
{
    uint32_t p = kmm_pool_alloc(k, size + 16);
    if (!p) {
        return 0;
    }
    vm_wr32(k->vm, p, size);
    return p + 16;
}

static void str_free(Kernel *k, uint32_t buf)
{
    if (buf) {
        kmm_pool_free(k, buf - 16, vm_rd32(k->vm, buf - 16) + 16);
    }
}

/* RtlInitAnsiString(DestinationString, SourceString) */
static uint64_t RtlInitAnsiString(KCall *c)
{
    uint16_t len = 0;
    if (c->a[1]) {
        while (len < 0xFFFE && rd8(c->k, c->a[1] + len)) {
            len++;
        }
    }
    str_set(c->k, c->a[0], len, c->a[1] ? (uint16_t)(len + 1) : 0, c->a[1]);
    return 0;
}

/* RtlInitUnicodeString(DestinationString, SourceString) */
static uint64_t RtlInitUnicodeString(KCall *c)
{
    uint16_t len = 0;
    if (c->a[1]) {
        while (len < 0xFFFC && rd16(c->k, c->a[1] + len)) {
            len += 2;
        }
    }
    str_set(c->k, c->a[0], len, c->a[1] ? (uint16_t)(len + 2) : 0, c->a[1]);
    return 0;
}

static int str_compare(Kernel *k, uint32_t s1, uint32_t s2, bool nocase)
{
    uint32_t p1 = str_buf(k, s1), p2 = str_buf(k, s2);
    uint16_t n1 = str_len(k, s1), n2 = str_len(k, s2);
    for (uint16_t i = 0; i < n1 && i < n2; i++) {
        int a = rd8(k, p1 + i), b = rd8(k, p2 + i);
        if (nocase) {
            a = toupper(a);
            b = toupper(b);
        }
        if (a != b) {
            return a - b;
        }
    }
    return (int)n1 - (int)n2;
}

/* RtlCompareString(String1, String2, CaseInSensitive) */
static uint64_t RtlCompareString(KCall *c) { return (uint32_t)str_compare(c->k, c->a[0], c->a[1], c->a[2] & 0xFF); }

/* RtlEqualString(String1, String2, CaseInSensitive) */
static uint64_t RtlEqualString(KCall *c)
{
    return str_len(c->k, c->a[0]) == str_len(c->k, c->a[1]) && !str_compare(c->k, c->a[0], c->a[1], c->a[2] & 0xFF);
}

/* RtlCopyString(DestinationString, SourceString) */
static uint64_t RtlCopyString(KCall *c)
{
    Kernel *k = c->k;
    if (!c->a[1]) {
        wr16(k, c->a[0], 0);
        return 0;
    }
    uint16_t n = str_len(k, c->a[1]), max = str_max(k, c->a[0]);
    if (n > max) {
        n = max;
    }
    uint32_t d = str_buf(k, c->a[0]), s = str_buf(k, c->a[1]);
    for (uint16_t i = 0; i < n; i++) {
        wr8(k, d + i, rd8(k, s + i));
    }
    wr16(k, c->a[0], n);
    return 0;
}

static uint16_t upcase16(uint16_t ch)
{
    if ((ch >= 'a' && ch <= 'z') || (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7)) {
        return (uint16_t)(ch - 32);
    }
    if (ch == 0xFF) {
        return 0x178;
    }
    return ch;
}

static uint64_t RtlLowerChar(KCall *c)
{
    uint8_t ch = (uint8_t)c->a[0];
    return ch >= 'A' && ch <= 'Z' ? ch + 32u : ch;
}

static uint64_t RtlUpperChar(KCall *c)
{
    uint8_t ch = (uint8_t)c->a[0];
    return ch >= 'a' && ch <= 'z' ? ch - 32u : ch;
}

static uint64_t RtlUpcaseUnicodeChar(KCall *c) { return upcase16((uint16_t)c->a[0]); }

/* RtlUpcaseUnicodeString(DestinationString, SourceString, AllocateDestinationString) */
static uint64_t RtlUpcaseUnicodeString(KCall *c)
{
    Kernel *k = c->k;
    uint16_t n = str_len(k, c->a[1]) & ~1u;
    uint32_t buf = str_buf(k, c->a[0]);
    uint16_t max = str_max(k, c->a[0]);
    if (c->a[2] & 0xFF) {
        max = n;
        buf = str_alloc(k, max);
        if (!buf) {
            return ST_NO_MEMORY;
        }
    } else if (max < n) {
        return ST_BUFFER_OVERFLOW;
    }
    uint32_t src = str_buf(k, c->a[1]);
    for (uint16_t i = 0; i < n; i += 2) {
        wr16(k, buf + i, upcase16(rd16(k, src + i)));
    }
    str_set(k, c->a[0], n, max, buf);
    return ST_SUCCESS;
}

/* RtlUpcaseUnicodeToMultiByteN(MbString, MbSize, ResultSize, UnicodeString, UnicodeSize) */
static uint64_t RtlUpcaseUnicodeToMultiByteN(KCall *c)
{
    uint32_t n = c->a[4] / 2 < c->a[1] ? c->a[4] / 2 : c->a[1];
    for (uint32_t i = 0; i < n; i++) {
        uint16_t ch = upcase16(rd16(c->k, c->a[3] + 2 * i));
        wr8(c->k, c->a[0] + i, ch < 0x100 ? (uint8_t)ch : '?');
    }
    if (c->a[2]) {
        vm_wr32(c->vm, c->a[2], n);
    }
    return ST_SUCCESS;
}

/* RtlUnicodeToMultiByteN(MbString, MbSize, ResultSize, UnicodeString, UnicodeSize) */
static uint64_t RtlUnicodeToMultiByteN(KCall *c)
{
    uint32_t n = c->a[4] / 2 < c->a[1] ? c->a[4] / 2 : c->a[1];
    for (uint32_t i = 0; i < n; i++) {
        uint16_t ch = rd16(c->k, c->a[3] + 2 * i);
        wr8(c->k, c->a[0] + i, ch < 0x100 ? (uint8_t)ch : '?');
    }
    if (c->a[2]) {
        vm_wr32(c->vm, c->a[2], n);
    }
    return ST_SUCCESS;
}

/* RtlMultiByteToUnicodeN(UnicodeString, UnicodeSize, ResultSize, MbString, MbSize) */
static uint64_t RtlMultiByteToUnicodeN(KCall *c)
{
    uint32_t n = c->a[1] / 2 < c->a[4] ? c->a[1] / 2 : c->a[4];
    for (uint32_t i = 0; i < n; i++) {
        wr16(c->k, c->a[0] + 2 * i, rd8(c->k, c->a[3] + i));
    }
    if (c->a[2]) {
        vm_wr32(c->vm, c->a[2], n * 2);
    }
    return ST_SUCCESS;
}

/* RtlUpperString(DestinationString, SourceString) */
static uint64_t RtlUpperString(KCall *c)
{
    Kernel *k = c->k;
    uint16_t max = str_max(k, c->a[0]);
    uint16_t n = str_len(k, c->a[1]) < max ? str_len(k, c->a[1]) : max;
    uint32_t s = str_buf(k, c->a[1]), d = str_buf(k, c->a[0]);
    for (uint16_t i = 0; i < n; i++) {
        wr8(k, d + i, (uint8_t)toupper(rd8(k, s + i)));
    }
    wr16(k, c->a[0], n);
    return 0;
}

/* RtlAnsiStringToUnicodeString(DestinationString, SourceString, AllocateDestinationString) */
static uint64_t RtlAnsiStringToUnicodeString(KCall *c)
{
    Kernel *k = c->k;
    uint16_t n = str_len(k, c->a[1]);
    uint32_t buf = str_buf(k, c->a[0]);
    uint16_t max = str_max(k, c->a[0]);
    if (c->a[2] & 0xFF) {
        max = (uint16_t)(n * 2 + 2);
        buf = str_alloc(k, max);
        if (!buf) {
            return ST_NO_MEMORY;
        }
    } else if (max < n * 2) {
        return ST_BUFFER_OVERFLOW;
    }
    uint32_t src = str_buf(k, c->a[1]);
    for (uint16_t i = 0; i < n; i++) {
        wr16(k, buf + 2 * i, rd8(k, src + i));
    }
    if (max >= n * 2 + 2) {
        wr16(k, buf + 2 * n, 0);
    }
    str_set(k, c->a[0], (uint16_t)(n * 2), max, buf);
    return ST_SUCCESS;
}

/* RtlUnicodeStringToAnsiString(DestinationString, SourceString, AllocateDestinationString) */
static uint64_t RtlUnicodeStringToAnsiString(KCall *c)
{
    Kernel *k = c->k;
    uint16_t n = str_len(k, c->a[1]) / 2;
    uint32_t buf = str_buf(k, c->a[0]);
    uint16_t max = str_max(k, c->a[0]);
    if (c->a[2] & 0xFF) {
        max = (uint16_t)(n + 1);
        buf = str_alloc(k, max);
        if (!buf) {
            return ST_NO_MEMORY;
        }
    } else if (max < n) {
        return ST_BUFFER_OVERFLOW;
    }
    uint32_t src = str_buf(k, c->a[1]);
    for (uint16_t i = 0; i < n; i++) {
        uint16_t ch = rd16(k, src + 2 * i);
        wr8(k, buf + i, ch < 0x100 ? (uint8_t)ch : '?');
    }
    if (max > n) {
        wr8(k, buf + n, 0);
    }
    str_set(k, c->a[0], n, max, buf);
    return ST_SUCCESS;
}

/* RtlFreeAnsiString / RtlFreeUnicodeString(String) */
static uint64_t RtlFreeString(KCall *c)
{
    str_free(c->k, str_buf(c->k, c->a[0]));
    str_set(c->k, c->a[0], 0, 0, 0);
    return 0;
}

/* RtlCharToInteger(String, Base, Value) */
static uint64_t RtlCharToInteger(KCall *c)
{
    char s[40];
    unsigned i = 0;
    for (; i + 1 < sizeof(s); i++) {
        s[i] = (char)rd8(c->k, c->a[0] + i);
        if (!s[i]) {
            break;
        }
    }
    s[i] = 0;
    vm_wr32(c->vm, c->a[2], (uint32_t)strtoul(s, NULL, (int)c->a[1]));
    return ST_SUCCESS;
}

/* ======================================================= Rtl: memoria */

/* RtlCompareMemory(Source1, Source2, Length) -> bytes iguales */
static uint64_t RtlCompareMemory(KCall *c)
{
    uint32_t n = 0;
    while (n < c->a[2] && rd8(c->k, c->a[0] + n) == rd8(c->k, c->a[1] + n)) {
        n++;
    }
    return n;
}

/* RtlCompareMemoryUlong(Source, Length, Pattern) */
static uint64_t RtlCompareMemoryUlong(KCall *c)
{
    uint32_t n = 0;
    while (n + 4 <= c->a[1] && vm_rd32(c->vm, c->a[0] + n) == c->a[2]) {
        n += 4;
    }
    return n;
}

static void fill(Kernel *k, uint32_t va, uint32_t n, uint8_t v)
{
    memset(g_buf, v, n < sizeof(g_buf) ? n : sizeof(g_buf));
    for (uint32_t done = 0; done < n;) {
        uint32_t chunk = n - done < sizeof(g_buf) ? n - done : (uint32_t)sizeof(g_buf);
        vm_write(k->vm, va + done, g_buf, chunk);
        done += chunk;
    }
}

/* RtlZeroMemory(Destination, Length) */
static uint64_t RtlZeroMemory(KCall *c)
{
    fill(c->k, c->a[0], c->a[1], 0);
    return 0;
}

/* RtlFillMemory(Destination, Length, Fill) */
static uint64_t RtlFillMemory(KCall *c)
{
    fill(c->k, c->a[0], c->a[1], (uint8_t)c->a[2]);
    return 0;
}

/* RtlFillMemoryUlong(Destination, Length, Pattern) */
static uint64_t RtlFillMemoryUlong(KCall *c)
{
    for (uint32_t n = 0; n + 4 <= c->a[1]; n += 4) {
        vm_wr32(c->vm, c->a[0] + n, c->a[2]);
    }
    return 0;
}

/* RtlMoveMemory(Destination, Source, Length): con solapamiento */
static uint64_t RtlMoveMemory(KCall *c)
{
    uint32_t d = c->a[0], s = c->a[1], n = c->a[2];
    if (!n || d == s) {
        return 0;
    }
    bool back = d > s && d < s + n;
    for (uint32_t done = 0; done < n;) {
        uint32_t chunk = n - done < sizeof(g_buf) ? n - done : (uint32_t)sizeof(g_buf);
        uint32_t off = back ? n - done - chunk : done;
        vm_read(c->vm, s + off, g_buf, chunk);
        vm_write(c->vm, d + off, g_buf, chunk);
        done += chunk;
    }
    return 0;
}

/* ======================================================= Rtl: errores y tiempo */

static uint32_t status_to_dos(uint32_t status)
{
    if (status & 0x20000000u) {
        return status;
    }
    if ((status & 0xFFFF0000u) == 0x80070000u) {
        return status & 0xFFFFu;
    }
    if ((status & 0xF0000000u) == 0xD0000000u) {
        status &= 0xCFFFFFFFu;
    }
    static const uint32_t map[][2] = {
        {0x00000000u, 0},    {0x00000102u, 258},  {0x00000103u, 997}, {0x80000005u, 234}, {0x80000006u, 18},
        {0xC0000001u, 31},   {0xC0000002u, 1},    {0xC0000003u, 87},  {0xC0000008u, 6},   {0xC000000Du, 87},
        {0xC000000Fu, 2},    {0xC0000010u, 1},    {0xC0000011u, 38},  {0xC0000013u, 21},  {0xC0000017u, 8},
        {0xC0000018u, 487},  {0xC0000022u, 5},    {0xC0000023u, 122}, {0xC0000024u, 6},   {0xC000002Du, 487},
        {0xC0000033u, 123},  {0xC0000034u, 2},    {0xC0000035u, 183}, {0xC000003Au, 3},   {0xC0000043u, 32},
        {0xC0000047u, 298},  {0xC0000056u, 5},    {0xC000007Fu, 112}, {0xC000009Au, 1450}, {0xC000009Cu, 23},
        {0xC000009Fu, 487},  {0xC00000A0u, 487},  {0xC00000A2u, 19},  {0xC00000BAu, 5},   {0xC0000101u, 145},
        {0xC0000103u, 267},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (map[i][0] == status) {
            return map[i][1];
        }
    }
    return 317; /* ERROR_MR_MID_NOT_FOUND */
}

static uint64_t RtlNtStatusToDosError(KCall *c) { return status_to_dos(c->a[0]); }

uint32_t kernel_status_to_dos(uint32_t status) { return status_to_dos(status); }

static bool leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static const int k_mdays[2][12] = {
    {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31},
    {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31},
};

/* RtlTimeToTimeFields(Time, TimeFields): Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday */
static uint64_t RtlTimeToTimeFields(KCall *c)
{
    uint64_t t = (uint64_t)vm_rd32(c->vm, c->a[0]) | ((uint64_t)vm_rd32(c->vm, c->a[0] + 4) << 32);
    uint64_t ms = t / 10000u, days = ms / 86400000u;
    uint32_t ms_day = (uint32_t)(ms % 86400000u);
    int16_t tf[8];
    tf[7] = (int16_t)((days + 1) % 7); /* 1601-01-01 fue lunes */
    int y = 1601;
    while (days >= (uint64_t)(leap(y) ? 366 : 365)) {
        days -= leap(y) ? 366 : 365;
        y++;
    }
    int m = 0;
    while (days >= (uint64_t)k_mdays[leap(y)][m]) {
        days -= (uint64_t)k_mdays[leap(y)][m];
        m++;
    }
    tf[0] = (int16_t)y;
    tf[1] = (int16_t)(m + 1);
    tf[2] = (int16_t)(days + 1);
    tf[3] = (int16_t)(ms_day / 3600000u);
    tf[4] = (int16_t)(ms_day / 60000u % 60);
    tf[5] = (int16_t)(ms_day / 1000u % 60);
    tf[6] = (int16_t)(ms_day % 1000u);
    vm_write(c->vm, c->a[1], tf, sizeof(tf));
    return 0;
}

/* RtlTimeFieldsToTime(TimeFields, Time) -> BOOLEAN */
static uint64_t RtlTimeFieldsToTime(KCall *c)
{
    int16_t tf[8];
    vm_read(c->vm, c->a[0], tf, sizeof(tf));
    if (tf[0] < 1601 || tf[1] < 1 || tf[1] > 12 || tf[2] < 1 || tf[2] > k_mdays[leap(tf[0])][tf[1] - 1]) {
        return 0;
    }
    uint64_t days = 0;
    for (int y = 1601; y < tf[0]; y++) {
        days += leap(y) ? 366 : 365;
    }
    for (int m = 0; m < tf[1] - 1; m++) {
        days += (uint64_t)k_mdays[leap(tf[0])][m];
    }
    days += (uint64_t)(tf[2] - 1);
    uint64_t ms = days * 86400000ull + (uint64_t)tf[3] * 3600000u + (uint64_t)tf[4] * 60000u +
                  (uint64_t)tf[5] * 1000u + (uint64_t)tf[6];
    uint64_t t = ms * 10000u;
    vm_wr32(c->vm, c->a[1], (uint32_t)t);
    vm_wr32(c->vm, c->a[1] + 4, (uint32_t)(t >> 32));
    return 1;
}

/* ======================================================= configuración (EEPROM) */

/* La EEPROM del Xbox (256 bytes): sección cifrada 0x00-0x2F (región del
 * juego en 0x2C), de fábrica 0x30-0x5F (serie 0x34, MAC 0x40, clave en
 * línea 0x48, región de video 0x58), de usuario 0x60-0xBF (zona horaria
 * 0x64, idioma 0x90, video 0x94, audio 0x98, control parental 0x9C...,
 * región DVD 0xBC). Aquí la sección "cifrada" se guarda en claro. */
#define EEPROM_SIZE 0x100u
#define REG_BINARY 3
#define REG_DWORD 4

typedef struct NvSetting {
    uint16_t index, offset, size;
} NvSetting;

static const NvSetting k_nv[] = {
    {0x00, 0x64, 4},   {0x01, 0x68, 4},    {0x02, 0x6C, 4},    {0x03, 0x78, 4},    {0x04, 0x7C, 4},
    {0x05, 0x88, 4},   {0x06, 0x8C, 4},    {0x07, 0x90, 4},    {0x08, 0x94, 4},    {0x09, 0x98, 4},
    {0x0A, 0x9C, 4},   {0x0B, 0xA0, 4},    {0x0C, 0xA4, 4},    {0x0D, 0xA8, 4},    {0x0E, 0xAC, 4},
    {0x0F, 0xB0, 4},   {0x10, 0xB4, 4},    {0x11, 0xB8, 4},    {0x12, 0xBC, 4},    {0x100, 0x34, 12},
    {0x101, 0x40, 6},  {0x102, 0x48, 16},  {0x103, 0x58, 4},   {0x104, 0x2C, 4},   {0xFF, 0x60, 0x60},
    {0x1FF, 0x30, 0x30}, {0xFFFE, 0x00, 0x30}, {0xFFFF, 0x00, EEPROM_SIZE},
};

static uint8_t g_eeprom[EEPROM_SIZE];
static bool g_eeprom_ready;
static unsigned g_language = 5, g_region; /* v0.18.84: español; la región del juego */
static bool g_wide;                         /* v0.18.84: pantalla ancha */

void kernel_set_console(unsigned language, unsigned region, bool wide)
{
    g_wide = wide;
    if (language >= 1 && language <= 9) {
        g_language = language;
    }
    g_region = (region == 1 || region == 2 || region == 4) ? region : 0;
    g_eeprom_ready = false; /* se vuelve a armar con esto la próxima vez */
}

const char *kernel_language_name(unsigned language)
{
    static const char *const n[] = {"?", "English", "Japonés", "Deutsch", "Français", "Español",
                                    "Italiano", "Coreano", "Chino", "Português"};
    return language <= 9 ? n[language] : "?";
}

const char *kernel_region_name(unsigned region)
{
    return region == 1 ? "Norteamérica (NTSC)" : region == 2 ? "Japón (NTSC-J)" : region == 4 ? "Europa (PAL 60 Hz)"
                                                                                           : "la del juego";
}

static uint32_t eeprom_checksum(const uint8_t *p, unsigned len)
{
    uint32_t high = 0, low = 0;
    for (unsigned i = 0; i + 4 <= len; i += 4) {
        uint32_t v = get32(p + i);
        high += (uint32_t)(((uint64_t)low + v) >> 32);
        low += v;
    }
    return ~(high + low);
}

static void eeprom_seal(void)
{
    put32(g_eeprom + 0x30, eeprom_checksum(g_eeprom + 0x34, 0x2C));
    put32(g_eeprom + 0x60, eeprom_checksum(g_eeprom + 0x64, 0x5C));
}

static void eeprom_path(Kernel *k, char *p, size_t n) { snprintf(p, n, "%s/eeprom.bin", k->hdd_root); }

/* ---- v0.20.0: la EEPROM de la consola del usuario ----
 * sd:/switch/XboxNX/eeprom_consola.bin (al lado de la carpeta hdd): 256 bytes
 * tal como salen de la consola. Solo se lee. En la consola 0x14-0x2F
 * (relleno, clave del disco y región) va cifrado con RC4; la clave es un
 * HMAC-SHA1 cuyo estado inicial depende de la versión de la consola, y 0x00
 * es el HMAC de esos 28 bytes en claro. Los valores son los de xemu
 * (hw/xbox/eeprom_generation.c) y de "The Middle Message" de xbox-linux.
 * Ni la serie, ni las claves, ni la MAC van a ningún registro. */
static int g_eeprom_src; /* 0 sin leer, 1 inventada, 2 la de la consola, -1 la de la consola no vale */
static const char *g_eeprom_ver = "";

static void eeprom_hmac(const uint32_t st[2][5], const uint8_t *d, size_t n, uint8_t out[20])
{
    uint8_t in[20];
    NcSha1 h;
    nc_sha1_init(&h);
    memcpy(h.h, st[0], 20);
    h.len = 64; /* el bloque de la clave, ya hecho */
    nc_sha1_update(&h, d, n);
    nc_sha1_final(&h, in);
    nc_sha1_init(&h);
    memcpy(h.h, st[1], 20);
    h.len = 64;
    nc_sha1_update(&h, in, 20);
    nc_sha1_final(&h, out);
}

static const struct {
    const char *name;
    uint32_t st[2][5];
} k_eeprom_ver[] = {
    {"1.0", {{0x72127625, 0x336472B9, 0xBE609BEA, 0xF55E226B, 0x99958DAC}, {0x76441D41, 0x4DE82659, 0x2E8EF85E, 0xB256FACA, 0xC4FE2DE8}}},
    {"1.1 a 1.4", {{0x39B06E79, 0xC9BD25E8, 0xDBC6B498, 0x40B4389D, 0x86BBD7ED}, {0x9B49BED3, 0x84B430FC, 0x6B8749CD, 0xEBFE5FE5, 0xD96E7393}}},
    {"1.6", {{0x8058763A, 0xF97D4E0E, 0x865A9762, 0x8A3D920D, 0x08995B2C}, {0x01075307, 0xA2F1E037, 0x1186EEEA, 0x88DA9992, 0x168A5609}}},
    {"de desarrollo", {{0x85F9E51A, 0xE04613D2, 0x6D86A50C, 0x77C32E3C, 0x4BD717A4}, {0x5D7A9C6B, 0xE1922BEB, 0xB82CCDBC, 0x3137AB34, 0x486B52B3}}},
};

/* Descifra e (256 bytes) en su lugar: la versión de la consola, o NULL si no
 * es una EEPROM válida (y e queda como estaba). */
const char *kernel_eeprom_decrypt(uint8_t *e)
{
    for (unsigned v = 0; v < sizeof(k_eeprom_ver) / sizeof(k_eeprom_ver[0]); v++) {
        uint8_t key[20], sec[0x1C], chk[20];
        NcRc4 r;
        eeprom_hmac(k_eeprom_ver[v].st, e, 20, key);
        memcpy(sec, e + 0x14, sizeof(sec));
        nc_rc4_key(&r, key, sizeof(key));
        nc_rc4_crypt(&r, sec, sizeof(sec));
        eeprom_hmac(k_eeprom_ver[v].st, sec, sizeof(sec), chk);
        if (memcmp(chk, e, 20) == 0) {
            memcpy(e + 0x14, sec, sizeof(sec));
            return k_eeprom_ver[v].name;
        }
    }
    return NULL;
}

/* Una ruta al lado de la carpeta del disco duro (hdd_root sin su último nombre). */
static void eeprom_beside(Kernel *k, const char *name, char *p, size_t n)
{
    snprintf(p, n, "%s", k->hdd_root);
    char *sl = strrchr(p, '/');
    size_t at = sl ? (size_t)(sl + 1 - p) : 0;
    snprintf(p + at, n - at, "%s", name);
}

/* ---- v0.23.0: la identidad para Xbox Live (Insignia) ----
 * Tres cosas, todas del usuario y solo leídas: la EEPROM de su consola, las
 * claves del juego (288 bytes: LAN 16, firma 16 y 16 alternas, sacadas de su
 * BIOS) y su cuenta (los sectores 8 a 23 del disco). XboxNX las busca con sus
 * nombres en su carpeta y, si no, donde las tiene h2nx (/switch/h2nx: lo que
 * diga su env.txt, o por tamaño y contenido). Nada de esto va a un registro. */
#define TITLE_KEYS 288u
#define ACCT_OFF 0x1000u
#define ACCT_SIZE 0x2000u

static size_t file_all(const char *path, uint8_t *b, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(b, 1, cap, f) : 0;
    if (f) {
        fclose(f);
    }
    return n;
}

static bool has_ci(const char *s, const char *w)
{
    size_t l = strlen(w);
    for (; *s; s++) {
        if (!strncasecmp(s, w, l)) {
            return true;
        }
    }
    return false;
}

enum { LIVE_EEPROM, LIVE_KEYS, LIVE_ACCT };
/* ¿Hay alguna cuenta en estos sectores (8 a 23)? Van en los 12 a 19. */
static bool acct_any(const uint8_t *q)
{
    for (unsigned i = 0x800; i < 0x1800; i++) {
        if (q[i]) {
            return true;
        }
    }
    return false;
}

static size_t live_try(int what, const char *path, uint8_t *b, size_t cap)
{
    size_t pl = strlen(path);
    if (what == LIVE_ACCT) {
        /* v0.23.2: h2nx en Windows los guarda solos (DiskConfig.bin, 8 KB); en
         * la Switch, dentro del disco entero (Partition0.img) */
        bool img = pl > 4 && !strcasecmp(path + pl - 4, ".img");
        FILE *f = cap >= ACCT_SIZE ? fopen(path, "rb") : NULL;
        size_t n = 0;
        memset(b, 0, cap);
        if (f) {
            n = fseek(f, img ? (long)ACCT_OFF : 0, SEEK_SET) == 0 ? fread(b, 1, ACCT_SIZE, f) : 0;
            fclose(f);
        }
        return n >= 0x1000 && acct_any(b) ? ACCT_SIZE : 0;
    }
    size_t n = file_all(path, b, cap);
    if (what == LIVE_EEPROM) {
        uint8_t e[EEPROM_SIZE];
        if (n != EEPROM_SIZE) {
            return 0;
        }
        memcpy(e, b, sizeof(e));
        bool ok = kernel_eeprom_decrypt(e) != NULL;
        memset(e, 0, sizeof(e));
        return ok ? n : 0;
    }
    return n == TITLE_KEYS ? n : 0;
}

static size_t live_walk(int what, const char *dir, int depth, unsigned *left, uint8_t *b, size_t cap)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t got = 0;
    while (d && !got && (e = readdir(d)) && *left) {
        (*left)--;
        char p[512];
        const char *nm = e->d_name;
        size_t l = strlen(nm);
        if (nm[0] == '.' || (size_t)snprintf(p, sizeof(p), "%s/%s", dir, nm) >= sizeof(p)) {
            continue;
        }
        if (what == LIVE_ACCT && !strcasecmp(nm, "Partition0.img")) {
            got = live_try(what, p, b, cap);
        } else if (l > 4 && !strcasecmp(nm + l - 4, ".bin")) {
            if (what == LIVE_EEPROM ? has_ci(nm, "eeprom") : what == LIVE_KEYS ? has_ci(nm, "key") || has_ci(nm, "clave")
                                                                                : has_ci(nm, "diskconfig")) {
                got = live_try(what, p, b, cap);
            }
        } else if (depth > 0 && !strchr(nm, '.')) {
            got = live_walk(what, p, depth - 1, left, b, cap); /* si no es carpeta, opendir falla */
        }
    }
    if (d) {
        closedir(d);
    }
    return got;
}

/* La carpeta de h2nx, al lado de la de XboxNX. */
static bool h2nx_dir(Kernel *k, char *h2, size_t cap)
{
    eeprom_beside(k, "", h2, cap - 8); /* .../switch/XboxNX/ */
    size_t l = strlen(h2);
    while (l && h2[l - 1] == '/') {
        h2[--l] = 0;
    }
    char *sl = strrchr(h2, '/');
    if (sl) {
        strcpy(sl + 1, "h2nx");
    }
    return sl != NULL;
}

/* ---- v0.23.2: los perfiles de h2nx ----
 * Los de Halo 2 van firmados con las mismas claves, así que valen en el disco
 * de Insignia. Se copian una vez (perfiles_h2nx.txt lo recuerda), sin pisar
 * nada; en h2nx solo se lee. */
static bool copy_file(const char *a, const char *b, uint64_t *left)
{
    static uint8_t buf[65536];
    FILE *i = fopen(a, "rb"), *o = i ? fopen(b, "wb") : NULL;
    bool ok = o != NULL;
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof(buf), i)) > 0) {
        ok = n <= *left && fwrite(buf, 1, n, o) == n;
        *left -= ok ? n : 0;
    }
    if (i) {
        ok &= !ferror(i);
        fclose(i);
    }
    if (o) {
        ok &= fclose(o) == 0;
        if (!ok) {
            remove(b);
        }
    }
    return ok;
}

/* Archivos copiados, o -1 si algo falló. */
static int copy_tree(const char *a, const char *b, int depth, uint64_t *left)
{
    DIR *d = opendir(a);
    struct dirent *e;
    int n = 0;
    if (!d) {
        return -1;
    }
    mkdir(b, 0775);
    while (n >= 0 && (e = readdir(d))) {
        char x[512], y[512];
        struct stat s, t;
        if (e->d_name[0] == '.' || (size_t)snprintf(x, sizeof(x), "%s/%s", a, e->d_name) >= sizeof(x) ||
            (size_t)snprintf(y, sizeof(y), "%s/%s", b, e->d_name) >= sizeof(y) || stat(x, &s) != 0) {
            continue;
        }
        if (S_ISDIR(s.st_mode)) {
            int m = depth > 0 ? copy_tree(x, y, depth - 1, left) : 0;
            n = m < 0 ? -1 : n + m;
        } else if (stat(y, &t) != 0) {
            n = copy_file(x, y, left) ? n + 1 : -1;
        }
    }
    closedir(d);
    return n;
}

/* La primera carpeta .../UDATA/<título> bajo dir. */
static bool find_udata(const char *dir, const char *title, int depth, unsigned *left, char *out, size_t cap)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    bool got = false;
    while (d && !got && (e = readdir(d)) && *left) {
        (*left)--;
        char p[512];
        if (strchr(e->d_name, '.') || (size_t)snprintf(p, sizeof(p), "%s/%s", dir, e->d_name) >= sizeof(p)) {
            continue;
        }
        if (!strcasecmp(e->d_name, "UDATA")) {
            DIR *u = opendir(p);
            struct dirent *t;
            while (u && !got && (t = readdir(u))) {
                got = !strcasecmp(t->d_name, title) && (size_t)snprintf(out, cap, "%s/%s", p, t->d_name) < cap;
            }
            if (u) {
                closedir(u);
            }
        } else if (depth > 0) {
            got = find_udata(p, title, depth - 1, left, out, cap);
        }
    }
    if (d) {
        closedir(d);
    }
    return got;
}

static int import_profiles(Kernel *k, uint32_t title)
{
    char h2[300], a[512], b[400], t[16];
    struct stat s;
    unsigned left = 4000;
    uint64_t bytes = 64u << 20;
    snprintf(b, sizeof(b), "%s/perfiles_h2nx.txt", k->hdd_root);
    snprintf(t, sizeof(t), "%08x", (unsigned)title);
    if (title != 0x4D530064u || stat(b, &s) == 0 || !h2nx_dir(k, h2, sizeof(h2)) ||
        !find_udata(h2, t, 3, &left, a, sizeof(a))) {
        return 0;
    }
    static const char *const sub[] = {"", "/Partition1", "/Partition1/UDATA"};
    const char *raiz = k->hdd_partidas[0] ? k->hdd_partidas : k->hdd_root; /* v0.20.53 */
    for (int i = 0; i < 3; i++) {
        snprintf(b, sizeof(b), "%s%s", raiz, sub[i]);
        mkdir(b, 0775);
    }
    /* la carpeta del título puede estar ya, con otras mayúsculas */
    char nm[16];
    snprintf(nm, sizeof(nm), "%s", t);
    DIR *d = opendir(b);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!strcasecmp(e->d_name, t)) {
            snprintf(nm, sizeof(nm), "%.12s", e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    snprintf(b, sizeof(b), "%s/Partition1/UDATA/%s", raiz, nm);
    int n = copy_tree(a, b, 3, &bytes);
    if (n > 0) {
        snprintf(b, sizeof(b), "%s/perfiles_h2nx.txt", k->hdd_root);
        FILE *f = fopen(b, "w");
        if (f) {
            fprintf(f, "Perfiles de Halo 2 copiados de h2nx: %d archivos. Borra este archivo para copiarlos otra vez.\n", n);
            fclose(f);
        }
    }
    return n;
}

/* ---- v0.20.53: juntar las partidas de los dos discos ----
 * Hasta la 0.20.52, con Insignia encendido las partidas iban a hdd_live: las de
 * antes no se veían, y las nuevas dejaban de verse al apagarlo. Ahora hay un
 * solo lugar, el de siempre (hdd). Lo de este juego que esté en hdd_live se pasa
 * ahí con rename (entero o nada, sin copiar). Si la misma partida está en los
 * dos y es distinta, la de Insignia queda en hdd_otras y el jugador elige; se
 * puede cambiar después. Las repetidas quedan en hdd_otras/<título>/repetidas:
 * no se borra ninguna. */
static bool nombre_ci(const char *dir, const char *n, char *out, size_t cap) /* n en dir, sin distinguir mayúsculas */
{
    DIR *d = opendir(dir);
    struct dirent *e;
    bool si = false;
    while (d && !si && (e = readdir(d))) {
        si = !strcasecmp(e->d_name, n) && (size_t)snprintf(out, cap, "%s/%s", dir, e->d_name) < cap;
    }
    if (d) {
        closedir(d);
    }
    if (!si) {
        snprintf(out, cap, "%s/%s", dir, n);
    }
    return si;
}

static void crea_dirs(const char *p) /* todas las de p, que no lleva archivo */
{
    char t[420];
    snprintf(t, sizeof(t), "%s", p);
    for (char *q = t + 1; *q; q++) {
        if (*q == '/' && q[-1] != ':') {
            *q = 0;
            mkdir(t, 0775);
            *q = '/';
        }
    }
    mkdir(t, 0775);
}

/* Lo más nuevo de un archivo o carpeta (0: no se sabe). */
static int64_t arbol_fecha(const char *p, int depth)
{
    struct stat st;
    if (stat(p, &st) != 0) {
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        return (int64_t)st.st_mtime;
    }
    int64_t m = 0;
    DIR *d = opendir(p);
    struct dirent *e;
    while (d && depth > 0 && (e = readdir(d))) {
        char q[420];
        if (e->d_name[0] != '.' && (size_t)snprintf(q, sizeof(q), "%s/%s", p, e->d_name) < sizeof(q)) {
            int64_t t = arbol_fecha(q, depth - 1);
            m = t > m ? t : m;
        }
    }
    if (d) {
        closedir(d);
    }
    return m;
}

static bool archivo_igual(const char *a, const char *b)
{
    static uint8_t x[32768], y[32768];
    FILE *f = fopen(a, "rb"), *g = f ? fopen(b, "rb") : NULL;
    bool ok = g != NULL;
    while (ok) {
        size_t n = fread(x, 1, sizeof(x), f), m = fread(y, 1, sizeof(y), g);
        ok = n == m && !memcmp(x, y, n) && !ferror(f) && !ferror(g);
        if (n < sizeof(x)) {
            break;
        }
    }
    if (f) {
        fclose(f);
    }
    if (g) {
        fclose(g);
    }
    return ok;
}

/* ¿Todo lo de a está en b, igual? Con las dos vueltas, son iguales. */
static bool arbol_dentro(const char *a, const char *b, int depth)
{
    struct stat s, t;
    if (stat(a, &s) != 0 || stat(b, &t) != 0 || S_ISDIR(s.st_mode) != S_ISDIR(t.st_mode)) {
        return false;
    }
    if (!S_ISDIR(s.st_mode)) {
        return s.st_size == t.st_size && archivo_igual(a, b);
    }
    DIR *d = depth > 0 ? opendir(a) : NULL;
    struct dirent *e;
    bool ok = d != NULL;
    while (ok && (e = readdir(d))) {
        char p[420], q[420];
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            ok = (size_t)snprintf(p, sizeof(p), "%s/%s", a, e->d_name) < sizeof(p) && nombre_ci(b, e->d_name, q, sizeof(q)) && arbol_dentro(p, q, depth - 1);
        }
    }
    if (d) {
        closedir(d);
    }
    return ok;
}

/* a dir/nombre, y si ya hay uno, dir/nombre.2, .3... */
static bool aparta(const char *a, const char *dir, const char *nombre)
{
    char p[420];
    struct stat st;
    crea_dirs(dir);
    for (int i = 1; i < 100; i++) {
        snprintf(p, sizeof(p), i > 1 ? "%s/%s.%d" : "%s/%s", dir, nombre, i);
        if (stat(p, &st) != 0) {
            return rename(a, p) == 0;
        }
    }
    return false;
}

/* Los nombres que hay en dir (lo que sigue los mueve: primero la lista). */
#define PART_MAX 256
typedef struct Nombres { int n; char v[PART_MAX][64]; } Nombres;
static void lista_dir(const char *dir, Nombres *l)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    l->n = 0;
    while (d && (e = readdir(d)) && l->n < PART_MAX) {
        if (e->d_name[0] != '.' && e->d_name[0] != '$' && strlen(e->d_name) < sizeof(l->v[0])) {
            snprintf(l->v[l->n++], sizeof(l->v[0]), "%.63s", e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
}

static const char *const k_part_dir[2] = {"UDATA", "TDATA"};

static bool marca(const char *base, uint32_t title, const char *n, int poner) /* poner: 1 sí, 0 quitar, -1 ¿está? */
{
    char p[300];
    struct stat st;
    snprintf(p, sizeof(p), "%s_otras/%08X/%s", base, (unsigned)title, n);
    if (poner < 0) {
        return stat(p, &st) == 0;
    }
    if (!poner) {
        return remove(p) == 0;
    }
    FILE *f = fopen(p, "w");
    return f && fclose(f) == 0;
}

void kernel_partidas_junta(const char *base, const char *live, uint32_t title, Partidas *r)
{
    static Nombres l;
    char t[16], a[300], b[300], u[300], x[420], y[420];
    snprintf(t, sizeof(t), "%08x", (unsigned)title);
    memset(r, 0, sizeof(*r));
    /* un cambio que se quedó a la mitad (se apagó la consola): a su lugar */
    snprintf(u, sizeof(u), "%s_otras/%08X", base, (unsigned)title);
    lista_dir(u, &l);
    for (int j = 0; j < l.n; j++) {
        const char *q = l.v[j];
        if (!strncmp(q, "cambio.", 7) && (q[7] == '0' || q[7] == '1') && q[8] == '.') {
            snprintf(x, sizeof(x), "%s/%s", u, q);
            snprintf(b, sizeof(b), "%s/Partition1/%s", base, k_part_dir[q[7] - '0']);
            nombre_ci(b, t, a, sizeof(a));
            snprintf(b, sizeof(b), "%s_otras/%08X/%s", base, (unsigned)title, k_part_dir[q[7] - '0']);
            if (!nombre_ci(a, q + 9, y, sizeof(y)) || !nombre_ci(b, q + 9, y, sizeof(y))) {
                rename(x, y);
            }
        }
    }
    for (int i = 0; i < 2 && title; i++) {
        snprintf(u, sizeof(u), "%s/Partition1/%s", live, k_part_dir[i]);
        if (!nombre_ci(u, t, a, sizeof(a))) {
            continue;
        }
        lista_dir(a, &l);
        if (!l.n) {
            continue;
        }
        snprintf(u, sizeof(u), "%s/Partition1/%s", base, k_part_dir[i]);
        crea_dirs(u);
        if (!nombre_ci(u, t, b, sizeof(b))) {
            mkdir(b, 0775);
        }
        for (int j = 0; j < l.n; j++) {
            struct stat st;
            snprintf(x, sizeof(x), "%s/%s", a, l.v[j]);
            if (!nombre_ci(b, l.v[j], y, sizeof(y))) {
                r->movidas += rename(x, y) == 0;
                continue;
            }
            bool dir = stat(x, &st) == 0 && S_ISDIR(st.st_mode);
            if ((!i && !dir) || (arbol_dentro(x, y, 4) && arbol_dentro(y, x, 4))) { /* repetida, o el dibujo del juego */
                snprintf(u, sizeof(u), "%s_otras/%08X/repetidas/%s", base, (unsigned)title, k_part_dir[i]);
                aparta(x, u, l.v[j]);
                continue;
            }
            snprintf(u, sizeof(u), "%s_otras/%08X/%s", base, (unsigned)title, k_part_dir[i]);
            char z[420];
            crea_dirs(u);
            if (nombre_ci(u, l.v[j], z, sizeof(z))) { /* ya había otra apartada: esa no se pisa */
                snprintf(u, sizeof(u), "%s_otras/%08X/repetidas/%s", base, (unsigned)title, k_part_dir[i]);
                aparta(z, u, l.v[j]);
            }
            if (rename(x, z) == 0) {
                r->choques++;
                marca(base, title, "con.txt", 0); /* la que se usa: la de siempre */
                if (!i) {
                    marca(base, title, "preguntar.txt", 1);
                }
            }
        }
    }
    int m = r->movidas, c = r->choques;
    if (!kernel_partidas_otra(base, title, r)) {
        r->preguntar = false;
    }
    r->movidas = m;
    r->choques = c;
}

bool kernel_partidas_otra(const char *base, uint32_t title, Partidas *r)
{
    static Nombres l;
    char t[16], o[300], u[300], b[300], x[420], y[420];
    bool hay = false;
    memset(r, 0, sizeof(*r));
    snprintf(t, sizeof(t), "%08x", (unsigned)title);
    snprintf(o, sizeof(o), "%s_otras/%08X/UDATA", base, (unsigned)title);
    lista_dir(o, &l);
    snprintf(u, sizeof(u), "%s/Partition1/UDATA", base);
    nombre_ci(u, t, b, sizeof(b));
    for (int j = 0; j < l.n; j++) {
        snprintf(x, sizeof(x), "%s/%s", o, l.v[j]);
        nombre_ci(b, l.v[j], y, sizeof(y));
        int64_t p = arbol_fecha(x, 4), q = arbol_fecha(y, 4);
        r->de_otra = p > r->de_otra ? p : r->de_otra;
        r->de_ahora = q > r->de_ahora ? q : r->de_ahora;
        hay = true;
    }
    r->con = marca(base, title, "con.txt", -1);
    r->preguntar = hay && marca(base, title, "preguntar.txt", -1);
    return hay;
}

/* La que se usa, a hdd_otras, y la otra a su lugar. */
bool kernel_partidas_cambia(const char *base, uint32_t title)
{
    static Nombres l;
    char t[16], o[300], u[300], b[300], x[420], y[420], z[430];
    bool ok = true;
    snprintf(t, sizeof(t), "%08x", (unsigned)title);
    for (int i = 0; i < 2; i++) {
        snprintf(o, sizeof(o), "%s_otras/%08X/%s", base, (unsigned)title, k_part_dir[i]);
        lista_dir(o, &l);
        snprintf(u, sizeof(u), "%s/Partition1/%s", base, k_part_dir[i]);
        nombre_ci(u, t, b, sizeof(b));
        for (int j = 0; j < l.n; j++) {
            snprintf(x, sizeof(x), "%s/%s", o, l.v[j]);
            snprintf(z, sizeof(z), "%s_otras/%08X/cambio.%d.%s", base, (unsigned)title, i, l.v[j]);
            if (!nombre_ci(b, l.v[j], y, sizeof(y))) { /* el juego la borró: solo vuelve la otra */
                crea_dirs(b);
                ok &= rename(x, y) == 0;
            } else if (rename(y, z) == 0) {
                if (rename(x, y) == 0) {
                    ok &= rename(z, x) == 0;
                } else {
                    ok &= rename(z, y) == 0 && false; /* como estaba */
                }
            } else {
                ok = false;
            }
        }
    }
    if (ok) {
        marca(base, title, "con.txt", !marca(base, title, "con.txt", -1));
    }
    return ok;
}

void kernel_partidas_elegida(const char *base, uint32_t title) { marca(base, title, "preguntar.txt", 0); }

static char g_hint[400], g_vars[200];
static size_t keys_walk(const char *dir, int depth, unsigned *left, uint8_t *b, size_t cap);
static size_t live_search(Kernel *k, int what, uint32_t title, uint8_t *b, size_t cap)
{
    static const char *const var[] = {"RECOMP_XBOX_EEPROM=", "RECOMP_XBOX_TITLE_KEYS=", "RECOMP_DISK_CONFIG="};
    char p[512], h2[300];
    size_t n = 0;
    if (what == LIVE_KEYS && title != 0x4D530064u) { /* las de h2nx son de Halo 2 */
        return 0;
    }
    if (!h2nx_dir(k, h2, sizeof(h2))) {
        return 0;
    }
    size_t l;
    if (what == LIVE_KEYS) {
        g_vars[0] = 0;
    }
    DIR *d = opendir(h2);
    struct dirent *e;
    while (d && !n && (e = readdir(d))) { /* las rutas de su env.txt */
        l = strlen(e->d_name);
        if (l < 4 || strcasecmp(e->d_name + l - 4, ".txt") || !has_ci(e->d_name, "env")) {
            continue;
        }
        snprintf(p, sizeof(p), "%s/%.200s", h2, e->d_name);
        FILE *f = fopen(p, "r");
        char line[400];
        while (f && !n && fgets(line, sizeof(line), f)) {
            char *v = line + strspn(line, " \t");
            if (what == LIVE_KEYS && !strncmp(v, "RECOMP_", 7)) { /* qué opciones usa: el nombre, no el valor */
                size_t o = strlen(g_vars);
                snprintf(g_vars + o, sizeof(g_vars) - o, "%s%.*s", o ? ", " : "", (int)strcspn(v, "= \t\r\n"), v);
            }
            if (strncmp(v, var[what], strlen(var[what]))) {
                continue;
            }
            v += strlen(var[what]);
            v += strspn(v, " \t\"");
            v[strcspn(v, "\r\n\"")] = 0;
            for (char *q = v; *q; q++) {
                *q = *q == '\\' ? '/' : *q;
            }
            n = live_try(what, v, b, cap);
            if (!n) { /* relativa a su carpeta */
                snprintf(p, sizeof(p), "%s/%.200s", h2, v);
                n = live_try(what, p, b, cap);
            }
        }
        if (f) {
            fclose(f);
        }
    }
    if (d) {
        closedir(d);
    }
    unsigned left = 4000;
    n = n ? n : live_walk(what, h2, 3, &left, b, cap);
    if (!n && what == LIVE_KEYS) {
        left = 4000;
        g_hint[0] = 0;
        n = keys_walk(h2, 3, &left, b, cap);
        if (n) {
            g_hint[0] = 0;
        } else if (g_vars[0]) {
            l = strlen(g_hint);
            snprintf(g_hint + l, sizeof(g_hint) - l, " · opciones: %s", g_vars);
        }
    }
    return n;
}

/* Una de las tres: a b (cuántos bytes, 0 no está). title: el juego.
 * v0.23.1: lo que se halla en h2nx se copia a la carpeta de XboxNX, y desde
 * ahí ya no hace falta h2nx. La EEPROM, como eeprom_live.bin y no como
 * eeprom_consola.bin: esa se usa siempre, y cambiaría la firma de las
 * partidas del disco de siempre. */
static size_t live_find(Kernel *k, int what, uint32_t title, uint8_t *b, size_t cap)
{
    char nm[32], p[300], t[308];
    snprintf(nm, sizeof(nm), "claves_%08X.bin", (unsigned)title);
    if (what == LIVE_EEPROM) {
        eeprom_beside(k, "eeprom_consola.bin", p, sizeof(p));
        size_t n = live_try(what, p, b, cap);
        if (n) {
            return n;
        }
    }
    eeprom_beside(k, what == LIVE_EEPROM ? "eeprom_live.bin" : what == LIVE_KEYS ? nm : "cuenta_live.bin", p, sizeof(p));
    size_t n = live_try(what, p, b, cap);
    if (n || !(n = live_search(k, what, title, b, cap))) {
        return n;
    }
    /* entera o nada: a un nombre aparte, y luego el suyo */
    snprintf(t, sizeof(t), "%s.tmp", p);
    FILE *f = fopen(t, "wb");
    if (f) {
        bool ok = fwrite(b, 1, n, f) == n;
        ok &= fclose(f) == 0;
        if (ok) {
            remove(p); /* una que no valía */
            ok = rename(t, p) == 0;
        }
        if (!ok) {
            remove(t);
        }
    }
    return n;
}

/* v0.20.1: las claves con cualquier nombre: un archivo de justo 288 bytes en la
 * carpeta de h2nx (fuera de los datos del juego). Si no aparece, los nombres
 * de los archivos pequeños, para red.txt. */
const char *kernel_live_hint(void) { return g_hint; }

static size_t keys_walk(const char *dir, int depth, unsigned *left, uint8_t *b, size_t cap)
{
    static const char *const skip[] = {"UDATA", "TDATA", "Cache", "CacheMaps", "game", "maps", "TitleData", "UserData"};
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t got = 0;
    while (d && !got && (e = readdir(d)) && *left) {
        (*left)--;
        char p[512];
        struct stat s;
        bool no = e->d_name[0] == '.';
        for (unsigned i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
            no |= !strcasecmp(e->d_name, skip[i]);
        }
        if (no || (size_t)snprintf(p, sizeof(p), "%s/%s", dir, e->d_name) >= sizeof(p) || stat(p, &s) != 0) {
            continue;
        }
        if (S_ISDIR(s.st_mode)) {
            got = depth > 0 ? keys_walk(p, depth - 1, left, b, cap) : 0;
        } else if (s.st_size == (off_t)TITLE_KEYS) {
            got = live_try(LIVE_KEYS, p, b, cap);
        } else if (s.st_size <= 8192) {
            size_t l = strlen(g_hint);
            if (l + strlen(e->d_name) + 24 < sizeof(g_hint)) {
                snprintf(g_hint + l, sizeof(g_hint) - l, "%s%s (%u)", l ? ", " : "", e->d_name, (unsigned)s.st_size);
            }
        }
    }
    if (d) {
        closedir(d);
    }
    return got;
}

static char g_live[200] = "se mira al arrancar un juego";
static bool g_live_on;
const char *kernel_live_info(void) { return TR(g_live); }

/* ¿Hay una EEPROM de consola con la que entrar? */
bool kernel_live_ready(const char *hdd_root)
{
    static Kernel t; /* solo por hdd_root */
    uint8_t e[EEPROM_SIZE + 1];
    snprintf(t.hdd_root, sizeof(t.hdd_root), "%s", hdd_root);
    bool ok = live_find(&t, LIVE_EEPROM, 0, e, sizeof(e)) != 0;
    memset(e, 0, sizeof(e));
    if (!ok) {
        snprintf(g_live, sizeof(g_live), "falta la EEPROM de tu consola");
    }
    return ok;
}

LiveHay kernel_live_hay(const char *hdd_root)
{
    static Kernel t; /* solo por hdd_root */
    LiveHay h = {0};
    char p[300];
    struct stat st;
    uint8_t *b = calloc(1, ACCT_SIZE + 1);
    snprintf(t.hdd_root, sizeof(t.hdd_root), "%s", hdd_root);
    static const struct {
        const char *n;
        int what;
    } q[] = {{"eeprom_consola.bin", LIVE_EEPROM}, {"eeprom_live.bin", LIVE_EEPROM}, {"cuenta_live.bin", LIVE_ACCT}};
    for (unsigned i = 0; b && i < sizeof(q) / sizeof(q[0]); i++) {
        int *r = q[i].what == LIVE_EEPROM ? &h.eeprom : &h.cuenta;
        eeprom_beside(&t, q[i].n, p, sizeof(p));
        if (*r != 1 && stat(p, &st) == 0) {
            *r = live_try(q[i].what, p, b, q[i].what == LIVE_EEPROM ? EEPROM_SIZE + 1 : ACCT_SIZE + 1) ? 1 : -1;
        }
    }
    if (b) {
        memset(b, 0, ACCT_SIZE + 1);
        free(b);
    }
    eeprom_beside(&t, ".", p, sizeof(p));
    DIR *d = opendir(p);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (strlen(e->d_name) == 19 && !strncasecmp(e->d_name, "claves_", 7) && !strcasecmp(e->d_name + 15, ".bin")) {
            eeprom_beside(&t, e->d_name, p, sizeof(p));
            bool ok = stat(p, &st) == 0 && st.st_size == (off_t)TITLE_KEYS;
            h.claves = ok ? 1 : h.claves ? h.claves : -1;
            h.halo2 |= ok && !strncasecmp(e->d_name + 7, "4D530064", 8);
        }
    }
    if (d) {
        closedir(d);
    }
    return h;
}

static bool eeprom_console_load(Kernel *k)
{
    char p[260];
    uint8_t e[EEPROM_SIZE + 1];
    eeprom_beside(k, "eeprom_consola.bin", p, sizeof(p));
    size_t got = file_all(p, e, sizeof(e));
    if (!got && g_live_on) {
        got = live_find(k, LIVE_EEPROM, 0, e, sizeof(e));
    }
    if (!got) {
        return false;
    }
    FILE *f;
    const char *v = got == EEPROM_SIZE ? kernel_eeprom_decrypt(e) : NULL;
    if (!v) {
        g_eeprom_src = -1;
        return false;
    }
    memcpy(g_eeprom, e, EEPROM_SIZE);
    /* lo que el juego guardó otras veces (solo la sección de usuario) */
    eeprom_beside(k, "eeprom_usuario.bin", p, sizeof(p));
    f = fopen(p, "rb");
    if (f) {
        if (fread(e, 1, 0x61, f) == 0x60) {
            memcpy(g_eeprom + 0x60, e, 0x60);
        }
        fclose(f);
    }
    g_eeprom_src = 2;
    g_eeprom_ver = v;
    return true;
}

/* Para la pantalla y resumen.txt: de dónde salió, sin datos de la consola. */
const char *kernel_eeprom_info(void)
{
    static char t[96];
    switch (g_eeprom_src) {
    case 2: snprintf(t, sizeof(t), TR("la de tu consola (versión %s)"), g_eeprom_ver); break;
    case -1: snprintf(t, sizeof(t), "%s", TR("eeprom_consola.bin no es válida: se usa una inventada")); break;
    case 1: snprintf(t, sizeof(t), "%s", TR("inventada")); break;
    default: snprintf(t, sizeof(t), "%s", TR("se lee al arrancar un juego")); break;
    }
    return t;
}

static void eeprom_store(Kernel *k)
{
    char p[260];
    if (g_eeprom_src == 2) {
        /* la de la consola no se escribe ni se copia: solo la sección de usuario */
        eeprom_beside(k, "eeprom_usuario.bin", p, sizeof(p));
        FILE *u = fopen(p, "wb");
        if (u) {
            fwrite(g_eeprom + 0x60, 1, 0x60, u);
            fclose(u);
        }
        return;
    }
    eeprom_path(k, p, sizeof(p));
    FILE *f = fopen(p, "wb");
    if (f) {
        fwrite(g_eeprom, 1, sizeof(g_eeprom), f);
        fclose(f);
    }
}

/* La región del juego según su certificado (cabecera 0x118, GameRegion 0xA0):
 * 1 Norteamérica, 2 Japón, 4 resto del mundo. */
static uint32_t game_region(Kernel *k)
{
    if (!k->xbe_base) {
        return 1;
    }
    uint32_t cert = vm_rd32(k->vm, k->xbe_base + 0x118);
    uint32_t r = cert ? vm_rd32(k->vm, cert + 0xA0) : 1;
    return r & 1 ? 1 : r & 2 ? 2 : r & 4 ? 4 : 1;
}

static const uint8_t k_hd_inventada[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};

static uint8_t *eeprom(Kernel *k)
{
    if (g_eeprom_ready) {
        return g_eeprom;
    }
    char p[260];
    g_eeprom_src = 0;
    bool have = eeprom_console_load(k);
    if (!have) {
        eeprom_path(k, p, sizeof(p));
        FILE *f = fopen(p, "rb");
        have = f && fread(g_eeprom, 1, sizeof(g_eeprom), f) == sizeof(g_eeprom);
        if (f) {
            fclose(f);
        }
        if (g_eeprom_src == 0) {
            g_eeprom_src = 1;
        }
    }
    if (!have) {
        /* una consola nueva: inglés, estéreo, sin control parental, una
         * identidad propia */
        memset(g_eeprom, 0, sizeof(g_eeprom));
        memcpy(g_eeprom + 0x34, "XBOXNX000001", 12);
        static const uint8_t mac[6] = {0x00, 0x50, 0xF2, 0x4E, 0x58, 0x01};
        memcpy(g_eeprom + 0x40, mac, 6);
        memcpy(g_eeprom + 0x1C, k_hd_inventada, 16);
        put32(g_eeprom + 0x90, 1); /* inglés */
    }
    /* la región y el video siguen al juego (NTSC o PAL), salvo que se elija
     * otra en la biblioteca (v0.18.84; Europa con PAL a 60 Hz) */
    uint32_t region = g_region ? g_region : game_region(k);
    bool pal = region == 4;
    put32(g_eeprom + 0x2C, region);
    put32(g_eeprom + 0x58, pal ? 0x00800300u : region == 2 ? 0x00400200u : 0x00400100u);
    put32(g_eeprom + 0xBC, pal ? 2 : region == 2 ? 2 : 1);
    put32(g_eeprom + 0x90, g_language); /* v0.18.84: el idioma elegido (español de serie) */
    {
        /* video (0x94): 0x00010000 pantalla ancha, 0x00400000 PAL a 60 Hz */
        uint32_t vf = get32(g_eeprom + 0x94) & ~(0x00010000u | 0x00100000u | 0x00400000u);
        if (g_wide) {
            vf |= 0x00010000u;
        }
        if (pal) {
            vf |= 0x00400000u;
        }
        put32(g_eeprom + 0x94, vf);
    }
    eeprom_seal();
    eeprom_store(k);
    g_eeprom_ready = true;
    /* XboxHDKey: con ella se firman las partidas guardadas */
    uint32_t hd = kernel_data_va(k, "XboxHDKey");
    if (hd) {
        vm_write(k->vm, hd, g_eeprom + 0x1C, 16);
    }
    return g_eeprom;
}

/* v0.20.52: lo que en la RAM del juego identifica a la consola, para borrarlo de
 * una captura antes de mandarla (enviar.c): pedazos de la EEPROM (clave del disco,
 * número de serie, dirección de red, clave en línea; y como viene, cifrada) y las
 * claves que el kernel le da al juego. */
static struct { uint8_t b[16]; uint8_t n; } g_tapar[48];
static unsigned g_ntapar;
static void tapar(const uint8_t *b, unsigned n)
{
    unsigned distintos = 0;
    for (unsigned i = 1; i < n; i++) {
        distintos += b[i] != b[0];
    }
    if (distintos > 1 && g_ntapar < sizeof(g_tapar) / sizeof(g_tapar[0])) { /* en ceros: no hay */
        memcpy(g_tapar[g_ntapar].b, b, n);
        g_tapar[g_ntapar++].n = (uint8_t)n;
    }
}

void kernel_tapa_anota(Kernel *k)
{
    static const struct { const char *n; unsigned len; } q[] = {{"XboxHDKey", 16}, {"XboxEEPROMKey", 16}, {"XboxLANKey", 16},
                                                                {"XboxSignatureKey", 16}, {"XboxAlternateSignatureKeys", 256}};
    static const uint8_t p[][2] = {{0x1C, 16}, {0x34, 12}, {0x40, 6}, {0x48, 16}};
    uint8_t b[16];
    g_ntapar = 0;
    const uint8_t *e = eeprom(k);
    for (unsigned i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
        tapar(e + p[i][0], p[i][1]);
    }
    char ruta[260];
    uint8_t c[EEPROM_SIZE + 1];
    eeprom_beside(k, "eeprom_consola.bin", ruta, sizeof(ruta));
    if (file_all(ruta, c, sizeof(c)) == EEPROM_SIZE) { /* cifrada */
        for (unsigned i = 0; i < 0x30; i += 16) {
            tapar(c + i, 16);
        }
    }
    for (unsigned i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
        uint32_t va = kernel_data_va(k, q[i].n);
        for (unsigned j = 0; va && j < q[i].len; j += 16) {
            if (vm_read(k->vm, va + j, b, 16)) {
                tapar(b, 16);
            }
        }
    }
    memset(b, 0, sizeof(b));
    memset(c, 0, sizeof(c));
}

void kernel_tapa(uint8_t *p, size_t n)
{
    for (unsigned i = 0; i < g_ntapar; i++) {
        uint8_t *q = p;
        while ((size_t)(p + n - q) >= g_tapar[i].n && (q = memmem(q, (size_t)(p + n - q), g_tapar[i].b, g_tapar[i].n)) != NULL) {
            memset(q, 0, g_tapar[i].n);
            q += g_tapar[i].n;
        }
    }
}

/* La red va a arrancar con este juego (net.c). live: con Insignia. mac: la de
 * la consola. true: la EEPROM es la del usuario, comprobada. */
bool kernel_net_identity(Kernel *k, bool live, uint8_t mac[6])
{
    static const uint8_t def[6] = {0x00, 0x50, 0xF2, 0x4E, 0x58, 0x01};
    g_live_on = live;
    g_eeprom_ready = false;
    uint8_t *e = eeprom(k);
    if (g_eeprom_src != 2 && !memcmp(e + 0x40, def, 6)) {
        /* la inventada traía la misma MAC en todas las Switch: dos no podrían
         * verse. Una propia, y se recuerda (no toca la clave del disco) */
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        uint32_t r = (uint32_t)t.tv_nsec ^ ((uint32_t)t.tv_sec * 2654435761u);
#ifdef __SWITCH__
        r = (uint32_t)randomGet64();
#endif
        e[0x43] = (uint8_t)(r >> 16), e[0x44] = (uint8_t)(r >> 8), e[0x45] = (uint8_t)r;
        eeprom_seal();
        eeprom_store(k);
    }
    memcpy(mac, e + 0x40, 6);
    if (!live) {
        snprintf(g_live, sizeof(g_live), "no se usa en System Link");
        return false;
    }
    uint32_t cert = k->xbe_base ? vm_rd32(k->vm, k->xbe_base + 0x118) : 0;
    uint32_t title = cert ? vm_rd32(k->vm, cert + 8) : 0;
    uint8_t b[TITLE_KEYS + 1];
    bool keys = live_find(k, LIVE_KEYS, title, b, sizeof(b)) == TITLE_KEYS;
    if (keys) { /* la de System Link (b[0..15]) queda en cero, como en h2nx: así se ven entre todas */
        uint32_t s = kernel_data_va(k, "XboxSignatureKey"), a = kernel_data_va(k, "XboxAlternateSignatureKeys");
        if (s && a) {
            vm_write(k->vm, s, b + 16, 16);
            vm_write(k->vm, a, b + 32, 256);
        }
    }
    memset(b, 0, sizeof(b));
    /* la cuenta: a este disco, si todavía no tiene ninguna */
    char p[260];
    bool acct = false;
    uint8_t *raw = calloc(1, ACCT_OFF + ACCT_SIZE), *in = calloc(1, ACCT_SIZE + 1);
    if (raw && in) {
        snprintf(p, sizeof(p), "%s/raw-partition0.bin", k->hdd_root);
        file_all(p, raw, ACCT_OFF + ACCT_SIZE);
        acct = acct_any(raw + ACCT_OFF);
        if (!acct && live_find(k, LIVE_ACCT, 0, in, ACCT_SIZE + 1)) {
            FILE *f = fopen(p, "r+b");
            f = f ? f : fopen(p, "w+b");
            if (f) {
                memcpy(raw + ACCT_OFF, in, ACCT_SIZE);
                acct = fwrite(raw, 1, ACCT_OFF + ACCT_SIZE, f) == ACCT_OFF + ACCT_SIZE;
                acct &= fclose(f) == 0;
            }
        }
    }
    free(raw);
    free(in);
    bool id = g_eeprom_src == 2;
    /* sin claves aquí ni en h2nx, los dos firman con ceros: el perfil vale igual */
    int prof = id ? import_profiles(k, title) : 0;
    snprintf(g_live, sizeof(g_live), TR("EEPROM %s · claves %s · cuenta %s%s · juego versión %X"), id ? TR("bien") : TR("falta"), keys ? TR("bien") : TR("faltan"),
             acct ? TR("bien") : TR("falta"), prof > 0 ? TR(" · perfil copiado") : prof < 0 ? TR(" · perfil sin copiar") : "",
             cert ? (unsigned)vm_rd32(k->vm, cert + 0xAC) : 0u);
    return id;
}

static const NvSetting *nv_find(uint32_t index)
{
    for (unsigned i = 0; i < sizeof(k_nv) / sizeof(k_nv[0]); i++) {
        if (k_nv[i].index == index) {
            return &k_nv[i];
        }
    }
    return NULL;
}

/* ExQueryNonVolatileSetting(ValueIndex, Type, Value, ValueLength, ResultLength) */
static uint64_t ExQueryNonVolatileSetting(KCall *c)
{
    const NvSetting *s = nv_find(c->a[0]);
    if (!s) {
        return ST_NAME_NOT_FOUND;
    }
    if (c->a[1]) {
        vm_wr32(c->vm, c->a[1], s->size == 4 ? REG_DWORD : REG_BINARY);
    }
    if (c->a[4]) {
        vm_wr32(c->vm, c->a[4], s->size);
    }
    if (c->a[3] < s->size) {
        return ST_BUFFER_TOO_SMALL;
    }
    vm_write(c->vm, c->a[2], eeprom(c->k) + s->offset, s->size);
    return ST_SUCCESS;
}

/* ExSaveNonVolatileSetting(ValueIndex, Type, Value, ValueLength): solo la sección de usuario */
static uint64_t ExSaveNonVolatileSetting(KCall *c)
{
    const NvSetting *s = nv_find(c->a[0]);
    if (!s || s->index > 0x103 || (s->index >= 0x100 && s->index != 0x103)) {
        return ST_ACCESS_DENIED;
    }
    uint8_t *e = eeprom(c->k);
    uint32_t n = c->a[3] < s->size ? c->a[3] : s->size;
    memset(e + s->offset, 0, s->size);
    vm_read(c->vm, c->a[2], e + s->offset, n);
    eeprom_seal();
    eeprom_store(c->k);
    return ST_SUCCESS;
}

/* ======================================================= cerrojos de lectura/escritura */

/* ERWLOCK: LockCount 0, WritersWaitingCount 4, ReadersWaitingCount 8,
 * ReadersEntryCount 0xC, WriterEvent (KEVENT) 0x10, ReaderSemaphore 0x20 */
#define RW_LOCK_COUNT    0x00
#define RW_WRITERS_WAIT  0x04
#define RW_READERS_WAIT  0x08
#define RW_READERS_ENTRY 0x0C
#define RW_WRITER_EVENT  0x10
#define RW_READER_SEM    0x20

static void rw_add(Kernel *k, uint32_t va, int32_t d) { vm_wr32(k->vm, va, vm_rd32(k->vm, va) + (uint32_t)d); }

static void header(Kernel *k, uint32_t o, uint8_t type, uint8_t size, int32_t signal)
{
    wr8(k, o, type);
    wr8(k, o + 1, 0);
    wr8(k, o + 2, size);
    wr8(k, o + 3, 0);
    vm_wr32(k->vm, o + 4, (uint32_t)signal);
    vm_wr32(k->vm, o + 8, o + 8);
    vm_wr32(k->vm, o + 12, o + 8);
}

static uint64_t ExInitializeReadWriteLock(KCall *c)
{
    Kernel *k = c->k;
    uint32_t l = c->a[0];
    vm_wr32(k->vm, l + RW_LOCK_COUNT, 0xFFFFFFFFu);
    vm_wr32(k->vm, l + RW_WRITERS_WAIT, 0);
    vm_wr32(k->vm, l + RW_READERS_WAIT, 0);
    vm_wr32(k->vm, l + RW_READERS_ENTRY, 0);
    header(k, l + RW_WRITER_EVENT, 1, 4, 0);
    header(k, l + RW_READER_SEM, 5, 5, 0);
    vm_wr32(k->vm, l + RW_READER_SEM + 0x10, 0x7FFFFFFFu);
    return 0;
}

static uint64_t ExAcquireReadWriteLockExclusive(KCall *c)
{
    Kernel *k = c->k;
    uint32_t l = c->a[0];
    rw_add(k, l + RW_LOCK_COUNT, 1);
    if (vm_rd32(k->vm, l + RW_LOCK_COUNT) != 0) {
        rw_add(k, l + RW_WRITERS_WAIT, 1);
        kps_wait_one(c, l + RW_WRITER_EVENT, "ExAcquireReadWriteLockExclusive");
    }
    return 0;
}

static uint64_t ExAcquireReadWriteLockShared(KCall *c)
{
    Kernel *k = c->k;
    uint32_t l = c->a[0];
    bool held = (int32_t)vm_rd32(k->vm, l + RW_LOCK_COUNT) >= 0;
    bool must_wait = held && (vm_rd32(k->vm, l + RW_READERS_ENTRY) == 0 || vm_rd32(k->vm, l + RW_WRITERS_WAIT) != 0);
    rw_add(k, l + RW_LOCK_COUNT, 1);
    if (must_wait) {
        rw_add(k, l + RW_READERS_WAIT, 1);
        kps_wait_one(c, l + RW_READER_SEM, "ExAcquireReadWriteLockShared");
    } else {
        rw_add(k, l + RW_READERS_ENTRY, 1);
    }
    return 0;
}

static uint64_t ExReleaseReadWriteLock(KCall *c)
{
    Kernel *k = c->k;
    uint32_t l = c->a[0];
    rw_add(k, l + RW_LOCK_COUNT, -1);
    if ((int32_t)vm_rd32(k->vm, l + RW_LOCK_COUNT) == -1) {
        vm_wr32(k->vm, l + RW_READERS_ENTRY, 0);
        return 0;
    }
    if (vm_rd32(k->vm, l + RW_READERS_ENTRY) == 0) {
        uint32_t readers = vm_rd32(k->vm, l + RW_READERS_WAIT);
        if (readers) {
            vm_wr32(k->vm, l + RW_READERS_WAIT, 0);
            vm_wr32(k->vm, l + RW_READERS_ENTRY, readers);
            rw_add(k, l + RW_READER_SEM + 4, (int32_t)readers);
            kps_signaled(c);
            return 0;
        }
    } else {
        rw_add(k, l + RW_READERS_ENTRY, -1);
        if (vm_rd32(k->vm, l + RW_READERS_ENTRY) != 0) {
            return 0;
        }
    }
    /* el siguiente escritor */
    rw_add(k, l + RW_WRITERS_WAIT, -1);
    vm_wr32(k->vm, l + RW_WRITER_EVENT + 4, 1);
    kps_signaled(c);
    return 0;
}

/* ======================================================= secciones del XBE */

/* Cabecera de sección: Flags 0, VirtualAddress 4, VirtualSize 8, FileAddress
 * 0xC, FileSize 0x10, SectionName 0x14, SectionReferenceCount 0x18. */
static uint64_t XeLoadSection(KCall *c)
{
    Kernel *k = c->k;
    uint32_t s = c->a[0];
    uint32_t refs = vm_rd32(k->vm, s + 0x18);
    char name[16] = "";
    uint32_t np = vm_rd32(k->vm, s + 0x14);
    for (unsigned i = 0; np && i + 1 < sizeof(name); i++) {
        name[i] = (char)rd8(k, np + i);
        if (!name[i]) {
            break;
        }
    }
    snprintf(c->note, sizeof(c->note), "%s", name);
    vm_wr32(k->vm, s + 0x18, refs + 1);
    if (refs) {
        return ST_SUCCESS;
    }
    uint32_t va = vm_rd32(k->vm, s + 0x04), vsize = vm_rd32(k->vm, s + 0x08);
    uint32_t raw = vm_rd32(k->vm, s + 0x0C), rsize = vm_rd32(k->vm, s + 0x10);
    if (!vm_alloc_at(k->vm, va & ~(VM_PAGE - 1), (va & (VM_PAGE - 1)) + vsize)) {
        vm_wr32(k->vm, s + 0x18, 0);
        return ST_NO_MEMORY;
    }
    fill(k, va, vsize, 0);
    uint32_t n = rsize < vsize ? rsize : vsize;
    const XDisc *src = k->xbe_src ? k->xbe_src : k->disc;
    if (!src) {
        return ST_DATA_ERROR;
    }
    XDiscFile xf = {k->xbe_sector, k->xbe_size, 0};
    for (uint32_t done = 0; done < n;) {
        uint32_t chunk = n - done < sizeof(g_buf) ? n - done : (uint32_t)sizeof(g_buf);
        if (!xdisc_read(src, &xf, raw + done, g_buf, chunk) || !vm_write(k->vm, va + done, g_buf, chunk)) {
            return ST_DATA_ERROR;
        }
        done += chunk;
    }
    if (k->seccion_lista) {
        k->seccion_lista(k, va, vsize); /* v0.20.43 */
    }
    return ST_SUCCESS;
}

/* XeUnloadSection(Section): la memoria se queda (otra sección puede compartir páginas) */
static uint64_t XeUnloadSection(KCall *c)
{
    uint32_t refs = vm_rd32(c->vm, c->a[0] + 0x18);
    if (!refs) {
        return ST_INVALID_PARAMETER;
    }
    vm_wr32(c->vm, c->a[0] + 0x18, refs - 1);
    return ST_SUCCESS;
}

/* ======================================================= depuración */

/* DbgPrint(Format, ...): el texto va al registro */
static uint64_t DbgPrint(KCall *c)
{
    char s[64];
    unsigned i = 0;
    for (; i + 1 < sizeof(s); i++) {
        s[i] = (char)rd8(c->k, c->a[0] + i);
        if (!s[i] || s[i] == '\n') {
            break;
        }
    }
    s[i] = 0;
    snprintf(c->note, sizeof(c->note), "%s", s);
    return 0;
}

static uint64_t Nothing(KCall *c)
{
    (void)c;
    return 0;
}

/* ======================================================= HAL, AV, red */

#define AV_QUERY_AV_CAPABILITIES 6u

/* AvGetSavedDataAddress() */
static uint64_t AvGetSavedDataAddress(KCall *c) { return c->k->av_saved; }

/* AvSetSavedDataAddress(Address) */
static uint64_t AvSetSavedDataAddress(KCall *c)
{
    c->k->av_saved = c->a[0];
    return 0;
}

/* AvSendTVEncoderOption(RegisterBase, Option, Param, Result): el cable es de
 * componentes (HDTV) y los modos del video de la EEPROM */
static uint64_t AvSendTVEncoderOption(KCall *c)
{
    uint32_t r = 0;
    if (c->a[1] == AV_QUERY_AV_CAPABILITIES) {
        const uint8_t *e = eeprom(c->k);
        r = 4 | (get32(e + 0x58) & (0x00000F00u | 0x00C00000u)) | (get32(e + 0x94) & ~(0x00000F00u | 0xFFu));
    }
    if (c->a[3]) {
        vm_wr32(c->vm, c->a[3], r);
    }
    return 0;
}

/* AvSetDisplayMode(RegisterBase, Step, Mode, Format, Pitch, FrameBuffer): etapa 4 */
static uint64_t AvSetDisplayMode(KCall *c)
{
    char b[64];
    snprintf(b, sizeof(b), "modo %08X, pitch %u, fb %08X", (unsigned)c->a[2], (unsigned)c->a[4], (unsigned)c->a[5]);
    snprintf(c->note, sizeof(c->note), "%s", b);
    hw_set_display(c->k, c->a[3], c->a[4], c->a[5]);
    return 0;
}

/* HalReadWritePCISpace(BusNumber, SlotNumber, RegisterNumber, Buffer, Length, WritePCISpace) */
static uint64_t HalReadWritePCISpace(KCall *c)
{
    if (!(c->a[5] & 0xFF)) {
        fill(c->k, c->a[3], c->a[4], 0);
    }
    return 0;
}

/* HalReadSMBusValue(Address, Command, ReadWord, DataValue): el SMC (versión,
 * bandeja cerrada con disco, cable de componentes) */
static uint64_t HalReadSMBusValue(KCall *c)
{
    static const char version[3] = {'P', '0', '1'};
    static unsigned vi;
    uint32_t v = 0;
    if ((c->a[0] & 0xFE) == 0x20) {
        switch (c->a[1]) {
        case 0x01: v = (uint8_t)version[vi++ % 3]; break;
        case 0x03: v = c->k->disc ? 0x60 : 0x40; break;
        case 0x04: v = 0x01; break;
        default: break;
        }
    }
    if (c->a[3]) {
        vm_wr32(c->vm, c->a[3], v);
    }
    return ST_SUCCESS;
}

/* HalReadSMCTrayState(TrayState, TrayStateChangeCount) */
static uint64_t HalReadSMCTrayState(KCall *c)
{
    vm_wr32(c->vm, c->a[0], c->k->disc ? 0x60 : 0x40);
    if (c->a[1]) {
        vm_wr32(c->vm, c->a[1], 0);
    }
    return ST_SUCCESS;
}

static uint64_t FscGetCacheSize(KCall *c)
{
    (void)c;
    return 16;
}

/* PhyGetLinkState(Update): v0.23.0: con la red encendida, enlace a 100 Mb y full dúplex */
static uint64_t PhyGetLinkState(KCall *c)
{
    (void)c;
    return net_on() ? 0x0B : 0;
}

static uint64_t Success(KCall *c)
{
    (void)c;
    return ST_SUCCESS;
}

/* ======================================================= criptografía Xc */

/* Los contextos viven en la memoria del juego: se copian, se usan y vuelven. */
static bool ctx_in(Kernel *k, uint32_t va, void *ctx, size_t n) { return vm_read(k->vm, va, ctx, n); }
static void ctx_out(Kernel *k, uint32_t va, const void *ctx, size_t n) { vm_write(k->vm, va, ctx, n); }

/* Lee [va, va+n) en un búfer del host (malloc); NULL si no se puede. */
static uint8_t *guest_copy(Kernel *k, uint32_t va, uint32_t n)
{
    uint8_t *p = malloc(n ? n : 1);
    if (p && n && !vm_read(k->vm, va, p, n)) {
        free(p);
        return NULL;
    }
    return p;
}

/* ---- v0.20.53: una partida vale con Insignia encendido o apagado ----
 * Los juegos firman sus partidas (XCalculateSignature, dentro del juego) con un
 * HMAC-SHA1 de la clave de firma del kernel y, muchos, otro con la del disco de
 * la consola (XboxHDKey). Con Insignia esas claves son las de la consola del
 * jugador; sin él, las inventadas: una partida hecha de un modo salía dañada en
 * el otro. Aquí, a la vez que la firma con las claves de ahora, se calcula con
 * las otras; si es esa la que está escrita en la partida que se acaba de leer,
 * es la que se le da al juego. Lo que se guarda se firma con las de ahora. */
#define FIRMAS 3
#define FIRMA_LEIDO (1u << 20)
typedef struct FirmaId { uint8_t hd[16], sig[16], alt[16][16]; } FirmaId;
static struct {
    unsigned n;                       /* cuántas otras */
    FirmaId yo, otra[FIRMAS];
    struct { uint32_t ctx, uso; NcSha1 s[FIRMAS]; } sha[8];
    struct { uint8_t d[20], o[FIRMAS][20]; } par[32];
    unsigned npar;
    uint32_t reloj;
    uint8_t *leido;                   /* lo último que se leyó de las partidas */
    uint32_t en, lleno;
    /* v0.20.58: calcularlas todas siempre costaba: Halo 2 firma varios MB por cuadro al
     * guardar un punto de control, y cada cuadro pasaba de 65 a 260 ms. Hacen falta al
     * comprobar lo que se acaba de leer: solo hasta FIRMA_NS después de una lectura. */
    uint8_t *hay;                     /* un bit por cada 4 bytes seguidos de leido (por su hash) */
    bool nuevo;
    uint64_t hasta;
} g_firma;
#define FIRMA_NS 60000000000ull
#define FIRMA_BITS 23
static uint32_t firma_h(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v * 2654435761u >> (32 - FIRMA_BITS);
}
static bool firma_vale(const Kernel *k)
{
    if (__atomic_exchange_n(&g_firma.nuevo, false, __ATOMIC_ACQ_REL)) {
        g_firma.hasta = k->now_ns + FIRMA_NS;
    }
    return g_firma.n && k->now_ns < g_firma.hasta;
}

bool kernel_firma_on(void) { return g_firma.n != 0; }

void kernel_firma_leyo(const uint8_t *p, size_t n)
{
    if (!g_firma.n || !n || n > FIRMA_LEIDO / 4) {
        return;
    }
    if (!g_firma.leido && !(g_firma.leido = malloc(FIRMA_LEIDO))) {
        return;
    }
    if (!g_firma.hay && !(g_firma.hay = calloc(1, 1u << (FIRMA_BITS - 3)))) {
        return;
    }
    if (g_firma.en + n > FIRMA_LEIDO) {
        g_firma.en = 0;
    }
    memcpy(g_firma.leido + g_firma.en, p, n);
    for (uint32_t i = g_firma.en > 3 ? g_firma.en - 3 : 0; i + 4 <= g_firma.en + n; i++) {
        const uint32_t h = firma_h(g_firma.leido + i);
        g_firma.hay[h >> 3] |= (uint8_t)(1u << (h & 7));
    }
    g_firma.en += (uint32_t)n;
    __atomic_store_n(&g_firma.nuevo, true, __ATOMIC_RELEASE);
    g_firma.lleno = g_firma.lleno > g_firma.en ? g_firma.lleno : g_firma.en;
}

static bool firma_leida(const uint8_t d[20])
{
    if (g_firma.lleno < 20) {
        return false;
    }
    for (int i = 0; i < 20; i += 4) { /* sin recorrer 1 MB cada vez */
        const uint32_t h = firma_h(d + i);
        if (!(g_firma.hay[h >> 3] >> (h & 7) & 1)) {
            return false;
        }
    }
    return memmem(g_firma.leido, g_firma.lleno, d, 20) != NULL;
}

/* La clave que toma el lugar de c en la identidad v (NULL: no es de firmar). */
static const uint8_t *firma_clave(const uint8_t *c, unsigned v)
{
    const FirmaId *y = &g_firma.yo, *o = &g_firma.otra[v];
    if (!memcmp(c, y->hd, 16) || !memcmp(c, y->sig, 16)) {
        return !memcmp(c, y->hd, 16) ? o->hd : o->sig;
    }
    for (unsigned i = 0; i < 16; i++) {
        if (!memcmp(c, y->alt[i], 16)) {
            return o->alt[i];
        }
    }
    return NULL;
}

/* Un resumen hecho antes con las claves de ahora, en la identidad v. */
static const uint8_t *firma_dato(const uint8_t *d, size_t n, unsigned v)
{
    for (unsigned i = 0; n == 20 && i < 32 && i < g_firma.npar; i++) {
        if (!memcmp(d, g_firma.par[i].d, 20)) {
            return g_firma.par[i].o[v];
        }
    }
    return d;
}

/* d: el de las claves de ahora; o: los de las otras. Queda en d el que vale. */
static void firma_elige(uint8_t d[20], uint8_t o[FIRMAS][20])
{
    unsigned i = g_firma.npar++ % 32;
    memcpy(g_firma.par[i].d, d, 20);
    memcpy(g_firma.par[i].o, o, sizeof(g_firma.par[i].o));
    for (unsigned v = 0; v < g_firma.n; v++) {
        if (memcmp(d, o[v], 20) && firma_leida(o[v]) && !firma_leida(d)) {
            memcpy(d, o[v], 20);
            return;
        }
    }
}

static int firma_ctx(uint32_t ctx)
{
    for (int i = 0; i < 8; i++) {
        if (g_firma.sha[i].ctx == ctx) {
            return i;
        }
    }
    return -1;
}

static void firma_init(uint32_t ctx)
{
    int i = g_firma.n ? firma_ctx(ctx) : -1;
    if (i >= 0) {
        g_firma.sha[i].ctx = g_firma.sha[i].uso = 0;
    }
}

/* primero: el resumen estaba vacío. Un HMAC empieza por la clave con 0x36 o 0x5C. */
static void firma_update(uint32_t ctx, bool primero, bool vale, const uint8_t *d, size_t n)
{
    if (!g_firma.n || !ctx) {
        return;
    }
    int i = firma_ctx(ctx);
    if (primero && vale && n >= 64 && (d[63] == 0x36 || d[63] == 0x5C) && !memcmp(d + 16, d + 17, 47)) {
        uint8_t c[16], b[64];
        for (int j = 0; j < 16; j++) {
            c[j] = d[j] ^ d[63];
        }
        if (firma_clave(c, 0)) {
            for (int j = i = 0; j < 8; j++) {
                i = g_firma.sha[j].uso < g_firma.sha[i].uso ? j : i;
            }
            g_firma.sha[i].ctx = ctx;
            g_firma.sha[i].uso = ++g_firma.reloj;
            for (unsigned v = 0; v < g_firma.n; v++) {
                const uint8_t *q = firma_clave(c, v);
                memset(b, d[63], sizeof(b));
                for (int j = 0; j < 16; j++) {
                    b[j] = q[j] ^ d[63];
                }
                nc_sha1_init(&g_firma.sha[i].s[v]);
                nc_sha1_update(&g_firma.sha[i].s[v], b, 64);
                nc_sha1_update(&g_firma.sha[i].s[v], firma_dato(d + 64, n - 64, v), n - 64);
            }
            return;
        }
    }
    for (unsigned v = 0; i >= 0 && v < g_firma.n; v++) {
        nc_sha1_update(&g_firma.sha[i].s[v], firma_dato(d, n, v), n);
    }
}

static void firma_final(uint32_t ctx, uint8_t d[20])
{
    int i = g_firma.n && ctx ? firma_ctx(ctx) : -1;
    if (i >= 0) {
        uint8_t o[FIRMAS][20] = {{0}};
        for (unsigned v = 0; v < g_firma.n; v++) {
            nc_sha1_final(&g_firma.sha[i].s[v], o[v]);
        }
        g_firma.sha[i].ctx = g_firma.sha[i].uso = 0;
        firma_elige(d, o);
    }
}

static void firma_hmac(const uint8_t *key, size_t kl, const uint8_t *a, size_t al, const uint8_t *b, size_t bl, uint8_t d[20])
{
    if (g_firma.n && kl == 16 && firma_clave(key, 0)) {
        uint8_t o[FIRMAS][20] = {{0}};
        for (unsigned v = 0; v < g_firma.n; v++) {
            nc_hmac_sha1(firma_clave(key, v), 16, firma_dato(a, al, v), al, firma_dato(b, bl, v), bl, o[v]);
        }
        firma_elige(d, o);
    }
}

void kernel_firma_prepara(Kernel *k)
{
    free(g_firma.leido);
    free(g_firma.hay);
    memset(&g_firma, 0, sizeof(g_firma));
    uint32_t hd = kernel_data_va(k, "XboxHDKey"), sg = kernel_data_va(k, "XboxSignatureKey"), al = kernel_data_va(k, "XboxAlternateSignatureKeys");
    uint32_t cert = k->xbe_base ? vm_rd32(k->vm, k->xbe_base + 0x118) : 0, title = cert ? vm_rd32(k->vm, cert + 8) : 0;
    if (!hd || !sg || !al || !title) {
        return;
    }
    eeprom(k); /* escribe XboxHDKey */
    vm_read(k->vm, hd, g_firma.yo.hd, 16);
    vm_read(k->vm, sg, g_firma.yo.sig, 16);
    vm_read(k->vm, al, g_firma.yo.alt, 256);
    /* las que pudo haber: la inventada, y la de la consola con las claves del juego o sin ellas */
    static FirmaId q[3];
    char p[300];
    uint8_t e[EEPROM_SIZE + 1], b[TITLE_KEYS + 1];
    memset(q, 0, sizeof(q));
    snprintf(p, sizeof(p), "%s/eeprom.bin", k->hdd_partidas[0] ? k->hdd_partidas : k->hdd_root);
    memcpy(q[0].hd, file_all(p, e, sizeof(e)) == EEPROM_SIZE ? e + 0x1C : k_hd_inventada, 16);
    bool real = false;
    for (int i = 0; i < 2 && !real; i++) {
        eeprom_beside(k, i ? "eeprom_live.bin" : "eeprom_consola.bin", p, sizeof(p));
        real = file_all(p, e, sizeof(e)) == EEPROM_SIZE && kernel_eeprom_decrypt(e);
    }
    if (real) {
        memcpy(q[1].hd, e + 0x1C, 16);
        memcpy(q[2].hd, e + 0x1C, 16);
        char nm[32];
        snprintf(nm, sizeof(nm), "claves_%08X.bin", (unsigned)title);
        eeprom_beside(k, nm, p, sizeof(p));
        if (file_all(p, b, sizeof(b)) == TITLE_KEYS) {
            memcpy(q[1].sig, b + 16, 16);
            memcpy(q[1].alt, b + 32, 256);
        }
    }
    for (int i = 0; i < (real ? 3 : 1); i++) {
        bool ya = !memcmp(&q[i], &g_firma.yo, sizeof(q[i]));
        for (unsigned j = 0; j < g_firma.n; j++) {
            ya |= !memcmp(&q[i], &g_firma.otra[j], sizeof(q[i]));
        }
        if (!ya) {
            g_firma.otra[g_firma.n++] = q[i];
        }
    }
    memset(q, 0, sizeof(q));
    memset(e, 0, sizeof(e));
    memset(b, 0, sizeof(b));
}

/* XcSHAInit(pbSHAContext) */
static uint64_t XcSHAInit(KCall *c)
{
    NcSha1 s;
    nc_sha1_init(&s);
    firma_init(c->a[0]);
    ctx_out(c->k, c->a[0], &s, sizeof(s));
    return 0;
}

/* XcSHAUpdate(pbSHAContext, pbInput, dwInputLength) */
static uint64_t XcSHAUpdate(KCall *c)
{
    NcSha1 s;
    ctx_in(c->k, c->a[0], &s, sizeof(s));
    for (uint32_t done = 0; done < c->a[2];) {
        uint32_t chunk = c->a[2] - done < sizeof(g_buf) ? c->a[2] - done : (uint32_t)sizeof(g_buf);
        vm_read(c->vm, c->a[1] + done, g_buf, chunk);
        firma_update(c->a[0], !s.len, !s.len && firma_vale(c->k), g_buf, chunk);
        nc_sha1_update(&s, g_buf, chunk);
        done += chunk;
    }
    ctx_out(c->k, c->a[0], &s, sizeof(s));
    return 0;
}

/* XcSHAFinal(pbSHAContext, pbDigest) */
static uint64_t XcSHAFinal(KCall *c)
{
    NcSha1 s;
    uint8_t d[20];
    ctx_in(c->k, c->a[0], &s, sizeof(s));
    nc_sha1_final(&s, d);
    firma_final(c->a[0], d);
    ctx_out(c->k, c->a[0], &s, sizeof(s));
    vm_write(c->vm, c->a[1], d, sizeof(d));
    return 0;
}

/* XcHMAC(pbKey, dwKeyLength, pbInput, dwInputLength, pbInput2, dwInputLength2, pbDigest) */
static uint64_t XcHMAC(KCall *c)
{
    if (!firma_vale(c->k) && c->a[1] <= 4096) { /* v0.20.58: lo de casi siempre, sin copiarlo (son varios MB por cuadro) */
        uint8_t key[64] = {0}, pad[64], d[20];
        NcSha1 s;
        bool ok = c->a[0] || !c->a[1];
        for (int j = 0; ok && j < 2; j++) { /* todo tiene que estar mapeado: si no, como antes */
            const uint32_t a = c->a[2 + 2 * j], n = c->a[3 + 2 * j];
            for (uint64_t v = a & ~0xFFFu; a && v < (uint64_t)a + n; v += VM_PAGE) {
                ok &= v < 0x100000000ull && vm_phys(c->vm, (uint32_t)v) != VM_NO_PHYS;
            }
        }
        if (ok && c->a[1] <= 64 && vm_read(c->vm, c->a[0], key, c->a[1])) {
            for (int i = 0; i < 64; i++) {
                pad[i] = key[i] ^ 0x36;
            }
            nc_sha1_init(&s);
            nc_sha1_update(&s, pad, 64);
            for (int j = 0; j < 2; j++) {
                uint32_t a = c->a[2 + 2 * j], n = a ? c->a[3 + 2 * j] : 0;
                while (n) {
                    const uint32_t q = VM_PAGE - (a & (VM_PAGE - 1)) < n ? VM_PAGE - (a & (VM_PAGE - 1)) : n;
                    nc_sha1_update(&s, vm_host(c->vm, a), q);
                    a += q, n -= q;
                }
            }
            nc_sha1_final(&s, d);
            for (int i = 0; i < 64; i++) {
                pad[i] = key[i] ^ 0x5C;
            }
            nc_sha1_init(&s);
            nc_sha1_update(&s, pad, 64);
            nc_sha1_update(&s, d, 20);
            nc_sha1_final(&s, d);
            vm_write(c->vm, c->a[6], d, sizeof(d));
            return 0;
        }
    }
    uint8_t *key = guest_copy(c->k, c->a[0], c->a[1]);
    uint8_t *in1 = c->a[2] ? guest_copy(c->k, c->a[2], c->a[3]) : NULL;
    uint8_t *in2 = c->a[4] ? guest_copy(c->k, c->a[4], c->a[5]) : NULL;
    uint8_t d[20];
    if (key) {
        nc_hmac_sha1(key, c->a[1], in1, in1 ? c->a[3] : 0, in2, in2 ? c->a[5] : 0, d);
        firma_hmac(key, c->a[1], in1, in1 ? c->a[3] : 0, in2, in2 ? c->a[5] : 0, d);
        vm_write(c->vm, c->a[6], d, sizeof(d));
    }
    free(key);
    free(in1);
    free(in2);
    return 0;
}

/* XcRC4Key(pbKeyStruct, dwKeyLength, pbKey) */
static uint64_t XcRC4Key(KCall *c)
{
    NcRc4 r;
    uint8_t *key = guest_copy(c->k, c->a[2], c->a[1]);
    if (key) {
        nc_rc4_key(&r, key, c->a[1]);
        ctx_out(c->k, c->a[0], &r, sizeof(r));
    }
    free(key);
    return 0;
}

/* XcRC4Crypt(pbKeyStruct, dwInputLength, pbInput) */
static uint64_t XcRC4Crypt(KCall *c)
{
    NcRc4 r;
    ctx_in(c->k, c->a[0], &r, sizeof(r));
    for (uint32_t done = 0; done < c->a[1];) {
        uint32_t chunk = c->a[1] - done < sizeof(g_buf) ? c->a[1] - done : (uint32_t)sizeof(g_buf);
        vm_read(c->vm, c->a[2] + done, g_buf, chunk);
        nc_rc4_crypt(&r, g_buf, chunk);
        vm_write(c->vm, c->a[2] + done, g_buf, chunk);
        done += chunk;
    }
    ctx_out(c->k, c->a[0], &r, sizeof(r));
    return 0;
}

#define XC_DES3 1

/* XcKeyTable(dwCipher, pbKeyTable, pbKey) */
static uint64_t XcKeyTable(KCall *c)
{
    NcDes d[3];
    unsigned keys = c->a[0] == XC_DES3 ? 3 : 1;
    for (unsigned i = 0; i < keys; i++) {
        uint8_t key[8];
        vm_read(c->vm, c->a[2] + 8 * i, key, 8);
        nc_des_key(&d[i], key);
    }
    ctx_out(c->k, c->a[1], d, keys * sizeof(NcDes));
    return 0;
}

static void des_block(uint32_t cipher, const NcDes *d, uint8_t *out, const uint8_t *in, bool enc)
{
    if (cipher == XC_DES3) {
        nc_des3_block(d, out, in, enc);
    } else {
        nc_des_block(d, out, in, enc);
    }
}

/* XcBlockCrypt(dwCipher, pbOutput, pbInput, pbKeyTable, dwOp) */
static uint64_t XcBlockCrypt(KCall *c)
{
    NcDes d[3];
    uint8_t in[8], out[8];
    ctx_in(c->k, c->a[3], d, (c->a[0] == XC_DES3 ? 3 : 1) * sizeof(NcDes));
    vm_read(c->vm, c->a[2], in, 8);
    des_block(c->a[0], d, out, in, c->a[4] != 0);
    vm_write(c->vm, c->a[1], out, 8);
    return 0;
}

/* XcBlockCryptCBC(dwCipher, dwInputLength, pbOutput, pbInput, pbKeyTable, dwOp, pbFeedback) */
static uint64_t XcBlockCryptCBC(KCall *c)
{
    NcDes d[3];
    uint8_t fb[8];
    ctx_in(c->k, c->a[4], d, (c->a[0] == XC_DES3 ? 3 : 1) * sizeof(NcDes));
    vm_read(c->vm, c->a[6], fb, 8);
    for (uint32_t off = 0; off + 8 <= c->a[1]; off += 8) {
        uint8_t in[8], x[8], out[8];
        vm_read(c->vm, c->a[3] + off, in, 8);
        if (c->a[5]) {
            for (int i = 0; i < 8; i++) {
                x[i] = in[i] ^ fb[i];
            }
            des_block(c->a[0], d, out, x, true);
            memcpy(fb, out, 8);
        } else {
            des_block(c->a[0], d, x, in, false);
            for (int i = 0; i < 8; i++) {
                out[i] = x[i] ^ fb[i];
            }
            memcpy(fb, in, 8);
        }
        vm_write(c->vm, c->a[2] + off, out, 8);
    }
    vm_write(c->vm, c->a[6], fb, 8);
    return 0;
}

/* XcDESKeyParity(pbKey, dwKeyLength) */
static uint64_t XcDESKeyParity(KCall *c)
{
    uint8_t *key = guest_copy(c->k, c->a[0], c->a[1]);
    if (key) {
        nc_des_parity(key, c->a[1]);
        vm_write(c->vm, c->a[0], key, c->a[1]);
    }
    free(key);
    return 0;
}

/* XcModExp(pA, pB, pC, pD, dwN): A = B^C mod D en dwN palabras */
static uint64_t XcModExp(KCall *c)
{
    unsigned n = c->a[4];
    if (!n || n > 1024) {
        return 0;
    }
    uint32_t *r = calloc(n, 4);
    uint32_t *b = (uint32_t *)guest_copy(c->k, c->a[1], n * 4);
    uint32_t *e = (uint32_t *)guest_copy(c->k, c->a[2], n * 4);
    uint32_t *m = (uint32_t *)guest_copy(c->k, c->a[3], n * 4);
    bool ok = r && b && e && m && nc_modexp(r, b, e, m, n);
    if (ok) {
        vm_write(c->vm, c->a[0], r, n * 4);
    }
    free(r);
    free(b);
    free(e);
    free(m);
    return ok;
}

/* XcPKGetKeyLen(pbPubKey) */
static uint64_t XcPKGetKeyLen(KCall *c) { return vm_rd32(c->vm, c->a[0] + 4); }

/* La operación de clave pública sobre una clave BSAFE ("RSA1", keylen,
 * bitlen, datalen, exponente, módulo): out = in^e mod n. */
static bool pk_public(Kernel *k, uint32_t pub, uint32_t in_va, uint8_t *out)
{
    uint32_t keylen = vm_rd32(k->vm, pub + 4), bitlen = vm_rd32(k->vm, pub + 8);
    if (vm_rd32(k->vm, pub) != 0x31415352u || keylen < bitlen / 8 || keylen > 1024 || keylen % 4) {
        return false;
    }
    unsigned n = keylen / 4;
    uint32_t *x = calloc(n, 4), *e = calloc(n, 4), *r = calloc(n, 4);
    uint32_t *m = (uint32_t *)guest_copy(k, pub + 0x14, keylen);
    bool ok = x && e && r && m && vm_read(k->vm, in_va, x, bitlen / 8);
    if (ok) {
        e[0] = vm_rd32(k->vm, pub + 0x10);
        ok = nc_modexp(r, x, e, m, n);
    }
    if (ok) {
        memcpy(out, r, keylen);
    }
    free(x);
    free(e);
    free(r);
    free(m);
    return ok;
}

/* XcPKEncPublic(pbPubKey, pbInput, pbOutput) */
static uint64_t XcPKEncPublic(KCall *c)
{
    uint8_t out[1024];
    uint32_t keylen = vm_rd32(c->vm, c->a[0] + 4);
    if (!pk_public(c->k, c->a[0], c->a[1], out)) {
        return 0;
    }
    vm_write(c->vm, c->a[2], out, keylen);
    return 1;
}

/* XcVerifyPKCS1Signature(pbSig, pbPubKey, pbDigest): la firma descifrada
 * termina en el resumen (en cualquier orden de bytes) */
static uint64_t XcVerifyPKCS1Signature(KCall *c)
{
    uint8_t le[1024], digest[20];
    size_t sl = strlen(c->k->sigs);
    snprintf(c->k->sigs + sl, sizeof(c->k->sigs) - sl, "clave %08X: \"%08X\", %u bytes, %u bits, e %u, IRQL %u%s", (unsigned)c->a[1],
             (unsigned)vm_rd32(c->vm, c->a[1]), (unsigned)vm_rd32(c->vm, c->a[1] + 4), (unsigned)vm_rd32(c->vm, c->a[1] + 8),
             (unsigned)vm_rd32(c->vm, c->a[1] + 16), (unsigned)rd8(c->k, K_KPCR_VA + 0x24),
             c->a[1] == kernel_data_va(c->k, "XePublicKeyData") ? " (la de Microsoft del kernel)" : "");
    sl = strlen(c->k->sigs);
    if (!pk_public(c->k, c->a[1], c->a[0], le)) {
        snprintf(c->k->sigs + sl, sizeof(c->k->sigs) - sl, ": sin clave válida\n");
        return 0;
    }
    uint32_t len = vm_rd32(c->vm, c->a[1] + 8) / 8;
    vm_read(c->vm, c->a[2], digest, 20);
    bool fwd = true, rev = true;
    for (uint32_t i = 0; i < 20; i++) {
        fwd &= le[19 - i] == digest[i];          /* el final del bloque big-endian */
        rev &= le[i] == digest[19 - i];
    }
    snprintf(c->k->sigs + sl, sizeof(c->k->sigs) - sl, ": %s, relleno %02X %02X %02X\n", fwd || rev ? "vale" : "NO vale",
             len >= 3 && len <= sizeof(le) ? le[len - 1] : 0, len >= 3 && len <= sizeof(le) ? le[len - 2] : 0,
             len >= 3 && len <= sizeof(le) ? le[len - 3] : 0);
    return fwd || rev;
}

#include "kextra.inc"

void ksys_register(Kernel *k)
{
    g_eeprom_ready = false;
    kextra_register(k);
    kernel_impl(k, "RtlInitAnsiString", RtlInitAnsiString);
    kernel_impl(k, "RtlInitUnicodeString", RtlInitUnicodeString);
    kernel_impl(k, "RtlCompareString", RtlCompareString);
    kernel_impl(k, "RtlEqualString", RtlEqualString);
    kernel_impl(k, "RtlCopyString", RtlCopyString);
    kernel_impl(k, "RtlLowerChar", RtlLowerChar);
    kernel_impl(k, "RtlUpperChar", RtlUpperChar);
    kernel_impl(k, "RtlUpcaseUnicodeChar", RtlUpcaseUnicodeChar);
    kernel_impl(k, "RtlUpcaseUnicodeString", RtlUpcaseUnicodeString);
    kernel_impl(k, "RtlUpcaseUnicodeToMultiByteN", RtlUpcaseUnicodeToMultiByteN);
    kernel_impl(k, "RtlUnicodeToMultiByteN", RtlUnicodeToMultiByteN);
    kernel_impl(k, "RtlMultiByteToUnicodeN", RtlMultiByteToUnicodeN);
    kernel_impl(k, "RtlUpperString", RtlUpperString);
    kernel_impl(k, "RtlAnsiStringToUnicodeString", RtlAnsiStringToUnicodeString);
    kernel_impl(k, "RtlUnicodeStringToAnsiString", RtlUnicodeStringToAnsiString);
    kernel_impl(k, "RtlFreeAnsiString", RtlFreeString);
    kernel_impl(k, "RtlFreeUnicodeString", RtlFreeString);
    kernel_impl(k, "RtlCharToInteger", RtlCharToInteger);
    kernel_impl(k, "RtlCompareMemory", RtlCompareMemory);
    kernel_impl(k, "RtlCompareMemoryUlong", RtlCompareMemoryUlong);
    kernel_impl(k, "RtlZeroMemory", RtlZeroMemory);
    kernel_impl(k, "RtlFillMemory", RtlFillMemory);
    kernel_impl(k, "RtlFillMemoryUlong", RtlFillMemoryUlong);
    kernel_impl(k, "RtlMoveMemory", RtlMoveMemory);
    kernel_impl(k, "RtlNtStatusToDosError", RtlNtStatusToDosError);
    kernel_impl(k, "RtlTimeToTimeFields", RtlTimeToTimeFields);
    kernel_impl(k, "RtlTimeFieldsToTime", RtlTimeFieldsToTime);
    kernel_impl(k, "ExQueryNonVolatileSetting", ExQueryNonVolatileSetting);
    kernel_impl(k, "ExSaveNonVolatileSetting", ExSaveNonVolatileSetting);
    kernel_impl(k, "ExInitializeReadWriteLock", ExInitializeReadWriteLock);
    kernel_impl(k, "ExAcquireReadWriteLockExclusive", ExAcquireReadWriteLockExclusive);
    kernel_impl(k, "ExAcquireReadWriteLockShared", ExAcquireReadWriteLockShared);
    kernel_impl(k, "ExReleaseReadWriteLock", ExReleaseReadWriteLock);
    kernel_impl(k, "XeLoadSection", XeLoadSection);
    kernel_impl(k, "XeUnloadSection", XeUnloadSection);
    kernel_impl(k, "DbgPrint", DbgPrint);
    kernel_impl(k, "DbgBreakPoint", Nothing);
    kernel_impl(k, "AvGetSavedDataAddress", AvGetSavedDataAddress);
    kernel_impl(k, "AvSetSavedDataAddress", AvSetSavedDataAddress);
    kernel_impl(k, "AvSendTVEncoderOption", AvSendTVEncoderOption);
    kernel_impl(k, "AvSetDisplayMode", AvSetDisplayMode);
    kernel_impl(k, "HalReadWritePCISpace", HalReadWritePCISpace);
    kernel_impl(k, "HalRegisterShutdownNotification", Nothing);
    kernel_impl(k, "HalIsResetOrShutdownPending", Nothing);
    kernel_impl(k, "HalReadSMBusValue", HalReadSMBusValue);
    kernel_impl(k, "HalWriteSMBusValue", Success);
    kernel_impl(k, "HalReadSMCTrayState", HalReadSMCTrayState);
    kernel_impl(k, "HalEnableSecureTrayEject", Nothing);
    kernel_impl(k, "FscGetCacheSize", FscGetCacheSize);
    kernel_impl(k, "FscSetCacheSize", Success);
    kernel_impl(k, "PhyGetLinkState", PhyGetLinkState);
    kernel_impl(k, "PhyInitialize", Success);
    kernel_impl(k, "XcSHAInit", XcSHAInit);
    kernel_impl(k, "XcSHAUpdate", XcSHAUpdate);
    kernel_impl(k, "XcSHAFinal", XcSHAFinal);
    kernel_impl(k, "XcHMAC", XcHMAC);
    kernel_impl(k, "XcRC4Key", XcRC4Key);
    kernel_impl(k, "XcRC4Crypt", XcRC4Crypt);
    kernel_impl(k, "XcKeyTable", XcKeyTable);
    kernel_impl(k, "XcBlockCrypt", XcBlockCrypt);
    kernel_impl(k, "XcBlockCryptCBC", XcBlockCryptCBC);
    kernel_impl(k, "XcDESKeyParity", XcDESKeyParity);
    kernel_impl(k, "XcModExp", XcModExp);
    kernel_impl(k, "XcPKGetKeyLen", XcPKGetKeyLen);
    kernel_impl(k, "XcPKEncPublic", XcPKEncPublic);
    kernel_impl(k, "XcVerifyPKCS1Signature", XcVerifyPKCS1Signature);
    kernel_impl(k, "XcCryptService", Nothing);
    kernel_impl(k, "XcUpdateCrypto", Nothing);
}
