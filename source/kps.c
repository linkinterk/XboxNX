/*
 * XboxNX — kernel de Xbox, etapa 3b: hilos, esperas y tiempo.
 *
 * Planificador por prioridad con cuantos sobre el intérprete, esperas sobre
 * los DISPATCHER_HEADER de eventos, semáforos, mutex, hilos y temporizadores,
 * secciones críticas, IRQL, temporizadores con DPC y tiempo virtual.
 *
 * Semántica y distribución de estructuras según hakuX (native/kernel/ps.c,
 * ke.c y timer.c, GPL-3.0-or-later); implementación propia.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "cpu.h"
#include "apu/apu.h"
#include "hw.h"
#include "kernel.h"
#include "prof.h"
#define EXC_SOLO_ENTRADAS
#include "excepciones.h"

/* KTHREAD / ETHREAD (como hakuX ps.c) */
#define ETHREAD_SIZE     0x140u
#define KT_TYPE          0x00
#define KT_SIZE          0x02
#define KT_SIGNAL        0x04
#define KT_WAIT_LIST     0x08
#define KT_MUTANT_LIST   0x10
#define KT_STACK_BASE    0x1C
#define KT_STACK_LIMIT   0x20
#define KT_KERNEL_STACK  0x24
#define KT_TLS_DATA      0x28
#define KT_NPX_STATE     0x30
#define KT_PRIORITY      0x32
#define KT_APC_LISTS     0x34
#define KT_QUANTUM       0x6C
#define KT_BASE_PRIORITY 0x70
#define ET_EXIT_STATUS   0x120
#define ET_UNIQUE_THREAD 0x12C
#define ET_START_ADDRESS 0x130
#define FX_SAVE_AREA     0x210u
#define DEFAULT_STACK    0x10000u
#define KERNEL_STACK_MIN 0x3000u
#define DEFAULT_PRIORITY 8

/* dispatcher */
#define DH_TYPE   0x00
#define DH_INSERTED 0x03
#define DH_SIGNAL 0x04
#define DH_WAIT   0x08
#define T_EVENT_NOTIFY 0
#define T_EVENT_SYNC   1
#define T_MUTANT       2
#define T_SEMAPHORE    5
#define T_THREAD       6
#define T_TIMER_NOTIFY 8
#define T_TIMER_SYNC   9
#define MUT_OWNER 0x18
#define SEM_LIMIT 0x10
#define CS_LOCK   0x10
#define CS_REC    0x14
#define CS_OWNER  0x18
/* KDPC */
#define DPC_INSERTED 0x02
#define DPC_ROUTINE  0x0C
#define DPC_CONTEXT  0x10
#define DPC_ARG1     0x14
#define DPC_ARG2     0x18
/* KTIMER */
#define TMR_DUE    0x10
#define TMR_DPC    0x20
#define TMR_PERIOD 0x24

#define PCR_EXCEPTION_LIST 0x00
#define PCR_STACK_BASE     0x04
#define PCR_STACK_LIMIT    0x08
#define PCR_IRQL           0x24
#define PCR_CURRENT_THREAD 0x28

#define WAIT_ALL 0
#define PERF_FREQUENCY 3375000ull
#define BOOT_FILETIME  0x01C0739BEB8F8000ull /* hora de la consola al arrancar */
#define NT_CURRENT_THREAD 0xFFFFFFFEu
#define QUANTUM_INSTR  2000000u

static uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }
static uint8_t rd8(Kernel *k, uint32_t va) { return *vm_host(k->vm, va); }
static void wr8(Kernel *k, uint32_t va, uint8_t v) { *vm_host(k->vm, va) = v; }
static uint32_t rd(Kernel *k, uint32_t va) { return vm_rd32(k->vm, va); }
static void wr(Kernel *k, uint32_t va, uint32_t v) { vm_wr32(k->vm, va, v); }
static uint64_t rd64(Kernel *k, uint32_t va) { return (uint64_t)rd(k, va) | ((uint64_t)rd(k, va + 4) << 32); }

static KThread *cur(Kernel *k) { return k->cur >= 0 ? &k->threads[k->cur] : NULL; }
static uint32_t me(Kernel *k) { return k->cur >= 0 ? k->threads[k->cur].ethread : 0; }

uint64_t kps_system_time_at(const Kernel *k, uint64_t now_ns)
{
    uint64_t boot = k->boot_filetime ? k->boot_filetime : BOOT_FILETIME;
    return boot + (uint64_t)k->time_offset + now_ns / 100;
}

uint64_t kps_system_time(const Kernel *k) { return kps_system_time_at(k, k->now_ns); }

static uint64_t system_time(Kernel *k) { return kps_system_time(k); }

void kps_update_tick(Kernel *k)
{
    uint32_t tc = kernel_data_va(k, "KeTickCount");
    if (tc) {
        wr(k, tc, (uint32_t)(k->now_ns / 1000000u));
    }
}

/* ------------------------------------------------------- hilos */

static void list_init(Kernel *k, uint32_t va)
{
    wr(k, va, va);
    wr(k, va + 4, va);
}

/* v0.20.56: la pila de un hilo que terminó vuelve a estar libre (en el Xbox, un DPC
 * del kernel la recoge). Aquí se quedaba ocupada para siempre. */
static void entierra(Kernel *k, int i)
{
    KThread *t = &k->threads[i];
    if (t->state == KT_DEAD && t->stack_limit && i != k->cur) {
        kmm_stack_free(k, t->stack_limit, t->stack_base - t->stack_limit);
        t->stack_limit = 0;
        k->muertos -= k->muertos > 0;
        k->enterrados++;
    }
}

int kps_thread_create(Kernel *k, uint32_t stack_size, uint32_t tls_size, uint32_t ext_size)
{
    int slot = -1;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        if (k->threads[i].state == KT_FREE) {
            slot = i;
            break;
        }
    }
    /* v0.20.56: no queda uno sin usar: el del hilo que terminó hace más. Antes
     * no se podía, y al hilo 65 de una partida el juego recibía un error. */
    for (int i = 0; i < K_MAX_THREADS && (slot < 0 || k->threads[slot].state != KT_FREE); i++) {
        const KThread *t = &k->threads[i];
        if (t->state == KT_DEAD && !t->system && i != k->cur && i != k->isr_from - 1 && !kio_async_de(i) &&
            (slot < 0 || t->id < k->threads[slot].id)) {
            slot = i;
        }
    }
    if (slot < 0) {
        return -1;
    }
    if (k->threads[slot].state == KT_DEAD) {
        entierra(k, slot);
    }
    uint32_t et = kob_create(k, OB_THREAD, ETHREAD_SIZE + ext_size);
    if (!et) {
        return -1;
    }
    for (uint32_t i = 0; i < ETHREAD_SIZE + ext_size; i += 4) {
        wr(k, et + i, 0);
    }
    uint32_t tls = align_up(tls_size, 4);
    uint32_t size = align_up((stack_size ? stack_size : DEFAULT_STACK) + FX_SAVE_AREA + tls + 16, VM_PAGE);
    if (size < KERNEL_STACK_MIN) {
        size = KERNEL_STACK_MIN;
    }
    uint32_t base = kmm_stack_alloc(k, size);
    if (!base) {
        return -1;
    }
    uint32_t top = base + size, tib = top - FX_SAVE_AREA;
    /* área FX: control word 0x27F, MXCSR 0x1F80, NPX sin cargar */
    wr8(k, tib, 0x7F);
    wr8(k, tib + 1, 0x02);
    wr(k, tib + 0x18, 0x1F80);
    wr(k, tib + 0x200, 0x0A);
    wr8(k, et + KT_TYPE, T_THREAD);
    wr8(k, et + KT_SIZE, 0x110 / 4);
    wr8(k, et + KT_NPX_STATE, 0x0A);
    list_init(k, et + KT_WAIT_LIST);
    list_init(k, et + KT_MUTANT_LIST);
    list_init(k, et + KT_APC_LISTS);
    list_init(k, et + KT_APC_LISTS + 8);
    wr(k, et + KT_STACK_BASE, top);
    wr(k, et + KT_STACK_LIMIT, base);
    wr(k, et + KT_KERNEL_STACK, (tib - tls) & ~15u);
    wr(k, et + KT_TLS_DATA, tls ? tib - tls : 0);
    if (tls >= 4) {
        wr(k, tib - tls, tib - tls + 4); /* XAPI indexa el TLS desde aquí */
    }
    wr8(k, et + KT_PRIORITY, DEFAULT_PRIORITY);
    wr8(k, et + KT_BASE_PRIORITY, DEFAULT_PRIORITY);
    wr(k, et + KT_QUANTUM, 36);

    KThread *t = &k->threads[slot];
    memset(t, 0, sizeof(*t));
    t->state = KT_READY;
    t->id = ++k->next_id * 4;
    t->ethread = et;
    t->stack_base = top;
    t->stack_limit = base;
    t->tib = tib;
    t->exception_list = 0xFFFFFFFFu;
    t->priority = DEFAULT_PRIORITY;
    t->ctx.flags = 0x202;
    t->ctx.fpu_cw = 0x027F;
    t->ctx.mxcsr = 0x1F80;
    t->ctx.fp.empty = 0xFF;
    t->ctx.r[R_ESP] = ((tib - tls) & ~15u) - 16;
    wr(k, et + ET_UNIQUE_THREAD, t->id);
    return slot;
}

void kps_thread_start(Kernel *k, int ti, uint32_t eip, const uint32_t *v, unsigned n)
{
    KThread *t = &k->threads[ti];
    uint32_t esp = t->ctx.r[R_ESP] - 4 * n;
    for (unsigned i = 0; i < n; i++) {
        wr(k, esp + 4 * i, v[i]);
    }
    t->ctx.r[R_ESP] = esp;
    t->ctx.eip = eip;
    t->start = eip;
    wr(k, t->ethread + ET_START_ADDRESS, eip);
}

void kps_save(Kernel *k, Cpu *c)
{
    KThread *t = cur(k);
    if (!t || k->in_dpc) {
        return;
    }
    memcpy(t->ctx.r, c->r, sizeof(t->ctx.r));
    t->ctx.eip = c->eip;
    t->ctx.flags = c->flags;
    t->ctx.fpu_cw = c->fpu_cw;
    t->ctx.fpu_sw = c->fpu_sw;
    t->ctx.mxcsr = c->mxcsr;
    t->ctx.fp = c->fp;
    t->ctx.irql = rd8(k, K_KPCR_VA + PCR_IRQL);
    t->exception_list = rd(k, K_KPCR_VA + PCR_EXCEPTION_LIST);
}

void kps_load(Kernel *k, Cpu *c)
{
    KThread *t = cur(k);
    if (!t) {
        return;
    }
    memcpy(c->r, t->ctx.r, sizeof(c->r));
    c->eip = t->ctx.eip;
    c->flags = t->ctx.flags;
    c->fpu_cw = t->ctx.fpu_cw;
    c->fpu_sw = t->ctx.fpu_sw;
    c->mxcsr = t->ctx.mxcsr;
    c->fp = t->ctx.fp;
    wr8(k, K_KPCR_VA + PCR_IRQL, t->ctx.irql);
    c->fs_base = K_KPCR_VA;
    wr(k, K_KPCR_VA + PCR_EXCEPTION_LIST, t->exception_list);
    wr(k, K_KPCR_VA + PCR_STACK_BASE, t->tib);
    wr(k, K_KPCR_VA + PCR_STACK_LIMIT, t->stack_limit);
    wr(k, K_KPCR_VA + PCR_CURRENT_THREAD, t->ethread);
    k->current_thread = t->ethread;
}

void kps_exit(Kernel *k, uint32_t status)
{
    KThread *t = cur(k);
    if (!t) {
        return;
    }
    t->state = KT_DEAD;
    k->muertos++;
    t->exit_status = status;
    wr(k, t->ethread + ET_EXIT_STATUS, status);
    wr(k, t->ethread + KT_SIGNAL, 1); /* el objeto hilo queda señalado */
}

unsigned kps_alive(const Kernel *k)
{
    unsigned n = 0;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        n += k->threads[i].state != KT_FREE && k->threads[i].state != KT_DEAD && !k->threads[i].system;
    }
    return n;
}

static int thread_of(Kernel *k, uint32_t ethread)
{
    for (int i = 0; i < K_MAX_THREADS; i++) {
        if (k->threads[i].state != KT_FREE && k->threads[i].ethread == ethread) {
            return i;
        }
    }
    return -1;
}

static int thread_of_handle(Kernel *k, uint32_t h)
{
    if (h == NT_CURRENT_THREAD) {
        return k->cur;
    }
    ObType t;
    uint32_t o = kob_lookup(k, h, &t);
    return o && t == OB_THREAD ? thread_of(k, o) : -1;
}

/* ------------------------------------------------------- esperas */

static bool signaled(Kernel *k, uint32_t o, uint32_t who)
{
    uint8_t type = rd8(k, o + DH_TYPE);
    int32_t s = (int32_t)rd(k, o + DH_SIGNAL);
    if (type == T_MUTANT) {
        return s > 0 || rd(k, o + MUT_OWNER) == who;
    }
    return s > 0;
}

static void satisfy(Kernel *k, uint32_t o, uint32_t who)
{
    uint8_t type = rd8(k, o + DH_TYPE);
    int32_t s = (int32_t)rd(k, o + DH_SIGNAL);
    switch (type) {
    case T_EVENT_SYNC:
    case T_TIMER_SYNC:
        wr(k, o + DH_SIGNAL, 0);
        break;
    case T_SEMAPHORE:
        wr(k, o + DH_SIGNAL, (uint32_t)(s - 1));
        break;
    case T_MUTANT:
        wr(k, o + DH_SIGNAL, (uint32_t)(s - 1));
        wr(k, o + MUT_OWNER, who);
        break;
    default:
        break;
    }
}

/* Intenta cumplir la espera: devuelve el estado o -1 si todavía no. */
static int64_t try_wait(Kernel *k, const uint32_t *objs, unsigned n, bool all, uint32_t who)
{
    if (all) {
        for (unsigned i = 0; i < n; i++) {
            if (!signaled(k, objs[i], who)) {
                return -1;
            }
        }
        for (unsigned i = 0; i < n; i++) {
            satisfy(k, objs[i], who);
        }
        return 0;
    }
    for (unsigned i = 0; i < n; i++) {
        if (signaled(k, objs[i], who)) {
            satisfy(k, objs[i], who);
            return (int64_t)i;
        }
    }
    return -1;
}

/* Plazo de un LARGE_INTEGER* de tiempo (100 ns; negativo relativo,
 * positivo absoluto). false si no hay plazo (NULL: infinito). */
static bool deadline_of(Kernel *k, uint32_t ptr, uint64_t *out)
{
    if (!ptr) {
        return false;
    }
    int64_t v = (int64_t)rd64(k, ptr);
    if (v < 0) {
        *out = k->now_ns + (uint64_t)(-v) * 100u;
    } else {
        uint64_t st = system_time(k);
        *out = k->now_ns + ((uint64_t)v > st ? ((uint64_t)v - st) * 100u : 0);
    }
    return true;
}

static bool ceder_al_hambriento(Kernel *k);
static uint64_t wait_begin(KCall *c, const uint32_t *objs, unsigned n, bool all, uint32_t timeout_ptr, uint32_t cs,
                           const char *what)
{
    Kernel *k = c->k;
    KThread *t = cur(k);
    if (n > K_MAX_WAIT) {
        return ST_INVALID_PARAMETER;
    }
    if (n) {
        int64_t st = try_wait(k, objs, n, all, me(k));
        if (st >= 0) {
            return (uint64_t)st;
        }
    }
    uint64_t dl = 0;
    bool has = deadline_of(k, timeout_ptr, &dl);
    if (has && dl <= k->now_ns) {
        if (!n && !cs) {
            c->resched = true; /* esperar 0: ceder */
            ceder_al_hambriento(k);
            return ST_SUCCESS;
        }
        /* v0.18.94: mirar un objeto sin esperar (plazo 0) y no estaba: que
         * corra otro hilo listo. Un hilo que pregunta en un bucle (la intro de
         * Halo 2: NtWaitForSingleObjectEx / NtReleaseMutant sin parar, a 5
         * FPS) si no se comía su turno entero sin que el dueño avanzara */
        k->waits_zero++;
        if (t && !k->in_dpc && !k->in_isr) {
            c->resched = true;
            ceder_al_hambriento(k);
        }
        return ST_TIMEOUT;
    }
    if (!t || k->in_dpc) {
        return ST_TIMEOUT;
    }
    if (n) {
        memcpy(t->wait_obj, objs, n * sizeof(uint32_t));
    }
    t->nwait = n;
    t->wait_all = all;
    t->has_deadline = has;
    t->deadline_ns = dl;
    t->wait_cs = cs;
    t->wait_what = what;
    t->impulso = 0;
    t->state = KT_WAITING;
    c->block = true;
    return 0;
}

/* Despierta a los que ya pueden seguir. Devuelve la prioridad más alta
 * despertada (o -1). */
static int wake(Kernel *k)
{
    int best = -1;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        KThread *t = &k->threads[i];
        if (t->state != KT_WAITING) {
            continue;
        }
        bool done = false;
        uint32_t status = 0;
        if (t->wait_cs) {
            if (signaled(k, t->wait_cs, t->ethread)) {
                satisfy(k, t->wait_cs, t->ethread);
                wr(k, t->wait_cs + CS_OWNER, t->ethread);
                wr(k, t->wait_cs + CS_REC, 1);
                done = true;
            }
        } else if (t->nwait) {
            int64_t st = try_wait(k, t->wait_obj, t->nwait, t->wait_all, t->ethread);
            if (st >= 0) {
                done = true;
                status = (uint32_t)st;
            }
        }
        if (!done && t->has_deadline && t->deadline_ns <= k->now_ns) {
            done = true;
            status = t->nwait ? ST_TIMEOUT : ST_SUCCESS;
        }
        if (done) {
            t->ctx.r[R_EAX] = status;
            t->state = KT_READY;
            t->wait_what = NULL;
            if (t->priority > best) {
                best = t->priority;
            }
        }
    }
    return best;
}

void kps_signaled(KCall *c)
{
    int best = wake(c->k);
    KThread *t = cur(c->k);
    if (t && best > t->priority) {
        c->resched = true;
    }
}

/* ------------------------------------------------------- temporizadores y DPC */

static bool dpc_queue(Kernel *k, uint32_t dpc, uint32_t a1, uint32_t a2)
{
    if (rd8(k, dpc + DPC_INSERTED) || k->ndpc >= K_MAX_DPCS) {
        return false;
    }
    wr8(k, dpc + DPC_INSERTED, 1);
    wr(k, dpc + DPC_ARG1, a1);
    wr(k, dpc + DPC_ARG2, a2);
    k->dpc_queue[k->ndpc++] = dpc;
    return true;
}

static bool dpc_remove(Kernel *k, uint32_t dpc)
{
    for (unsigned i = 0; i < k->ndpc; i++) {
        if (k->dpc_queue[i] == dpc) {
            memmove(&k->dpc_queue[i], &k->dpc_queue[i + 1], (k->ndpc - i - 1) * sizeof(uint32_t));
            k->ndpc--;
            wr8(k, dpc + DPC_INSERTED, 0);
            return true;
        }
    }
    return false;
}

static int timer_find(Kernel *k, uint32_t timer)
{
    for (unsigned i = 0; i < k->ntimers; i++) {
        if (k->timers[i].timer == timer) {
            return (int)i;
        }
    }
    return -1;
}

static bool timer_cancel(Kernel *k, uint32_t timer)
{
    int i = timer_find(k, timer);
    if (i < 0) {
        return false;
    }
    k->timers[i] = k->timers[--k->ntimers];
    wr8(k, timer + DH_INSERTED, 0);
    return true;
}

static void timers_fire(Kernel *k)
{
    for (unsigned i = 0; i < k->ntimers;) {
        KTimerRec *t = &k->timers[i];
        if (t->due_ns > k->now_ns) {
            i++;
            continue;
        }
        wr(k, t->timer + DH_SIGNAL, 1);
        if (t->dpc) {
            uint64_t st = system_time(k);
            dpc_queue(k, t->dpc, (uint32_t)st, (uint32_t)(st >> 32));
        }
        if (t->period_ns) {
            t->due_ns += t->period_ns;
            if (t->due_ns <= k->now_ns) {
                t->due_ns = k->now_ns + t->period_ns;
            }
            i++;
        } else {
            wr8(k, t->timer + DH_INSERTED, 0);
            k->timers[i] = k->timers[--k->ntimers];
        }
    }
}

bool kps_next_deadline(const Kernel *k, uint64_t *ns)
{
    bool any = false;
    uint64_t best = UINT64_MAX;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const KThread *t = &k->threads[i];
        if (t->state == KT_WAITING && t->has_deadline && t->deadline_ns > k->now_ns && t->deadline_ns < best) {
            best = t->deadline_ns;
            any = true;
        }
    }
    for (unsigned i = 0; i < k->ntimers; i++) {
        if (k->timers[i].due_ns > k->now_ns && k->timers[i].due_ns < best) {
            best = k->timers[i].due_ns;
            any = true;
        }
    }
    uint64_t hw;
    if ((k->irq_obj[HW_IRQ_NV2A] || k->irq_obj[HW_IRQ_ACI] || k->irq_obj[HW_IRQ_APU] || k->irq_obj[HW_IRQ_USB0]) &&
        hw_next_event(k, &hw) &&
        hw < best) {
        best = hw; /* el vblank (o el audio que avanza) despierta a los ISR */
        any = true;
    }
    *ns = best;
    return any;
}

static void dpc_start(Kernel *k, Cpu *c)
{
    uint32_t dpc = k->dpc_queue[0];
    memmove(&k->dpc_queue[0], &k->dpc_queue[1], (k->ndpc - 1) * sizeof(uint32_t));
    k->ndpc--;
    wr8(k, dpc + DPC_INSERTED, 0);
    if (!k->dpc_stack_top) {
        uint32_t base = kmm_stack_alloc(k, 0x8000);
        k->dpc_stack_top = base ? base + 0x8000 : 0;
    }
    uint32_t esp = k->dpc_stack_top - 16 - 20;
    uint32_t v[5] = {K_STUB_DPC_RETURN, dpc, rd(k, dpc + DPC_CONTEXT), rd(k, dpc + DPC_ARG1), rd(k, dpc + DPC_ARG2)};
    for (int i = 0; i < 5; i++) {
        wr(k, esp + 4 * (uint32_t)i, v[i]);
    }
    memset(c->r, 0, sizeof(c->r));
    c->r[R_ESP] = esp;
    c->eip = rd(k, dpc + DPC_ROUTINE);
    c->flags = 0x202;
    /* v0.20.52: sin nada en el x87. Seguía con lo del hilo interrumpido: a media
     * cuenta, con la pila casi llena, lo que calculaba el DPC (DirectSound, sus
     * volúmenes) salía inválido. En la consola guarda y vacía KeSaveFloatingPointState */
    memset(&c->fp, 0, sizeof(c->fp));
    c->fp.empty = 0xFF;
    c->fpu_cw = 0x027F;
    c->fpu_sw = 0;
    c->mxcsr = 0x1F80;
    wr8(k, K_KPCR_VA + PCR_IRQL, 2); /* DISPATCH_LEVEL */
    k->in_dpc = true;
    k->dpcs_run++;
}

void kps_dpc_return(Kernel *k, Cpu *c)
{
    (void)c;
    k->in_dpc = false;
    k->cpu_not_thread = true;
    wr8(k, K_KPCR_VA + PCR_IRQL, 0);
}

/* ------------------------------------------------------- interrupciones */

/* KINTERRUPT: ServiceRoutine 0, ServiceContext 4, BusInterruptLevel 8,
 * Irql 0xC, Connected 0x10, ShareVector 0x11, Mode 0x12 */
#define KI_ROUTINE   0x00
#define KI_CONTEXT   0x04
#define KI_LEVEL     0x08
#define KI_IRQL      0x0C
#define KI_CONNECTED 0x10
#define ISR_PRIORITY 2000

/* Si hay una línea activa con su ISR conectado y el IRQL lo permite, el
 * hilo de las interrupciones (prioridad 2000) pasa a correrlo. */
static void irq_start(Kernel *k, uint32_t lines, uint8_t irql);
static void irq_dispatch(Kernel *k, Cpu *c)
{
    if (k->in_isr || k->in_dpc) {
        return;
    }
    uint32_t lines = hw_irq_lines(k);
    if (!lines) {
        return;
    }
    (void)c;
    KThread *t = cur(k); /* ya guardado por kps_schedule */
    if (k->cur >= 0 && k->cur == k->isr_thread) {
        /* el hilo de los ISR acaba de terminar uno: lo que importa es el
         * hilo interrumpido (si estaba a DISPATCH_LEVEL o más), si no, nadie.
         * Antes se usaba el IRQL del ISR que terminó y las interrupciones de
         * menos IRQL (el GPU) esperaban; con el USB siempre primero, nunca. */
        t = k->isr_from ? &k->threads[k->isr_from - 1] : NULL;
    }
    bool live = t && t->state != KT_DEAD && t->state != KT_FREE;
    uint8_t irql = live ? t->ctx.irql : 0;
    uint32_t flags = live ? t->ctx.flags : 0x202;
    if (!(flags & F_IF)) {
        return;
    }
    irq_start(k, lines, irql);
}

static void irq_start(Kernel *k, uint32_t lines, uint8_t irql)
{
    /* la línea pendiente de más IRQL (como el PIC: no la de número menor) */
    int best = -1;
    uint8_t best_irql = 0;
    for (unsigned level = 0; level < 32; level++) {
        uint32_t obj = k->irq_obj[level];
        if (!(lines & (1u << level)) || !obj) {
            continue;
        }
        uint8_t li = (uint8_t)rd(k, obj + KI_IRQL);
        if (li > irql && (best < 0 || li > best_irql)) {
            best = (int)level;
            best_irql = li;
        }
    }
    if (best < 0) {
        return;
    }
    uint32_t obj = k->irq_obj[best];
    if (k->isr_thread < 0) {
        int ti = kps_thread_create(k, 0x4000, 0, 0);
        if (ti < 0) {
            return;
        }
        k->isr_thread = ti;
        k->threads[ti].system = true;
        k->threads[ti].priority = ISR_PRIORITY;
        k->threads[ti].start = 0;
    }
    KThread *it = &k->threads[k->isr_thread];
    uint32_t esp = it->stack_base - FX_SAVE_AREA - 16 - 12;
    wr(k, esp, K_STUB_ISR_RETURN);
    wr(k, esp + 4, obj);
    wr(k, esp + 8, rd(k, obj + KI_CONTEXT));
    memset(it->ctx.r, 0, sizeof(it->ctx.r));
    it->ctx.r[R_ESP] = esp;
    it->ctx.eip = rd(k, obj + KI_ROUTINE);
    it->start = it->ctx.eip;
    it->ctx.flags = 0x002;
    it->ctx.irql = best_irql;
    it->state = KT_READY;
    it->wait_what = NULL;
    k->in_isr = true;
}

/* v0.22.10: lo que el tiempo del juego puede saltar por cuadro mostrado con el
 * push buffer todavía en marcha: dos vblanks y un poco (un juego de 30 FPS). */
#define SKIP_BUSY_NS 36000000u

/* v0.20.26: el juego está cargando y mientras tanto dibuja sin parar, sin mostrar
 * cuadros. Conker, al empezar cada parte: un bucle pinta la barra miles de veces,
 * y otro hilo, de menos prioridad, descomprime el nivel. En la consola la gráfica
 * no da abasto y ese bucle duerme casi todo el tiempo, y el otro trabaja; aquí el
 * dibujo es rápido, el bucle nunca dormía, y el que carga solo tenía uno de cada
 * ocho turnos: medio segundo de trabajo tardaba siete. */
#define CARGA_DIBUJOS 3000u
static bool cargando(const Kernel *k) { return k->carga_prueba || hw_draws_since_flip() > CARGA_DIBUJOS; }

/* v0.20.27: mientras carga, el tiempo del juego no va más lento que el de verdad.
 * Cada instrucción cuenta 1 ns y tarda más de dos: con el procesador ocupado, un
 * segundo del juego son más de dos. Jugando eso es lo que se quiere (el juego va
 * más despacio en vez de saltar cuadros), pero hay cargas que avanzan por reloj:
 * la de Conker, un paso cada 16 ms del juego, más de 200 pasos. En la consola son
 * 3.4 s; aquí, de 7 a 9. Lo que falte se suma en cada vuelta, con un tope (la
 * consola suspendida no cuenta).
 * v0.20.41: pero solo hasta alcanzar al de verdad. Con el juego por delante (una
 * espera saltada), el freno del vblank duerme la diferencia, y ese rato también
 * se sumaba: otro vblank en el momento, a dormir otra vez, y el hilo que cargaba
 * no corría nunca. Conker se quedaba pegado al iniciar. */
#define CARGA_TOPE_NS 20000000u

/* v0.20.43: y mientras se ve un video (el color de los de la XDK pasa por aquí:
 * xmv_color.inc) casi sin nada más que dibujar. En Unreal Championship 2 la
 * pantalla de carga es un video, y con el procesador ocupado cargando, el tiempo
 * del juego iba al 40 %: el video en cámara lenta y el sonido a pedazos. En las
 * demás pantallas de carga no: dibujarlas más seguido le quita tiempo a la carga. */
#define VIDEO_DIBUJOS 8u
#define VIDEO_NS 250000000u
static bool viendo_video(Kernel *k, uint64_t t)
{
    if (k->video_visto) {
        k->video_visto = false;
        k->video_t = t;
    }
    int64_t atras;
    return k->video_t && t - k->video_t < VIDEO_NS && hw_stats()->last.draws <= VIDEO_DIBUJOS && hw_pace_lag(k->now_ns, &atras);
}

/* v0.20.49: y mientras el juego casi no dibuja y pide la hora sin parar: está
 * esperando a que pase un rato (un logo, un aviso, la pantalla que se aclara).
 * Max Payne, al arrancar, la pide unas 2000 veces por cuadro y entre una y otra
 * vuelve a poner la curva de brillo entera: su reloj iba al 20 % y luego al 60 %,
 * y lo que en el Xbox son 23 segundos aquí eran 45, con el sonido a pedazos. */
static bool mirando_la_hora(Kernel *k)
{
    const HwStats *h = hw_stats();
    if (h->flips != k->hora_cuadro) {
        k->hora_cuadro = h->flips;
        k->hora_antes = k->horas - k->hora_base;
        k->hora_base = k->horas;
    }
    int64_t atras;
    return (k->hora_antes > HORA_VECES || k->horas - k->hora_base > HORA_VECES) && h->last.draws <= VIDEO_DIBUJOS &&
           hw_pace_lag(k->now_ns, &atras);
}

/* v0.20.76: y mientras da vueltas preguntando por el mando sin dibujar nada. Doom 3, al
 * abrir, lo hace por un segundo y medio de su reloj, tres millones de veces por segundo:
 * su reloj iba al 15 %, y eran 13 segundos de pantalla negra. Cada pregunta sube y baja el
 * nivel de interrupción una vez; jugando, ningún juego pasa de la quinta parte. */
#define GIRA_MIRA_NS 4000000u
static bool dando_vueltas(Kernel *k, uint64_t t)
{
    if (!k->baja_t || t < k->baja_t) {
        k->baja_t = t, k->baja_n = k->bajadas;
    } else if (t - k->baja_t >= GIRA_MIRA_NS) {
        k->baja_gira = (uint64_t)(k->bajadas - k->baja_n) * 1000u > t - k->baja_t; /* más de una por microsegundo */
        k->baja_t = t, k->baja_n = k->bajadas;
    }
    int64_t atras;
    return k->baja_gira && hw_stats()->last.draws <= VIDEO_DIBUJOS && hw_pace_lag(k->now_ns, &atras);
}

/* true: con lo que se sumó ya pasó la hora de algo (un vblank, una espera) */
bool kps_carga_reloj(Kernel *k, uint64_t (*ahora)(void))
{
    uint64_t t = ahora(), toca;
    bool paso = false;
    const bool gira = dando_vueltas(k, t);
    if (!cargando(k) && !viendo_video(k, t) && !mirando_la_hora(k) && !gira) {
        k->carga_real = 0;
        return false;
    }
    if (k->carga_real && t > k->carga_real && k->now_ns >= k->carga_juego) {
        uint64_t real = t - k->carga_real, juego = k->now_ns - k->carga_juego;
        if (real > juego) {
            uint64_t falta = real - juego;
            falta = falta < CARGA_TOPE_NS ? falta : CARGA_TOPE_NS;
            int64_t atras;
            if (hw_pace_lag(k->now_ns, &atras)) {
                falta = atras <= 0 ? 0 : falta < (uint64_t)atras ? falta : (uint64_t)atras;
            }
            paso = falta && kps_next_deadline(k, &toca) && toca <= k->now_ns + falta;
            k->now_ns += falta;
            k->carga_ns += falta;
        }
    }
    k->carga_real = t;
    k->carga_juego = k->now_ns;
    return paso;
}

/* v0.20.35: que ningún hilo se quede sin turno. En Unreal Championship 2 el
 * video de la pantalla de carga va en un hilo de más prioridad que el que carga
 * la partida. Entre cuadro y cuadro da vueltas esperando al vblank, y ese tiempo
 * se saltaba: el que cargaba, siempre listo, no corría nunca y la partida no
 * empezaba. El turno que da el planificador a los de menos prioridad tampoco le
 * llegaba: cada interrupción (el USB, cada ms) empezaba la cuenta otra vez.
 * Ahora, a uno que lleva HAMBRE_NS listo sin correr:
 * - se le da lo que el otro pasa esperando, en vez de saltarlo;
 * - y si el otro no espera nunca, un rato por delante de todos (impulso).
 * Con el juego dibujando de verdad (muchos dibujos por cuadro), mucho menos (un
 * turno cada 300 ms), para no quitarle cuadros. */
#define HAMBRE_NS 50000000u
#define HAMBRE_JUGANDO_NS 300000000u
#define HAMBRE_DURA_NS 500000000u
#define IMPULSO 10000000u
#define JUGANDO_DIBUJOS 60u
static bool jugando(const Kernel *k)
{
    return !cargando(k) && hw_stats()->last.draws >= JUGANDO_DIBUJOS;
}

/* El hilo actual solo espera: el turno, para el de más prioridad de los que
 * llevan mucho listos sin correr (false: ninguno). */
static bool ceder_al_hambriento(Kernel *k)
{
    if (k->cur < 0 || k->in_dpc || k->in_isr || rd8(k, K_KPCR_VA + PCR_IRQL) >= 2) {
        return false;
    }
    /* él mismo no hace nada: que no le quite el turno a nadie por hambre */
    k->threads[k->cur].hambre_ns = 0;
    k->threads[k->cur].impulso = 0;
    int h = -1;
    bool jug = jugando(k);
    uint64_t umbral = jug ? HAMBRE_JUGANDO_NS : HAMBRE_NS;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const KThread *t = &k->threads[i];
        if (t->state == KT_READY && !t->suspend && !t->system && i != k->cur &&
            ((!jug && t->hambre_ns > k->now_ns) || (t->listo_ns && k->now_ns - t->listo_ns > umbral)) &&
            (h < 0 || t->priority > k->threads[h].priority)) {
            h = i;
        }
    }
    if (h < 0) {
        return false;
    }
    k->cede = true;
    k->cede_a = h + 1;
    return true;
}

static bool otro_listo(const Kernel *k)
{
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const KThread *t = &k->threads[i];
        if (i != k->cur && i != k->isr_thread && t->state == KT_READY && !t->suspend) {
            return true;
        }
    }
    return false;
}

/* v0.20.36: la espera de D3D a que la GPU llegue a un punto del push buffer
 * (BlockOnTime de la XDK) lee una vez el último punto pedido (P) y da vueltas:
 *   mov g, [cuenta de la GPU] / mov d, P / sub d, g / cmp límite, d / jb otra vez
 * o sea, hasta que P - g no pase del límite. Si otro hilo le quita el turno ahí
 * y pide más trabajo, la GPU sigue y pasa también de P: P - g da un número
 * enorme (sin signo) y el bucle no termina nunca, aunque lo que esperaba está
 * hecho hace rato. Unreal Championship 2 lo hace al cargar una partida: el hilo
 * que la carga quedaba ahí para siempre mientras el video seguía. En el Xbox el
 * video espera al disco a cada rato y el otro alcanza a verlo; aquí el disco
 * contesta en el momento. Si la GPU ya pasó de P, la espera se cumplió: seguir
 * después del jb. */
bool kps_espera_pasada(Kernel *k, Cpu *c)
{
    uint8_t b[10];
    for (uint32_t i = 0; i < sizeof(b); i++) {
        const uint8_t *h = vm_host(k->vm, c->eip + i);
        if (!h) {
            return false;
        }
        b[i] = *h;
    }
    if (b[0] != 0x8B || b[2] != 0x8B || b[4] != 0x2B || b[6] != 0x3B || b[8] != 0x72 || b[9] != 0xF6) {
        return false;
    }
    unsigned g = b[1] >> 3 & 7u, ptr = b[1] & 7u, d = b[3] >> 3 & 7u, p = b[3] & 7u, lim = b[7] >> 3 & 7u;
    if (b[1] >> 6 || ptr == 4 || ptr == 5 || b[3] >> 6 != 3 || b[5] != (0xC0u | d << 3 | g) || (b[7] & 0xC7u) != (0xC0u | d) ||
        d == p || d == lim || g == p || g == lim || g == ptr || d == ptr || !vm_host(k->vm, c->r[ptr])) {
        return false;
    }
    int32_t falta = (int32_t)(c->r[p] - rd(k, c->r[ptr]));
    if (falta >= 0 || falta < -0x40000000 || c->r[lim] >= 0x40000000u) {
        return false; /* todavía no llega (o no es esa cuenta) */
    }
    c->eip += sizeof(b);
    k->pasadas++;
    return true;
}

/* v0.20.41: si el juego va detrás del tiempo de verdad, lo que espera ya pasó:
 * se le suma lo que le falta, a lo sumo max (0: va al día). */
#define ESPERA_SD_NS 1000000u
#define ATRASO_NS 500000 /* menos que eso no es atraso */
static uint64_t recuperar(Kernel *k, uint64_t max)
{
    int64_t atras;
    if (!hw_pace_lag(k->now_ns, &atras) || atras <= ATRASO_NS) {
        return 0;
    }
    uint64_t n = (uint64_t)atras < max ? (uint64_t)atras : max;
    k->now_ns += n;
    return n;
}

/* v0.20.52: el juego y la gráfica, a la vez de verdad. Cada instrucción cuenta 1 ns
 * y tarda de dos a cuatro: con el juego atrasado, un cuadro de 18 ms de verdad son
 * 5 de los suyos. La gráfica termina un cuadro y espera al vblank para empezar el
 * siguiente; en el reloj de verdad ese vblank ya pasó, pero el del juego no llega
 * hasta que el juego termina su cuadro y se pone a esperar. Entonces recién empieza
 * la gráfica, y el juego, que en Max Payne le pide algo de ese cuadro, la espera:
 * 5 ms de cada 23 con el otro núcleo libre mientras tanto.
 * Si la gráfica solo espera al vblank y el juego va atrasado, ese vblank es ahora.
 * No cambia cuántos hay por cuadro: solo si lo que falta es lo que el juego igual iba
 * a pasar esperando (sus vblanks por cuadro menos lo que calcula). */
#define ADELANTO_HOLGURA_NS 2000000u
bool kps_adelanta_flip(Kernel *k)
{
    uint64_t vb;
    int64_t atras;
    if (k->in_isr || k->in_dpc || k->sin_adelanto || !hw_flip_espera(&vb) || vb <= k->now_ns || !hw_pace_lag(k->now_ns, &atras)) {
        return false;
    }
    uint64_t falta = vb - k->now_ns;
    uint32_t n = (k->cuadro_vb + 8) >> 4;
    n = n ? n : 1;
    if (atras < (int64_t)falta + ATRASO_NS || hw_stats()->vblanks + 1 - k->flip_vb > n ||
        k->cuadro_cpu + falta > n * HW_VBLANK_NS + ADELANTO_HOLGURA_NS) {
        return false;
    }
    k->now_ns = vb;
    k->adelantos++;
    k->adelanto_ns += falta;
    return true;
}

void kps_flip_hecho(Kernel *k, uint32_t vblank)
{
    uint64_t cpu = k->cpu_ns - k->flip_cpu;
    uint32_t vb = vblank - k->flip_vb;
    vb = vb < 8 ? vb : 8;
    cpu = cpu < 8 * HW_VBLANK_NS ? cpu : 8 * HW_VBLANK_NS;
    k->cuadro_cpu = (3 * k->cuadro_cpu + cpu) / 4;
    k->cuadro_vb = (3 * k->cuadro_vb + 16 * vb + 2) / 4;
    k->flip_cpu = k->cpu_ns;
    k->flip_vb = vblank;
}

/* v0.20.48: el juego espera a que el DSP de los efectos lea una orden (ver
 * apu_gp_espera). El tiempo salta al próximo cuadro del sonido; si el hilo que
 * los hace todavía está en uno, se le espera de verdad: saltando, el reloj del
 * juego se iría por delante de él. */
bool kps_espera_dsp(Kernel *k, uint32_t va)
{
    const uint8_t *h = va >= 0xF0000000u ? NULL : vm_host(k->vm, va);
    if (!h || h < k->vm->ram || h >= k->vm->ram + VM_RAM_SIZE || !apu_gp_espera((uint32_t)(h - k->vm->ram))) {
        return false;
    }
    if (k->in_isr || k->in_dpc) {
        return false;
    }
    int prio = k->cur >= 0 ? k->threads[k->cur].priority : -1000;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const KThread *t = &k->threads[i];
        if (i != k->cur && t->state == KT_READY && !t->suspend && t->priority >= prio) {
            return false; /* que ese rato lo use el otro */
        }
    }
    uint64_t t0 = k->now_ns, sig, otro;
    uint64_t w = apu_espera(2000000u);
    if (w) {
        k->now_ns += w;
    } else if (apu_next_frame(&sig) && sig > t0) {
        k->now_ns = kps_next_deadline(k, &otro) && otro > t0 && otro < sig ? otro : sig;
    } else {
        return false;
    }
    k->dsp_esperas++;
    k->dsp_ns += k->now_ns - t0;
    k->idle_ns_skipped += k->now_ns - t0;
    return true;
}

/* v0.20.77: entre una pregunta y la otra, seguidas: eso también le sobra al procesador.
 * Doom 3 espera a cada cuadro preguntando 16000 veces por segundo, y el reloj automático
 * solo contaba lo dormido: lo dejaba al máximo con un tercio del tiempo libre. */
#define PREGUNTA_NS 80000u
void kps_idle_skip(Kernel *k, bool own)
{
    if (k->in_isr) {
        return;
    }
    const uint64_t ya = prof_now_ns();
    if (ya - k->pregunta_t < PREGUNTA_NS) {
        k->pregunta_ns += ya - k->pregunta_t;
    }
    k->pregunta_t = ya;
    if (k->in_dpc) {
        /* v0.20.24: un DPC que espera (DirectSound, el aviso de una voz que
         * apaga): nadie más corre mientras tanto, solo el hardware */
        uint64_t nx;
        if (kps_next_deadline(k, &nx) && nx > k->now_ns) {
            uint64_t cap = k->now_ns + 1000000u, b = k->now_ns;
            k->now_ns = nx < cap ? nx : cap;
            k->idle_ns_skipped += k->now_ns - b;
            k->spin_dpc++;
        }
        return;
    }
    int prio = k->cur >= 0 ? k->threads[k->cur].priority : -1000;
    if (k->cur >= 0) { /* v0.20.35: solo espera: sin turnos de más */
        k->threads[k->cur].hambre_ns = 0;
        k->threads[k->cur].impulso = 0;
    }
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const KThread *t = &k->threads[i];
        if (i != k->cur && t->state == KT_READY && !t->suspend && t->priority >= prio) {
            k->preg_otro++;
            return; /* otro hilo (de igual o más prioridad) puede usar el tiempo */
        }
    }
    /* los de menos prioridad no correrían mientras este espera (en el Xbox
     * tampoco); su turno de vez en cuando lo da el planificador igual */
    uint64_t next, before = k->now_ns;
    if (ceder_al_hambriento(k)) {
        return; /* v0.20.35: salvo que lleven mucho sin correr */
    }
    if (kio_async_pending()) {
        k->preg_sd++;
        /* v0.18.71: con una lectura de la SD en curso el tiempo no salta: corre
         * como el de verdad. v0.20.41: antes solo daba vueltas, y cada una
         * suma unos ns: el menú de Halo 2, que espera al vblank en un bucle y
         * lee sin parar, iba al 82 %, y el sonido se quedaba sin datos. */
        uint64_t falta = ESPERA_SD_NS;
        if (kps_next_deadline(k, &next) && next > k->now_ns && next - k->now_ns < falta) {
            falta = next - k->now_ns;
        }
        uint64_t salto = recuperar(k, falta);
        if (salto) {
            k->idle_ns_skipped += salto;
        } else if (rd8(k, K_KPCR_VA + PCR_IRQL) < 2 && otro_listo(k)) {
            k->cede = true; /* que ese rato lo use otro hilo, aunque tenga menos prioridad */
            k->cedidos++;
        } else {
            uint64_t w = kio_async_wait(k, falta);
            k->now_ns += w < falta ? w : falta;
        }
        return;
    }
    if (hw_pfifo_busy()) {
        k->preg_pb++;
        /* v0.22.10: Halo 2 termina cada cuadro esperando al vblank en un bucle
         * (12B330, la cuenta de su .data). Se le hacía esperar de verdad lo que
         * al hilo del push buffer le faltaba (~16 ms de cada cuadro), aunque no
         * esperaba al dibujo. Ahora salta al vblank y sigue con el cuadro
         * siguiente mientras el otro núcleo termina este; D3D ya se frena solo
         * (con su semáforo) si la GPU se atrasa más de un cuadro. El tope por
         * cuadro es por si la variable sí dependiera de la GPU. */
        uint32_t fl = hw_stats()->flips;
        if (fl != k->skip_flips) {
            k->skip_flips = fl;
            k->skip_busy_ns = 0;
        }
        if (!own || k->skip_busy_ns >= SKIP_BUSY_NS || !kps_next_deadline(k, &next) || next <= k->now_ns) {
            /* v0.20.26: espera de verdad: que la use otro hilo, aunque tenga menos
             * prioridad. Un turno corto, para volver pronto a este. */
            if (rd8(k, K_KPCR_VA + PCR_IRQL) < 2 && otro_listo(k)) {
                k->cede = true;
                k->cedidos++;
                return;
            }
            /* v0.18.79: el push buffer se está haciendo en su hilo (el juego
             * espera a la GPU): el tiempo corre como el de verdad */
            k->now_ns += hw_pfifo_wait(1000000u);
            return;
        }
        uint64_t cap = k->now_ns + 20000000u;
        k->now_ns = next < cap ? next : cap;
        k->skip_busy_ns += k->now_ns - before;
        k->skip_busy_total += k->now_ns - before;
        k->idle_ns_skipped += k->now_ns - before;
        return;
    }
    if (kps_next_deadline(k, &next) && next > k->now_ns) {
        uint64_t cap = k->now_ns + 20000000u;
        k->now_ns = next < cap ? next : cap;
        k->idle_ns_skipped += k->now_ns - before;
        k->preg_salto++;
        k->salto_ns += k->now_ns - before;
    }
}

/* El hilo actual corre a DISPATCH_LEVEL o más (no se cambia de hilo), pero
 * las interrupciones del hardware tienen más IRQL y sí deben atenderse: si
 * hay una, el hilo de los ISR la corre y luego se vuelve a este hilo. Sin
 * esto, un hilo que espera al GPU a DISPATCH_LEVEL (D3D) nunca dejaba correr
 * el ISR que libera la trampa del GPU. */
static bool interrupt_dpc(Kernel *k, Cpu *c)
{
    static const uint32_t f[4] = {PCR_EXCEPTION_LIST, PCR_STACK_BASE, PCR_STACK_LIMIT, PCR_CURRENT_THREAD};
    hw_tick(k);
    uint32_t lines = hw_irq_lines(k);
    uint8_t irql = rd8(k, K_KPCR_VA + PCR_IRQL);
    if (!lines || !(c->flags & F_IF)) {
        return false;
    }
    /* el DPC no es de ningún hilo: se guarda aparte, y mientras dura el ISR no
     * cuenta como DPC (lo que el ISR encole corre cuando este termine) */
    k->in_dpc = false;
    irq_start(k, lines, irql);
    if (!k->in_isr) {
        k->in_dpc = true;
        return false;
    }
    KCtx *x = &k->dpc_ctx;
    memcpy(x->r, c->r, sizeof(x->r));
    x->eip = c->eip, x->flags = c->flags, x->fpu_cw = c->fpu_cw, x->fpu_sw = c->fpu_sw, x->mxcsr = c->mxcsr, x->fp = c->fp;
    x->irql = irql;
    for (int i = 0; i < 4; i++) {
        k->dpc_pcr[i] = rd(k, K_KPCR_VA + f[i]);
    }
    k->dpc_cur = k->cur;
    k->dpc_int = true;
    k->isrs_dpc++;
    k->cur = k->isr_thread;
    k->threads[k->cur].state = KT_RUNNING;
    k->switches++;
    kps_load(k, c);
    return true;
}

/* el ISR terminó: el DPC sigue donde estaba */
static void resume_dpc(Kernel *k, Cpu *c)
{
    static const uint32_t f[4] = {PCR_EXCEPTION_LIST, PCR_STACK_BASE, PCR_STACK_LIMIT, PCR_CURRENT_THREAD};
    const KCtx *x = &k->dpc_ctx;
    memcpy(c->r, x->r, sizeof(c->r));
    c->eip = x->eip, c->flags = x->flags, c->fpu_cw = x->fpu_cw, c->fpu_sw = x->fpu_sw, c->mxcsr = x->mxcsr, c->fp = x->fp;
    wr8(k, K_KPCR_VA + PCR_IRQL, x->irql);
    for (int i = 0; i < 4; i++) {
        wr(k, K_KPCR_VA + f[i], k->dpc_pcr[i]);
    }
    k->current_thread = k->dpc_pcr[3];
    k->cur = k->dpc_cur;
    k->dpc_int = false;
    k->in_dpc = true;
}

bool kps_interrupt(Kernel *k, Cpu *c)
{
    if (k->in_dpc && !k->in_isr) {
        return interrupt_dpc(k, c);
    }
    KThread *t = cur(k);
    if (!t || t->state != KT_RUNNING || k->in_isr || k->in_dpc || k->cur == k->isr_thread) {
        return false;
    }
    kps_save(k, c);
    hw_tick(k);
    irq_dispatch(k, c);
    if (!k->in_isr) {
        return false;
    }
    t->state = KT_READY;
    k->isr_from = k->cur + 1;
    k->cur = k->isr_thread;
    k->threads[k->cur].state = KT_RUNNING;
    k->switches++;
    kps_load(k, c);
    return true;
}

bool kps_isr_return(Kernel *k, Cpu *c)
{
    if (k->isr_thread >= 0) {
        KThread *it = &k->threads[k->isr_thread];
        it->state = KT_WAITING; /* dormido hasta la próxima interrupción */
        it->nwait = 0;
        it->has_deadline = false;
        it->wait_cs = 0;
        it->wait_what = "interrupción";
        it->ctx.irql = 0;
    }
    k->in_isr = false;
    k->isrs_run++;
    if (!k->dpc_int) {
        return false;
    }
    resume_dpc(k, c);
    if (hw_irq_lines(k)) {
        interrupt_dpc(k, c); /* las otras interrupciones pendientes, antes */
    }
    return true;
}

/* HalGetInterruptVector(BusInterruptLevel, *Irql) -> vector */
static uint64_t HalGetInterruptVector(KCall *c)
{
    if (c->a[1]) {
        wr8(c->k, c->a[1], (uint8_t)(26 - c->a[0]));
    }
    return 0x30 + c->a[0];
}

/* KeInitializeInterrupt(Interrupt, ServiceRoutine, ServiceContext, Vector, Irql, InterruptMode, ShareVector) */
static uint64_t KeInitializeInterrupt(KCall *c)
{
    Kernel *k = c->k;
    wr(k, c->a[0] + KI_ROUTINE, c->a[1]);
    wr(k, c->a[0] + KI_CONTEXT, c->a[2]);
    wr(k, c->a[0] + KI_LEVEL, c->a[3] - 0x30);
    wr(k, c->a[0] + KI_IRQL, c->a[4] & 0xFF);
    wr8(k, c->a[0] + KI_CONNECTED, 0);
    wr8(k, c->a[0] + 0x11, (uint8_t)c->a[6]);
    wr8(k, c->a[0] + 0x12, (uint8_t)c->a[5]);
    return 0;
}

/* KeConnectInterrupt(Interrupt) -> BOOLEAN */
static uint64_t KeConnectInterrupt(KCall *c)
{
    Kernel *k = c->k;
    uint32_t level = rd(k, c->a[0] + KI_LEVEL);
    if (rd8(k, c->a[0] + KI_CONNECTED) || level >= 32 || k->irq_obj[level]) {
        return 0;
    }
    wr8(k, c->a[0] + KI_CONNECTED, 1);
    k->irq_obj[level] = c->a[0];
    snprintf(c->note, sizeof(c->note), "nivel %u, rutina %08X", (unsigned)level, (unsigned)rd(k, c->a[0]));
    return 1;
}

/* KeDisconnectInterrupt(Interrupt) -> BOOLEAN */
static uint64_t KeDisconnectInterrupt(KCall *c)
{
    Kernel *k = c->k;
    uint32_t level = rd(k, c->a[0] + KI_LEVEL);
    if (!rd8(k, c->a[0] + KI_CONNECTED)) {
        return 0;
    }
    wr8(k, c->a[0] + KI_CONNECTED, 0);
    if (level < 32 && k->irq_obj[level] == c->a[0]) {
        k->irq_obj[level] = 0;
    }
    return 1;
}

/* KeSynchronizeExecution(Interrupt, SynchronizeRoutine, SynchronizeContext):
 * el resultado es el de SynchronizeRoutine(SynchronizeContext). Como los ISR
 * solo corren entre turnos, basta con llamarla: se salta a ella con la
 * dirección de vuelta del que llamó. */
static uint64_t KeSynchronizeExecution(KCall *c)
{
    c->tail_eip = c->a[1];
    c->tail_arg = c->a[2];
    return 0;
}

/* ------------------------------------------------------- planificador */

/* v0.20.35: la prioridad con que compite (el de los ISR, siempre antes) */
static int yendo(const KThread *t) { return t->impulso && !t->system ? 1000 + t->priority : t->priority; }

bool kps_schedule(Kernel *k, Cpu *c, bool preempt)
{
    if (k->in_dpc) {
        return true;
    }
    KThread *t = cur(k);
    int prev = k->cur;
    bool live = !k->cpu_not_thread;
    k->cpu_not_thread = false;
    /* Tras un DPC, la CPU tiene los registros del DPC (EIP en su stub de
     * vuelta): el hilo ya se guardó antes de empezarlo. Si se guardara otra
     * vez un hilo que esperaba, al despertar seguiría en el stub (int3). */
    if (live && t && (t->state == KT_RUNNING || t->state == KT_WAITING)) {
        kps_save(k, c);
        if (t->state == KT_RUNNING) {
            t->state = KT_READY;
        }
    }
    if (k->isr_from && !k->in_isr) {
        /* un ISR interrumpió un hilo a DISPATCH_LEVEL o más: se vuelve a él
         * directo (sin DPC ni otro hilo hasta que baje el IRQL) */
        irq_dispatch(k, c); /* antes, las otras interrupciones pendientes */
        if (k->in_isr) {
            k->cur = k->isr_thread;
            k->threads[k->cur].state = KT_RUNNING;
            kps_load(k, c);
            return true;
        }
        int f = k->isr_from - 1;
        k->isr_from = 0;
        KThread *x = &k->threads[f];
        /* a DISPATCH_LEVEL o más, directo a él; si no, primero los DPC y
         * luego el de más prioridad (como siempre) */
        if (x->state == KT_READY && !x->suspend && x->ctx.irql >= 2) {
            k->cur = f;
            x->state = KT_RUNNING;
            kps_load(k, c);
            return true;
        }
    }
    uint64_t io_waited = 0;
    for (int guard = 0; guard < 100000; guard++) {
        hw_tick(k);
        timers_fire(k);
        wake(k);
        kps_update_tick(k);
        irq_dispatch(k, c);
        if (k->ndpc && !k->in_isr) {
            if (k->cede_a) { /* v0.20.35: puede ser lo que el otro esperaba */
                k->cede = false;
                k->cede_a = 0;
            }
            dpc_start(k, c);
            return true;
        }
        /* el de más prioridad; entre iguales, el siguiente al actual. Cada 8
         * cuantos, el siguiente sin mirar prioridad (que nadie se quede sin CPU). */
        bool rr = preempt && !k->in_isr && (++k->quantum_count % (cargando(k) ? 2 : 8)) == 0;
        k->turno_corto = false;
        int pick = -1;
        if (k->cede && !k->in_isr) { /* v0.20.26 */
            rr = true;
            int a = k->cede_a - 1; /* v0.20.35 */
            if (a >= 0 && k->threads[a].state == KT_READY && !k->threads[a].suspend) {
                pick = a;
                k->threads[a].hambre_ns = k->now_ns + HAMBRE_DURA_NS;
                k->hambrientos++;
            } else {
                k->turno_corto = !cargando(k);
            }
        }
        k->cede = false;
        k->cede_a = 0;
        bool dado = pick >= 0;
        for (int n = 1; n <= K_MAX_THREADS && !dado; n++) {
            int i = ((prev < 0 ? 0 : prev) + n) % K_MAX_THREADS;
            KThread *x = &k->threads[i];
            if (x->state != KT_READY || x->suspend) {
                continue;
            }
            if (pick < 0 || (!rr && yendo(x) > yendo(&k->threads[pick]))) {
                pick = i;
                if (rr) {
                    break;
                }
            }
        }
        if (pick >= 0 && !k->in_isr) {
            /* v0.20.35: quién espera turno y desde cuándo; y al que lleva
             * demasiado, un rato por delante de los demás */
            uint64_t umbral = 0;
            for (int i = 0; i < K_MAX_THREADS; i++) {
                KThread *x = &k->threads[i];
                if (i == pick || x->state != KT_READY || x->suspend || x->system) {
                    continue;
                }
                if (!x->listo_ns) {
                    x->listo_ns = k->now_ns ? k->now_ns : 1;
                    continue;
                }
                if (!umbral) {
                    umbral = jugando(k) ? HAMBRE_JUGANDO_NS : HAMBRE_NS;
                }
                if (!x->impulso && k->now_ns - x->listo_ns > umbral && x->priority < k->threads[pick].priority) {
                    x->impulso = umbral == HAMBRE_NS ? IMPULSO : IMPULSO / 2;
                    k->impulsos++;
                }
            }
            k->threads[pick].listo_ns = 0;
        }
        if (pick >= 0) {
            if (pick != prev) {
                k->switches++;
            }
            k->cur = pick;
            k->threads[pick].state = KT_RUNNING;
            kps_load(k, c);
            for (int i = 0; k->muertos && !k->in_isr && i < K_MAX_THREADS; i++) {
                entierra(k, i);
            }
            return true;
        }
        /* nadie listo: saltar al siguiente plazo */
        uint64_t next;
        bool dl = kps_next_deadline(k, &next);
        if (kio_async_pending() && io_waited < 100000000u) {
            /* v0.18.71: esperan una lectura de la SD en curso: el tiempo
             * corre como el de verdad (antes de saltar al plazo siguiente) */
            uint64_t lim = dl && next > k->now_ns ? next - k->now_ns : 2000000u;
            if (lim > 2000000u) {
                lim = 2000000u;
            }
            if (recuperar(k, lim)) {
                continue; /* v0.20.41: iba atrasado */
            }
            uint64_t w = kio_async_wait(k, lim);
            k->now_ns += dl && next > k->now_ns && w > next - k->now_ns ? next - k->now_ns : w;
            io_waited += w + 1;
            guard = 0; /* no es un bloqueo (a lo sumo 100 ms por vez) */
            continue;
        }
        if (hw_pfifo_busy() && io_waited < 100000000u) {
            /* v0.18.79: lo mismo con el push buffer en su hilo */
            uint64_t lim = dl && next > k->now_ns ? next - k->now_ns : 2000000u;
            if (lim > 2000000u) {
                lim = 2000000u;
            }
            uint64_t w = hw_pfifo_wait(lim);
            k->now_ns += dl && next > k->now_ns && w > next - k->now_ns ? next - k->now_ns : w;
            io_waited += w + 1;
            guard = 0;
            continue;
        }
        if (!dl) {
            k->cur = -1;
            return false;
        }
        if (next > k->now_ns) {
            k->now_ns = next;
        }
    }
    return false;
}

/* ------------------------------------------------------- llamadas */

/* PsCreateSystemThreadEx(*ThreadHandle, ThreadExtensionSize, KernelStackSize,
 *   TlsDataSize, *ThreadId, StartRoutine, StartContext, CreateSuspended,
 *   DebuggerThread, SystemRoutine). Con SystemRoutine el hilo arranca en
 *   SystemRoutine(StartRoutine, StartContext); si no, en StartRoutine(StartContext). */
static uint64_t PsCreateSystemThreadEx(KCall *c)
{
    Kernel *k = c->k;
    int ti = kps_thread_create(k, c->a[2], c->a[3], c->a[1]);
    if (ti < 0) {
        return ST_INSUFFICIENT_RESOURCES;
    }
    if (c->a[9]) {
        uint32_t v[3] = {K_STUB_RETURN, c->a[5], c->a[6]};
        kps_thread_start(k, ti, c->a[9], v, 3);
    } else {
        uint32_t v[2] = {K_STUB_RETURN, c->a[6]};
        kps_thread_start(k, ti, c->a[5], v, 2);
    }
    KThread *t = &k->threads[ti];
    t->start = c->a[5];
    uint32_t h = kob_handle(k, t->ethread, OB_THREAD);
    if (c->a[0]) {
        wr(k, c->a[0], h);
    }
    if (c->a[4]) {
        wr(k, c->a[4], t->id);
    }
    t->suspend = (c->a[7] & 0xFF) ? 1 : 0;
    return ST_SUCCESS;
}

/* PsTerminateSystemThread(ExitStatus) */
static uint64_t PsTerminateSystemThread(KCall *c)
{
    kps_exit(c->k, c->a[0]);
    c->ended = true;
    return 0;
}

/* NtResumeThread(Handle, *PreviousSuspendCount) */
static uint64_t NtResumeThread(KCall *c)
{
    int ti = thread_of_handle(c->k, c->a[0]);
    if (ti < 0) {
        return ST_INVALID_HANDLE;
    }
    KThread *t = &c->k->threads[ti];
    if (c->a[1]) {
        wr(c->k, c->a[1], t->suspend);
    }
    if (t->suspend) {
        t->suspend--;
    }
    return ST_SUCCESS;
}

/* NtSuspendThread(Handle, *PreviousSuspendCount) */
static uint64_t NtSuspendThread(KCall *c)
{
    int ti = thread_of_handle(c->k, c->a[0]);
    if (ti < 0) {
        return ST_INVALID_HANDLE;
    }
    KThread *t = &c->k->threads[ti];
    if (c->a[1]) {
        wr(c->k, c->a[1], t->suspend);
    }
    t->suspend++;
    if (ti == c->k->cur) {
        c->resched = true;
    }
    return ST_SUCCESS;
}

/* KeSetBasePriorityThread(Thread, Increment) -> incremento anterior */
static uint64_t KeSetBasePriorityThread(KCall *c)
{
    int ti = thread_of(c->k, c->a[0]);
    if (ti < 0) {
        return 0;
    }
    KThread *t = &c->k->threads[ti];
    int old = t->priority - DEFAULT_PRIORITY;
    int inc = (int32_t)c->a[1];
    if (inc < -2) {
        inc = -2;
    }
    if (inc > 2) {
        inc = 2;
    }
    t->priority = DEFAULT_PRIORITY + inc;
    wr8(c->k, t->ethread + KT_PRIORITY, (uint8_t)t->priority);
    c->resched = true;
    return (uint32_t)old;
}

/* KeSetPriorityThread(Thread, Priority) -> prioridad anterior */
static uint64_t KeSetPriorityThread(KCall *c)
{
    int ti = thread_of(c->k, c->a[0]);
    if (ti < 0) {
        return 0;
    }
    KThread *t = &c->k->threads[ti];
    int old = t->priority;
    t->priority = (int32_t)c->a[1];
    c->resched = true;
    return (uint32_t)old;
}

static uint64_t KeQueryBasePriorityThread(KCall *c)
{
    int ti = thread_of(c->k, c->a[0]);
    return ti < 0 ? 0 : (uint32_t)(c->k->threads[ti].priority - DEFAULT_PRIORITY);
}

static uint64_t KeGetCurrentThread(KCall *c) { return me(c->k); }

static uint64_t Zero(KCall *c)
{
    (void)c;
    return 0;
}

/* ---- APC de usuario ---- */

void kps_queue_apc(Kernel *k, int ti, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3)
{
    if (ti < 0 || !routine) {
        return;
    }
    KThread *t = &k->threads[ti];
    if (t->napc >= K_MAX_APC) {
        k->apc_lost++;
        return;
    }
    uint32_t *e = t->apc[t->napc++];
    e[0] = routine;
    e[1] = a1;
    e[2] = a2;
    e[3] = a3;
    k->apcs_queued++;
}

/* Corre el primer APC pendiente: rutina(a1, a2, a3) con la vuelta al stub,
 * en la pila libre bajo ret_esp (la del que llamó a la espera). */
static void apc_run_next(Kernel *k, Cpu *c)
{
    KThread *t = cur(k);
    uint32_t e[4];
    memcpy(e, t->apc[0], sizeof(e));
    memmove(&t->apc[0], &t->apc[1], (t->napc - 1) * sizeof(t->apc[0]));
    t->napc--;
    uint32_t esp = t->apc_ret_esp - 16;
    wr(k, esp, K_STUB_APC_RETURN);
    wr(k, esp + 4, e[1]);
    wr(k, esp + 8, e[2]);
    wr(k, esp + 12, e[3]);
    c->r[R_ESP] = esp;
    c->eip = e[0];
    k->apcs_run++;
}

void kps_apc_start(Kernel *k, Cpu *c, uint32_t ret_eip, uint32_t ret_esp)
{
    KThread *t = cur(k);
    if (!t || !t->napc) {
        c->eip = ret_eip;
        c->r[R_ESP] = ret_esp;
        c->r[R_EAX] = ST_USER_APC;
        return;
    }
    t->in_apc = true;
    t->apc_ret_eip = ret_eip;
    t->apc_ret_esp = ret_esp;
    apc_run_next(k, c);
}

void kps_apc_return(Kernel *k, Cpu *c)
{
    KThread *t = cur(k);
    if (!t) {
        return;
    }
    if (t->napc) {
        apc_run_next(k, c);
        return;
    }
    t->in_apc = false;
    c->eip = t->apc_ret_eip;
    c->r[R_ESP] = t->apc_ret_esp;
    c->r[R_EAX] = ST_USER_APC;
}

/* ¿Una espera alertable de usuario con APC pendientes? Entonces no espera:
 * corren los APC y devuelve STATUS_USER_APC. */
static bool apc_now(KCall *c, uint32_t mode, uint32_t alertable)
{
    KThread *t = cur(c->k);
    if (!alertable || mode != 1 || !t || t->in_apc || !t->napc) {
        return false;
    }
    c->apc = true;
    return true;
}

/* NtQueueApcThread(ThreadHandle, ApcRoutine, ApcArgument1, ApcArgument2, ApcArgument3) */
static uint64_t NtQueueApcThread(KCall *c)
{
    int ti = thread_of_handle(c->k, c->a[0]);
    if (ti < 0) {
        return ST_INVALID_HANDLE;
    }
    kps_queue_apc(c->k, ti, c->a[1], c->a[2], c->a[3], c->a[4]);
    return ST_SUCCESS;
}

/* v0.20.56: los mismos, por su objeto. KAPC { Type 0, ApcMode 2, Inserted 3, hilo 4,
 * lista 8, KernelRoutine 10h, RundownRoutine 14h, NormalRoutine 18h, contexto 1Ch,
 * argumentos 20h y 24h }. La KernelRoutine (que casi siempre solo libera el
 * objeto) no se llama. */
static uint64_t KeInitializeApc(KCall *c)
{
    const uint32_t p = c->a[0];
    wr(c->k, p, 18u | (c->a[5] & 1u) << 16);
    wr(c->k, p + 4, c->a[1]);
    wr(c->k, p + 0x10, c->a[2]), wr(c->k, p + 0x14, c->a[3]), wr(c->k, p + 0x18, c->a[4]);
    wr(c->k, p + 0x1C, c->a[4] ? c->a[6] : 0);
    return 0;
}
static uint64_t KeInsertQueueApc(KCall *c)
{
    const uint32_t p = c->a[0];
    int ti = thread_of(c->k, rd(c->k, p + 4));
    if (ti < 0 || c->k->threads[ti].state == KT_DEAD) {
        return 0;
    }
    wr(c->k, p + 0x20, c->a[1]), wr(c->k, p + 0x24, c->a[2]);
    if (rd(c->k, p + 0x18)) {
        kps_queue_apc(c->k, ti, rd(c->k, p + 0x18), rd(c->k, p + 0x1C), c->a[1], c->a[2]);
    }
    return 1;
}

/* NtUserIoApcDispatcher(ApcContext, IoStatusBlock, Reserved): la rutina de
 * XAPI para ReadFileEx/WriteFileEx: llama a la de la aplicación,
 * CompletionRoutine(dwErrorCode, dwNumberOfBytesTransfered, lpOverlapped). */
static uint64_t NtUserIoApcDispatcher(KCall *c)
{
    uint32_t iosb = c->a[1], st = rd(c->k, iosb);
    c->tail_eip = c->a[0];
    c->tail_n = 3;
    c->tail_args[0] = st >= 0xC0000000u ? kernel_status_to_dos(st) : 0;
    c->tail_args[1] = rd(c->k, iosb + 4);
    c->tail_args[2] = iosb; /* OVERLAPPED.Internal es el IO_STATUS_BLOCK */
    return 0;
}

/* ---- esperas ---- */

/* KeWaitForSingleObject(Object, WaitReason, WaitMode, Alertable, *Timeout) */
static uint64_t KeWaitForSingleObject(KCall *c)
{
    if (apc_now(c, c->a[2], c->a[3])) {
        return ST_USER_APC;
    }
    return wait_begin(c, &c->a[0], 1, false, c->a[4], 0, "KeWaitForSingleObject");
}

/* KeWaitForMultipleObjects(Count, Object[], WaitType, WaitReason, WaitMode, Alertable,
 *   *Timeout, WaitBlockArray) */
static uint64_t KeWaitForMultipleObjects(KCall *c)
{
    uint32_t n = c->a[0], objs[K_MAX_WAIT];
    if (!n || n > K_MAX_WAIT) {
        return ST_INVALID_PARAMETER;
    }
    if (apc_now(c, c->a[4], c->a[5])) {
        return ST_USER_APC;
    }
    for (uint32_t i = 0; i < n; i++) {
        objs[i] = rd(c->k, c->a[1] + 4 * i);
    }
    return wait_begin(c, objs, n, c->a[2] == WAIT_ALL, c->a[6], 0, "KeWaitForMultipleObjects");
}

static bool handle_obj(Kernel *k, uint32_t h, uint32_t *o)
{
    if (h == NT_CURRENT_THREAD) {
        *o = me(k);
        return *o != 0;
    }
    ObType t;
    *o = kob_lookup(k, h, &t);
    if (*o && t == OB_FILE) {
        *o += K_FO_EVENT; /* esperar un archivo es esperar su E/S */
    }
    return *o != 0;
}

/* NtWaitForSingleObject(Handle, Alertable, *Timeout) */
static uint64_t NtWaitForSingleObject(KCall *c)
{
    uint32_t o;
    if (!handle_obj(c->k, c->a[0], &o)) {
        return ST_INVALID_HANDLE;
    }
    if (apc_now(c, 1, c->a[1])) {
        return ST_USER_APC;
    }
    return wait_begin(c, &o, 1, false, c->a[2], 0, "NtWaitForSingleObject");
}

/* NtWaitForSingleObjectEx(Handle, WaitMode, Alertable, *Timeout) */
static uint64_t NtWaitForSingleObjectEx(KCall *c)
{
    uint32_t o;
    if (!handle_obj(c->k, c->a[0], &o)) {
        return ST_INVALID_HANDLE;
    }
    if (apc_now(c, c->a[1], c->a[2])) {
        return ST_USER_APC;
    }
    return wait_begin(c, &o, 1, false, c->a[3], 0, "NtWaitForSingleObjectEx");
}

/* NtWaitForMultipleObjectsEx(Count, Handles[], WaitType, WaitMode, Alertable, *Timeout) */
static uint64_t NtWaitForMultipleObjectsEx(KCall *c)
{
    uint32_t n = c->a[0], objs[K_MAX_WAIT];
    if (!n || n > K_MAX_WAIT) {
        return ST_INVALID_PARAMETER;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!handle_obj(c->k, rd(c->k, c->a[1] + 4 * i), &objs[i])) {
            return ST_INVALID_HANDLE;
        }
    }
    if (apc_now(c, c->a[3], c->a[4])) {
        return ST_USER_APC;
    }
    return wait_begin(c, objs, n, c->a[2] == WAIT_ALL, c->a[5], 0, "NtWaitForMultipleObjectsEx");
}

/* NtSignalAndWaitForSingleObjectEx(SignalHandle, WaitHandle, WaitMode, Alertable, *Timeout) */
static uint64_t NtSignalAndWaitForSingleObjectEx(KCall *c)
{
    Kernel *k = c->k;
    uint32_t so, wo;
    if (!handle_obj(k, c->a[0], &so) || !handle_obj(k, c->a[1], &wo)) {
        return ST_INVALID_HANDLE;
    }
    uint8_t type = rd8(k, so + DH_TYPE);
    int32_t s = (int32_t)rd(k, so + DH_SIGNAL);
    if (type == T_SEMAPHORE) {
        wr(k, so + DH_SIGNAL, (uint32_t)(s + 1));
    } else if (type == T_MUTANT) {
        wr(k, so + DH_SIGNAL, (uint32_t)(s + 1));
        if (s + 1 > 0) {
            wr(k, so + MUT_OWNER, 0);
        }
    } else {
        wr(k, so + DH_SIGNAL, 1);
    }
    kps_signaled(c);
    if (apc_now(c, c->a[2], c->a[3])) {
        return ST_USER_APC;
    }
    return wait_begin(c, &wo, 1, false, c->a[4], 0, "NtSignalAndWaitForSingleObjectEx");
}

bool kps_can_block(const Kernel *k)
{
    return k->cur >= 0 && !k->in_dpc && !k->in_isr && !k->held && vm_host(k->vm, K_KPCR_VA) && vm_host(k->vm, K_KPCR_VA)[0x24] == 0;
}

uint64_t kps_wait_one(KCall *c, uint32_t object, const char *what)
{
    return wait_begin(c, &object, 1, false, 0, 0, what);
}

/* NtSetSystemTime(SystemTime, PreviousTime) */
static uint64_t NtSetSystemTime(KCall *c)
{
    uint64_t old = system_time(c->k);
    if (c->a[1]) {
        wr(c->k, c->a[1], (uint32_t)old);
        wr(c->k, c->a[1] + 4, (uint32_t)(old >> 32));
    }
    if (c->a[0]) {
        c->k->time_offset += (int64_t)(rd64(c->k, c->a[0]) - old);
    }
    return ST_SUCCESS;
}

/* KeDelayExecutionThread(WaitMode, Alertable, *Interval) */
static uint64_t KeDelayExecutionThread(KCall *c)
{
    if (apc_now(c, c->a[0], c->a[1])) {
        return ST_USER_APC;
    }
    return wait_begin(c, NULL, 0, false, c->a[2], 0, "KeDelayExecutionThread");
}

/* NtYieldExecution() */
static uint64_t NtYieldExecution(KCall *c)
{
    c->resched = true;
    ceder_al_hambriento(c->k);
    return ST_SUCCESS;
}

/* ---- objetos del despachador (Ke) ---- */

static void header(Kernel *k, uint32_t o, uint8_t type, uint8_t size, int32_t signal)
{
    wr8(k, o + DH_TYPE, type);
    wr8(k, o + 1, 0);
    wr8(k, o + 2, size);
    wr8(k, o + DH_INSERTED, 0);
    wr(k, o + DH_SIGNAL, (uint32_t)signal);
    list_init(k, o + DH_WAIT);
}

/* KeInitializeEvent(Event, Type, State) */
static uint64_t KeInitializeEvent(KCall *c)
{
    header(c->k, c->a[0], (uint8_t)(c->a[1] ? T_EVENT_SYNC : T_EVENT_NOTIFY), 4, (c->a[2] & 0xFF) ? 1 : 0);
    return 0;
}

/* KePulseEvent(Event, Increment, Wait) -> previo: despierta a los que esperan y queda en 0 */
static uint64_t KePulseEvent(KCall *c)
{
    int32_t prev = (int32_t)rd(c->k, c->a[0] + DH_SIGNAL);
    wr(c->k, c->a[0] + DH_SIGNAL, 1);
    kps_signaled(c);
    wr(c->k, c->a[0] + DH_SIGNAL, 0);
    return (uint32_t)prev;
}

/* KeInitializeSemaphore(Semaphore, Count, Limit) */
static uint64_t KeInitializeSemaphore(KCall *c)
{
    header(c->k, c->a[0], T_SEMAPHORE, 5, (int32_t)c->a[1]);
    wr(c->k, c->a[0] + SEM_LIMIT, c->a[2]);
    return 0;
}

/* KeReleaseSemaphore(Semaphore, Increment, Adjustment, Wait) -> cuenta previa */
static uint64_t KeReleaseSemaphore(KCall *c)
{
    int32_t prev = (int32_t)rd(c->k, c->a[0] + DH_SIGNAL);
    wr(c->k, c->a[0] + DH_SIGNAL, (uint32_t)(prev + (int32_t)c->a[2]));
    kps_signaled(c);
    return (uint32_t)prev;
}

/* KeInitializeMutant(Mutant, InitialOwner) */
static uint64_t KeInitializeMutant(KCall *c)
{
    bool owned = (c->a[1] & 0xFF) != 0;
    header(c->k, c->a[0], T_MUTANT, 8, owned ? 0 : 1);
    list_init(c->k, c->a[0] + 0x10);
    wr(c->k, c->a[0] + MUT_OWNER, owned ? me(c->k) : 0);
    wr8(c->k, c->a[0] + 0x1C, 0);
    return 0;
}

/* KeReleaseMutant(Mutant, Increment, Abandoned, Wait) -> estado previo */
static uint64_t KeReleaseMutant(KCall *c)
{
    int32_t prev = (int32_t)rd(c->k, c->a[0] + DH_SIGNAL);
    wr(c->k, c->a[0] + DH_SIGNAL, (uint32_t)(prev + 1));
    if (prev + 1 > 0) {
        wr(c->k, c->a[0] + MUT_OWNER, 0);
        kps_signaled(c);
    }
    return (uint32_t)prev;
}

/* ---- v0.20.37: excepciones ----
 * Lo hace el código x86 de tools/excepciones.s: llama a los manejadores del
 * juego, que muchas veces no vuelven. Aquí solo se anota cuál fue. Unreal
 * Championship 2 las usa al cargar una partida: si un objeto no está, lanza el
 * mensaje, lo atrapa más arriba y sigue sin él. */

/* RtlRaiseException(ExceptionRecord) */
static uint64_t RtlRaiseException(KCall *c)
{
    Kernel *k = c->k;
    uint32_t rec = c->a[0];
    c->sigue_en = K_EXCEPCIONES + EXC_LANZA;
    if (!vm_host(k->vm, rec) || !vm_host(k->vm, rec + 0x1F)) {
        return 0;
    }
    uint32_t code = rd(k, rec);
    int n = snprintf(k->excepcion, sizeof(k->excepcion), "%08X", (unsigned)code);
    if (code == 0xE06D7363u && rd(k, rec + 0x10) >= 3) { /* throw de C++: si lo que lanzó es un texto, el texto */
        uint32_t obj = rd(k, rec + 0x18), txt = vm_host(k->vm, obj) && vm_host(k->vm, obj + 3) ? rd(k, obj) : 0;
        n += snprintf(k->excepcion + n, sizeof(k->excepcion) - (size_t)n, " (C++) ");
        for (int i = n; i + 1 < (int)sizeof(k->excepcion) && vm_host(k->vm, txt + (uint32_t)(i - n)); i++) {
            uint8_t ch = rd8(k, txt + (uint32_t)(i - n));
            if (ch < 32 || ch > 126) {
                break;
            }
            k->excepcion[i] = (char)ch;
            k->excepcion[i + 1] = 0;
        }
    }
    snprintf(c->note, sizeof(c->note), "%.60s", k->excepcion);
    k->excepciones++;
    return 0;
}

/* RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue) */
static uint64_t RtlUnwind(KCall *c)
{
    c->sigue_en = K_EXCEPCIONES + EXC_DESHACE;
    return 0;
}

/* ---- secciones críticas ---- */

/* RtlInitializeCriticalSection(CriticalSection) */
static uint64_t RtlInitializeCriticalSection(KCall *c)
{
    header(c->k, c->a[0], T_EVENT_SYNC, 4, 0);
    wr(c->k, c->a[0] + CS_LOCK, 0xFFFFFFFFu);
    wr(c->k, c->a[0] + CS_REC, 0);
    wr(c->k, c->a[0] + CS_OWNER, 0);
    return 0;
}

/* RtlEnterCriticalSection(CriticalSection) */
static uint64_t RtlEnterCriticalSection(KCall *c)
{
    Kernel *k = c->k;
    uint32_t cs = c->a[0], m = me(k);
    int32_t lock = (int32_t)rd(k, cs + CS_LOCK) + 1;
    if (k->cs_ya) { /* v0.20.49: ya contada */
        k->cs_ya = false;
        lock = 1;
    } else {
        wr(k, cs + CS_LOCK, (uint32_t)lock);
    }
    if (lock == 0) {
        wr(k, cs + CS_OWNER, m);
        wr(k, cs + CS_REC, 1);
    } else if (rd(k, cs + CS_OWNER) == m) {
        wr(k, cs + CS_REC, rd(k, cs + CS_REC) + 1);
    } else {
        /* el evento del principio de la sección: quien la suelte lo señala */
        if (signaled(k, cs, m)) {
            satisfy(k, cs, m);
            wr(k, cs + CS_OWNER, m);
            wr(k, cs + CS_REC, 1);
        } else {
            wait_begin(c, NULL, 0, false, 0, cs, "RtlEnterCriticalSection");
        }
    }
    return 0;
}

/* RtlLeaveCriticalSection(CriticalSection) */
static uint64_t RtlLeaveCriticalSection(KCall *c)
{
    Kernel *k = c->k;
    uint32_t cs = c->a[0];
    if (k->cs_ya) { /* v0.20.49: ya soltada; falta avisar */
        k->cs_ya = false;
        wr(k, cs + DH_SIGNAL, 1);
        kps_signaled(c);
        return 0;
    }
    uint32_t rec = rd(k, cs + CS_REC) - 1;
    wr(k, cs + CS_REC, rec);
    int32_t lock = (int32_t)rd(k, cs + CS_LOCK) - 1;
    wr(k, cs + CS_LOCK, (uint32_t)lock);
    if (rec) {
        return 0;
    }
    wr(k, cs + CS_OWNER, 0);
    if (lock >= 0) {
        wr(k, cs + DH_SIGNAL, 1); /* uno que espera la toma */
        kps_signaled(c);
    }
    return 0;
}

/* RtlTryEnterCriticalSection(CriticalSection) -> BOOLEAN */
static uint64_t RtlTryEnterCriticalSection(KCall *c)
{
    Kernel *k = c->k;
    uint32_t cs = c->a[0], m = me(k);
    if ((int32_t)rd(k, cs + CS_LOCK) == -1) {
        wr(k, cs + CS_LOCK, 0);
        wr(k, cs + CS_OWNER, m);
        wr(k, cs + CS_REC, 1);
        return 1;
    }
    if (rd(k, cs + CS_OWNER) == m) {
        wr(k, cs + CS_LOCK, rd(k, cs + CS_LOCK) + 1);
        wr(k, cs + CS_REC, rd(k, cs + CS_REC) + 1);
        return 1;
    }
    return 0;
}

/* ---- IRQL ---- */

static uint64_t KfRaiseIrql(KCall *c) /* fastcall: CL = NewIrql */
{
    uint8_t old = rd8(c->k, K_KPCR_VA + PCR_IRQL);
    wr8(c->k, K_KPCR_VA + PCR_IRQL, (uint8_t)c->a[0]);
    return old;
}

/* v0.20.7: al bajar de DISPATCH_LEVEL corren los DPC en cola y, si el turno
 * ya había vencido, otro hilo. Antes solo se miraba al final del turno: un
 * bucle que lo agotaba siempre con el IRQL alto (el XNet del update.xbe de
 * Halo 2: sube, llama al kernel, baja) dejaba sin CPU a todo lo demás. */
static void irql_lowered(Kernel *k, uint8_t old, uint8_t now)
{
    if (old >= 2 && now < 2 && (k->held || k->ndpc) && !k->in_isr && !k->in_dpc) {
        k->lower_now = true;
        k->irq_kick = 1; /* cpu_run vuelve en el próximo bloque */
    }
}

static uint64_t KfLowerIrql(KCall *c)
{
    uint8_t old = rd8(c->k, K_KPCR_VA + PCR_IRQL);
    wr8(c->k, K_KPCR_VA + PCR_IRQL, (uint8_t)c->a[0]);
    irql_lowered(c->k, old, (uint8_t)c->a[0]);
    return 0;
}

static uint64_t KeRaiseIrqlToDpcLevel(KCall *c)
{
    uint8_t old = rd8(c->k, K_KPCR_VA + PCR_IRQL);
    wr8(c->k, K_KPCR_VA + PCR_IRQL, 2);
    return old;
}

static uint64_t KeRaiseIrqlToSynchLevel(KCall *c)
{
    uint8_t old = rd8(c->k, K_KPCR_VA + PCR_IRQL);
    wr8(c->k, K_KPCR_VA + PCR_IRQL, 0x1C);
    return old;
}

static uint64_t KeGetCurrentIrql(KCall *c) { return rd8(c->k, K_KPCR_VA + PCR_IRQL); }

/* v0.22.14: las de prioridad y las secciones críticas sin disputa (en un
 * combate de Halo 2, unas 8000 por segundo) se contestan sin salir del JIT;
 * hacen lo mismo que las de arriba. false: que vaya la normal. */
bool kps_fast_call(Kernel *k, Cpu *c, unsigned ord, uint32_t *ret, uint32_t *pop)
{
    uint8_t *irql = vm_host(k->vm, K_KPCR_VA + PCR_IRQL);
    if (!irql) {
        return false;
    }
    *ret = 0;
    *pop = 0;
    switch (ord) {
    case 160: /* KfRaiseIrql (CL) */
        *ret = *irql;
        *irql = (uint8_t)c->r[R_ECX];
        return true;
    case 161: { /* KfLowerIrql (CL) */
        uint8_t old = *irql;
        *irql = (uint8_t)c->r[R_ECX];
        irql_lowered(k, old, *irql);
        return true;
    }
    case 129: /* KeRaiseIrqlToDpcLevel */
        *ret = *irql;
        *irql = 2;
        return true;
    case 277:
    case 294: { /* RtlEnter / RtlLeaveCriticalSection */
        uint32_t cs = vm_rd32(k->vm, c->r[R_ESP] + 4), m = me(k);
        if (!vm_host(k->vm, cs) || !vm_host(k->vm, cs + CS_OWNER + 3)) {
            return false;
        }
        int32_t lock = (int32_t)rd(k, cs + CS_LOCK);
        uint32_t rec = rd(k, cs + CS_REC);
        if (ord == 277) {
            if (lock + 1 == 0) {
                wr(k, cs + CS_OWNER, m);
                rec = 0;
            } else if (rd(k, cs + CS_OWNER) != m) {
                return false; /* la tiene otro: hay que esperar */
            }
            wr(k, cs + CS_LOCK, (uint32_t)(lock + 1));
            wr(k, cs + CS_REC, rec + 1);
        } else {
            if (rec == 1 && lock - 1 >= 0) {
                return false; /* otro la espera: hay que despertarlo */
            }
            wr(k, cs + CS_REC, rec - 1);
            wr(k, cs + CS_LOCK, (uint32_t)(lock - 1));
            if (rec == 1) {
                wr(k, cs + CS_OWNER, 0);
            }
        }
        *pop = 4;
        return true;
    }
    default:
        return false;
    }
}

/* ---- Interlocked (fastcall) ---- */

static uint64_t InterlockedIncrement(KCall *c)
{
    uint32_t v = rd(c->k, c->a[0]) + 1;
    wr(c->k, c->a[0], v);
    return v;
}
static uint64_t InterlockedDecrement(KCall *c)
{
    uint32_t v = rd(c->k, c->a[0]) - 1;
    wr(c->k, c->a[0], v);
    return v;
}
static uint64_t InterlockedExchange(KCall *c)
{
    uint32_t old = rd(c->k, c->a[0]);
    wr(c->k, c->a[0], c->a[1]);
    return old;
}
static uint64_t InterlockedExchangeAdd(KCall *c)
{
    uint32_t old = rd(c->k, c->a[0]);
    wr(c->k, c->a[0], old + c->a[1]);
    return old;
}
/* InterlockedCompareExchange(Destination, Exchange, Comparand) */
static uint64_t InterlockedCompareExchange(KCall *c)
{
    uint32_t old = rd(c->k, c->a[0]);
    if (old == c->a[2]) {
        wr(c->k, c->a[0], c->a[1]);
    }
    return old;
}

/* ---- temporizadores y DPC ---- */

static uint64_t set_timer(KCall *c, uint32_t timer, uint64_t due, uint32_t period_ms, uint32_t dpc)
{
    Kernel *k = c->k;
    bool was = timer_cancel(k, timer);
    if (k->ntimers >= K_MAX_TIMERS) {
        return was;
    }
    int64_t v = (int64_t)due;
    uint64_t at;
    if (v < 0) {
        at = k->now_ns + (uint64_t)(-v) * 100u;
    } else {
        uint64_t st = system_time(k);
        at = k->now_ns + ((uint64_t)v > st ? ((uint64_t)v - st) * 100u : 0);
    }
    k->timers[k->ntimers++] = (KTimerRec){timer, dpc, at, (uint64_t)period_ms * 1000000u};
    wr(k, timer + DH_SIGNAL, 0);
    wr8(k, timer + DH_INSERTED, 1);
    wr(k, timer + TMR_DUE, (uint32_t)due);
    wr(k, timer + TMR_DUE + 4, (uint32_t)(due >> 32));
    wr(k, timer + TMR_DPC, dpc);
    wr(k, timer + TMR_PERIOD, period_ms);
    return was;
}

/* KeSetTimer(Timer, DueTime (por valor), Dpc) */
static uint64_t KeSetTimer(KCall *c)
{
    return set_timer(c, c->a[0], (uint64_t)c->a[1] | ((uint64_t)c->a[2] << 32), 0, c->a[3]);
}

/* KeSetTimerEx(Timer, DueTime (por valor), Period (ms), Dpc) */
static uint64_t KeSetTimerEx(KCall *c)
{
    return set_timer(c, c->a[0], (uint64_t)c->a[1] | ((uint64_t)c->a[2] << 32), c->a[3], c->a[4]);
}

/* KeCancelTimer(Timer) -> estaba puesto */
static uint64_t KeCancelTimer(KCall *c) { return timer_cancel(c->k, c->a[0]); }

/* v0.18.87: los temporizadores con handle (NtCreateTimer en kob.c) */
static uint32_t timer_of_handle(Kernel *k, uint32_t h)
{
    ObType t;
    uint32_t o = kob_lookup(k, h, &t);
    return o && t == OB_TIMER ? o : 0;
}
/* NtSetTimerEx(Handle, *DueTime, ApcRoutine, ApcMode, ApcContext, Resume, Period, *PreviousState).
 * Sin la rutina APC (quien espera el handle sí despierta). */
static uint64_t NtSetTimerEx(KCall *c)
{
    uint32_t t = timer_of_handle(c->k, c->a[0]);
    if (!t) {
        return ST_INVALID_HANDLE;
    }
    if ((int32_t)c->a[6] < 0) {
        return ST_INVALID_PARAMETER;
    }
    uint64_t due = rd(c->k, c->a[1]) | (uint64_t)rd(c->k, c->a[1] + 4) << 32;
    uint64_t was = set_timer(c, t, due, c->a[6], 0);
    if (c->a[7]) {
        wr8(c->k, c->a[7], (uint8_t)was);
    }
    return ST_SUCCESS;
}
/* NtCancelTimer(Handle, *CurrentState) */
static uint64_t NtCancelTimer(KCall *c)
{
    uint32_t t = timer_of_handle(c->k, c->a[0]);
    if (!t) {
        return ST_INVALID_HANDLE;
    }
    bool was = timer_cancel(c->k, t);
    wr8(c->k, t + DH_INSERTED, 0);
    if (c->a[1]) {
        wr8(c->k, c->a[1], (uint8_t)!was); /* TRUE si ya no estaba puesto */
    }
    return ST_SUCCESS;
}
/* NtQueryTimer(Handle, *{ RemainingTime (64), TimerState }) */
static uint64_t NtQueryTimer(KCall *c)
{
    uint32_t t = timer_of_handle(c->k, c->a[0]);
    if (!t) {
        return ST_INVALID_HANDLE;
    }
    int i = timer_find(c->k, t);
    int64_t left = i >= 0 && c->k->timers[i].due_ns > c->k->now_ns
                       ? (int64_t)((c->k->timers[i].due_ns - c->k->now_ns) / 100u)
                       : 0;
    wr(c->k, c->a[1], (uint32_t)left);
    wr(c->k, c->a[1] + 4, (uint32_t)((uint64_t)left >> 32));
    wr(c->k, c->a[1] + 8, (int32_t)rd(c->k, t + DH_SIGNAL) > 0);
    return ST_SUCCESS;
}

/* v0.18.87: KeSuspendThread / KeResumeThread(Thread) -> la cuenta de antes */
static uint64_t KeSuspendThread(KCall *c)
{
    int ti = thread_of(c->k, c->a[0]);
    if (ti < 0) {
        return 0;
    }
    uint32_t prev = c->k->threads[ti].suspend++;
    if (ti == c->k->cur) {
        c->resched = true;
    }
    return prev;
}
static uint64_t KeResumeThread(KCall *c)
{
    int ti = thread_of(c->k, c->a[0]);
    if (ti < 0) {
        return 0;
    }
    uint32_t prev = c->k->threads[ti].suspend;
    if (prev) {
        c->k->threads[ti].suspend--;
    }
    return prev;
}

/* KeInsertQueueDpc(Dpc, SystemArgument1, SystemArgument2) -> BOOLEAN */
static uint64_t KeInsertQueueDpc(KCall *c) { return dpc_queue(c->k, c->a[0], c->a[1], c->a[2]); }

/* KeRemoveQueueDpc(Dpc) -> BOOLEAN */
static uint64_t KeRemoveQueueDpc(KCall *c) { return dpc_remove(c->k, c->a[0]); }

static uint64_t KeIsExecutingDpc(KCall *c) { return c->k->in_dpc; }

/* ---- tiempo ---- */

/* KeQuerySystemTime(*CurrentTime) */
static uint64_t KeQuerySystemTime(KCall *c)
{
    uint64_t t = system_time(c->k);
    wr(c->k, c->a[0], (uint32_t)t);
    wr(c->k, c->a[0] + 4, (uint32_t)(t >> 32));
    return 0;
}

/* KeQueryInterruptTime() -> 100 ns desde el arranque */
static uint64_t KeQueryInterruptTime(KCall *c) { return c->k->now_ns / 100; }

/* KeQueryPerformanceCounter() */
static uint64_t KeQueryPerformanceCounter(KCall *c)
{
    return (uint64_t)((unsigned __int128)c->k->now_ns * PERF_FREQUENCY / 1000000000u);
}

static uint64_t KeQueryPerformanceFrequency(KCall *c)
{
    (void)c;
    return PERF_FREQUENCY;
}

/* KeTickCount es un dato; NtQueryTimerResolution etc. no hacen falta aún. */

void kps_register(Kernel *k)
{
    k->isr_thread = -1;
    time_t now = time(NULL);
    if (now > 1000000000) { /* el reloj real: las partidas guardadas llevan fecha */
        k->boot_filetime = ((uint64_t)now + 11644473600ull) * 10000000ull;
    }
    kernel_impl(k, "PsCreateSystemThreadEx", PsCreateSystemThreadEx);
    kernel_impl(k, "PsTerminateSystemThread", PsTerminateSystemThread);
    kernel_impl(k, "NtResumeThread", NtResumeThread);
    kernel_impl(k, "NtSuspendThread", NtSuspendThread);
    kernel_impl(k, "NtSetTimerEx", NtSetTimerEx);
    kernel_impl(k, "NtCancelTimer", NtCancelTimer);
    kernel_impl(k, "NtQueryTimer", NtQueryTimer);
    kernel_impl(k, "KeSuspendThread", KeSuspendThread);
    kernel_impl(k, "KeResumeThread", KeResumeThread);
    /* v0.18.87: las "AndRegion" además apagan los APC del kernel (aquí no hay) */
    kernel_impl(k, "RtlEnterCriticalSectionAndRegion", RtlEnterCriticalSection);
    kernel_impl(k, "RtlLeaveCriticalSectionAndRegion", RtlLeaveCriticalSection);
    kernel_impl(k, "KeSetBasePriorityThread", KeSetBasePriorityThread);
    kernel_impl(k, "KeSetPriorityThread", KeSetPriorityThread);
    kernel_impl(k, "KeQueryBasePriorityThread", KeQueryBasePriorityThread);
    kernel_impl(k, "KeGetCurrentThread", KeGetCurrentThread);
    kernel_impl(k, "KeSetDisableBoostThread", Zero);
    kernel_impl(k, "KeBoostPriorityThread", Zero);
    kernel_impl(k, "KeEnterCriticalRegion", Zero);
    kernel_impl(k, "KeLeaveCriticalRegion", Zero);
    kernel_impl(k, "KeSaveFloatingPointState", Zero);
    kernel_impl(k, "KeRestoreFloatingPointState", Zero);
    kernel_impl(k, "KeStallExecutionProcessor", Zero);
    kernel_impl(k, "KeWaitForSingleObject", KeWaitForSingleObject);
    kernel_impl(k, "KeWaitForMultipleObjects", KeWaitForMultipleObjects);
    kernel_impl(k, "NtWaitForSingleObject", NtWaitForSingleObject);
    kernel_impl(k, "NtWaitForSingleObjectEx", NtWaitForSingleObjectEx);
    kernel_impl(k, "NtWaitForMultipleObjectsEx", NtWaitForMultipleObjectsEx);
    kernel_impl(k, "NtSignalAndWaitForSingleObjectEx", NtSignalAndWaitForSingleObjectEx);
    kernel_impl(k, "KeDelayExecutionThread", KeDelayExecutionThread);
    kernel_impl(k, "NtYieldExecution", NtYieldExecution);
    kernel_impl(k, "KeInitializeEvent", KeInitializeEvent);
    kernel_impl(k, "KePulseEvent", KePulseEvent);
    kernel_impl(k, "KeInitializeSemaphore", KeInitializeSemaphore);
    kernel_impl(k, "NtQueueApcThread", NtQueueApcThread);
    kernel_impl(k, "KeInitializeApc", KeInitializeApc);
    kernel_impl(k, "KeInsertQueueApc", KeInsertQueueApc);
    kernel_impl(k, "NtUserIoApcDispatcher", NtUserIoApcDispatcher);
    kernel_impl(k, "KeReleaseSemaphore", KeReleaseSemaphore);
    kernel_impl(k, "KeInitializeMutant", KeInitializeMutant);
    kernel_impl(k, "KeReleaseMutant", KeReleaseMutant);
    kernel_impl(k, "RtlRaiseException", RtlRaiseException);
    kernel_impl(k, "RtlUnwind", RtlUnwind);
    kernel_impl(k, "RtlInitializeCriticalSection", RtlInitializeCriticalSection);
    kernel_impl(k, "RtlEnterCriticalSection", RtlEnterCriticalSection);
    kernel_impl(k, "RtlLeaveCriticalSection", RtlLeaveCriticalSection);
    kernel_impl(k, "RtlTryEnterCriticalSection", RtlTryEnterCriticalSection);
    kernel_impl(k, "KfRaiseIrql", KfRaiseIrql);
    kernel_impl(k, "KfLowerIrql", KfLowerIrql);
    kernel_impl(k, "KeRaiseIrqlToDpcLevel", KeRaiseIrqlToDpcLevel);
    kernel_impl(k, "KeRaiseIrqlToSynchLevel", KeRaiseIrqlToSynchLevel);
    kernel_impl(k, "KeGetCurrentIrql", KeGetCurrentIrql);
    kernel_impl(k, "InterlockedIncrement", InterlockedIncrement);
    kernel_impl(k, "InterlockedDecrement", InterlockedDecrement);
    kernel_impl(k, "InterlockedExchange", InterlockedExchange);
    kernel_impl(k, "InterlockedExchangeAdd", InterlockedExchangeAdd);
    kernel_impl(k, "InterlockedCompareExchange", InterlockedCompareExchange);
    kernel_impl(k, "KeSetTimer", KeSetTimer);
    kernel_impl(k, "KeSetTimerEx", KeSetTimerEx);
    kernel_impl(k, "KeCancelTimer", KeCancelTimer);
    kernel_impl(k, "KeInsertQueueDpc", KeInsertQueueDpc);
    kernel_impl(k, "KeRemoveQueueDpc", KeRemoveQueueDpc);
    kernel_impl(k, "KeIsExecutingDpc", KeIsExecutingDpc);
    kernel_impl(k, "KeQuerySystemTime", KeQuerySystemTime);
    kernel_impl(k, "NtSetSystemTime", NtSetSystemTime);
    kernel_impl(k, "KeQueryInterruptTime", KeQueryInterruptTime);
    kernel_impl(k, "KeQueryPerformanceCounter", KeQueryPerformanceCounter);
    kernel_impl(k, "KeQueryPerformanceFrequency", KeQueryPerformanceFrequency);
    kernel_impl(k, "HalGetInterruptVector", HalGetInterruptVector);
    kernel_impl(k, "KeInitializeInterrupt", KeInitializeInterrupt);
    kernel_impl(k, "KeConnectInterrupt", KeConnectInterrupt);
    kernel_impl(k, "KeDisconnectInterrupt", KeDisconnectInterrupt);
    kernel_impl(k, "KeSynchronizeExecution", KeSynchronizeExecution);
}
