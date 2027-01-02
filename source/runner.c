/*
 * XboxNX — ejecución del juego en el intérprete, con varios hilos (etapa 3b).
 */
#include "runner.h"
#include "idioma.h"
#include "prof.h"

#include "hw.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apu/apu.h"
#include "halo2_vigia.inc"
#include "xmv_color.inc" /* v0.20.43 */

static bool kernel_fast(Cpu *c, unsigned ord);

/* Pila del hilo de arranque */
#define MAIN_STACK_SIZE  (256u * 1024u)
#define QUANTUM          2000000u   /* instrucciones por turno (~2 ms virtuales) */
#define QUANTUM_CEDIDO   200000u    /* v0.20.26: el de quien aprovecha una espera de otro */
#define KCALL_COST_INSTR 1500u      /* v0.18.95: lo que cuesta una llamada al kernel, en instrucciones (v0.18.96: 600 -> 1500, ~2 us del Xbox) */

unsigned runner_log_len(const Runner *r)
{
    unsigned cap = RUN_LOG_HEAD + RUN_LOG_TAIL;
    return r->ncalls < cap ? r->ncalls : cap;
}

const KCallRec *runner_log_at(const Runner *r, unsigned j, unsigned *number)
{
    unsigned len = runner_log_len(r);
    if (j >= len) {
        return NULL;
    }
    if (j < RUN_LOG_HEAD) {
        *number = j;
        return &r->head[j];
    }
    unsigned n = r->ncalls - (len - j);
    *number = n;
    return &r->tail[(n - RUN_LOG_HEAD) % RUN_LOG_TAIL];
}

static KCallRec *log_new(Runner *r)
{
    unsigned n = r->ncalls++;
    KCallRec *rec = n < RUN_LOG_HEAD ? &r->head[n] : &r->tail[(n - RUN_LOG_HEAD) % RUN_LOG_TAIL];
    memset(rec, 0, sizeof(*rec));
    return rec;
}

/* v0.20.43: código del juego recién cargado, al arrancar o después (XeLoadSection):
 * la función de los videos puede estar en una sección que se carga más tarde. */
static void seccion_lista(Kernel *k, uint32_t va, uint32_t n)
{
    k->video_color |= xmv_color_poner(k->vm, va, n) != 0;
}

bool runner_boot(Runner *r, Vm *vm, Kernel *k, const LoadReport *load)
{
    cpu_free(&r->cpu); /* los bloques de la ejecución anterior */
    memset(r, 0, sizeof(*r));
    r->k = k;
    r->entry = load->entry;
    uint32_t size = MAIN_STACK_SIZE;
    if (load->stack_commit > size) {
        size = (load->stack_commit + VM_PAGE - 1) & ~(VM_PAGE - 1);
    }
    int ti = kps_thread_create(k, size, 0, 0);
    if (ti < 0) {
        snprintf(r->end, sizeof(r->end), TR("Sin memoria para el hilo de arranque"));
        r->state = RUN_SYSTEM_STOP;
        return false;
    }
    uint32_t v[1] = {K_STUB_RETURN};
    kps_thread_start(k, ti, load->entry, v, 1);
    KThread *t = &k->threads[ti];
    r->stack_base = t->stack_base;
    r->stack_limit = t->stack_limit;

    /* KPCR en fs: NT_TIB, SelfPcr, Prcb, Irql */
    uint32_t pcr = K_KPCR_VA;
    vm_wr32(vm, pcr + 0x00, 0xFFFFFFFFu);
    vm_wr32(vm, pcr + 0x1C, pcr);
    vm_wr32(vm, pcr + 0x20, pcr + 0x28);
    *vm_host(vm, pcr + 0x24) = 0; /* PASSIVE_LEVEL */

    cpu_init(&r->cpu, vm);
    r->cpu.use_blocks = true;
    r->cpu.jit_hot = 4; /* JIT a ARM64 (solo en aarch64): a la cuarta vez (lo que corre pocas veces no vale traducirlo) */
    r->cpu.yield = &r->k->irq_kick;
    r->cpu.mmio = hw_mmio;
    r->cpu.port_in = hw_port_in;
    r->cpu.port_out = hw_port_out;
    r->cpu.dev = k;
    r->cpu.pio = apu_pio();
    r->cpu.clock_ns = &k->now_ns;
    r->cpu.kfast = kernel_fast;
    vigia_install(vm); /* v0.22.3: solo Halo 2 */
    k->seccion_lista = seccion_lista;
    seccion_lista(k, load->base, load->span);
    k->cur = ti;
    t->state = KT_RUNNING;
    kps_load(k, &r->cpu);
    r->quantum_left = QUANTUM;
    r->state = RUN_ACTIVE;
    return true;
}

static void finish(Runner *r, RunState st, const char *fmt, const char *a, uint32_t b)
{
    r->state = st;
    snprintf(r->end, sizeof(r->end), TR(fmt), a, b);
}

/* Elige el siguiente hilo; si no queda ninguno, termina la ejecución. */
static void reschedule(Runner *r, bool preempt)
{
    r->quantum_left = QUANTUM;
    if (preempt && *vm_host(r->cpu.vm, K_KPCR_VA + 0x24) >= 2) {
        /* a DISPATCH_LEVEL o más no se cambia de hilo; las interrupciones sí */
        if (kps_interrupt(r->k, &r->cpu)) {
            r->cpu.stop = CPU_RUNNING;
        } else {
            r->k->held = true; /* cuando baje el IRQL */
        }
        return;
    }
    r->k->held = false;
    if (kps_schedule(r->k, &r->cpu, preempt)) {
        if (r->k->turno_corto) {
            r->quantum_left = QUANTUM_CEDIDO;
        }
        r->cpu.stop = CPU_RUNNING;
        return;
    }
    unsigned alive = kps_alive(r->k);
    if (!alive) {
        finish(r, RUN_THREAD_END, "Todos los hilos del juego terminaron%s (%u)", "", 0);
    } else {
        finish(r, RUN_DEADLOCK, "Bloqueo: los %s%u hilos esperan algo que nunca llegará", "", alive);
    }
}

/* Lo que el juego dejó para el reinicio (LAUNCH_DATA_HEADER: tipo, título, ruta). */
static void read_launch(Runner *r)
{
    uint32_t slot = kernel_data_va(r->k, "LaunchDataPage");
    uint32_t page = slot ? vm_rd32(r->cpu.vm, slot) : 0;
    if (!page || !vm_host(r->cpu.vm, page)) {
        return;
    }
    r->has_launch = true;
    if (!vm_read(r->cpu.vm, page, r->launch_page, VM_PAGE)) {
        r->has_launch = false;
        return;
    }
    r->launch_type = vm_rd32(r->cpu.vm, page);
    r->launch_title = vm_rd32(r->cpu.vm, page + 4);
    unsigned i = 0;
    for (; i + 1 < sizeof(r->launch_path); i++) {
        uint8_t ch = *vm_host(r->cpu.vm, page + 8 + i);
        if (!ch) {
            break;
        }
        r->launch_path[i] = (ch >= 32 && ch < 127) ? (char)ch : '?';
    }
    r->launch_path[i] = 0;
}

/* ---- registro de E/S (el volcado lo escribe) ---- */

static RunIoRec g_io[RUN_IO_LOG];
static unsigned g_io_n;

const RunIoRec *runner_io_at(unsigned j)
{
    unsigned len = runner_io_len();
    if (j >= len) {
        return NULL;
    }
    unsigned first = g_io_n > RUN_IO_LOG ? g_io_n - RUN_IO_LOG : 0;
    return &g_io[(first + j) % RUN_IO_LOG];
}

unsigned runner_io_len(void) { return g_io_n < RUN_IO_LOG ? g_io_n : RUN_IO_LOG; }

static void io_log(Runner *r, unsigned ord, const KCall *kc, uint32_t ret, uint32_t caller, uint32_t thread)
{
    int iosb = -1, info = -1;
    switch (ord) {
    case 190: iosb = 3; break;                 /* NtCreateFile */
    case 202: iosb = 3; break;                 /* NtOpenFile */
    case 219: case 220: case 236: iosb = 4; info = 7; break; /* NtReadFile, NtReadFileScatter, NtWriteFile (info: ByteOffset) */
    case 211: iosb = 1; info = 2; break;       /* NtQueryInformationFile */
    case 226: iosb = 1; info = 2; break;       /* NtSetInformationFile */
    case 198: iosb = 1; break;                 /* NtFlushBuffersFile */
    case 218: iosb = 1; info = 2; break;       /* NtQueryVolumeInformationFile */
    case 207: iosb = 4; break;                 /* NtQueryDirectoryFile */
    case 196: case 200: iosb = 4; break;       /* NtDeviceIoControlFile, NtFsControlFile */
    case 187: case 210: break;                 /* NtClose, NtQueryFullAttributesFile */
    /* las que se llaman miles de veces */
    case 23: case 99: case 107: case 119: case 126: case 125: case 128: case 129: case 143: case 145: case 149: case 153:
    case 15: case 17: case 151: case 180: case 225:
    case 159: case 160: case 161: case 173: case 175: case 181: case 221: case 222: case 234: case 235: case 238:
    case 246: case 250: case 252: case 277: case 279: case 289: case 294: return;
    default:
        if (!r->verbose) {
            return;
        }
    }
    RunIoRec *x = &g_io[g_io_n++ % RUN_IO_LOG];
    memset(x, 0, sizeof(*x));
    x->num = r->ncalls;
    x->ordinal = (uint16_t)ord;
    x->thread = (uint16_t)(thread / 4);
    x->caller = caller;
    memcpy(x->a, kc->a, sizeof(x->a));
    x->ret = ret;
    Vm *vm = r->cpu.vm;
    if (iosb >= 0 && kc->a[iosb] && vm_host(vm, kc->a[iosb])) {
        x->iosb[0] = vm_rd32(vm, kc->a[iosb]);
        x->iosb[1] = vm_rd32(vm, kc->a[iosb] + 4);
    }
    if (info >= 0 && kc->a[info] && vm_host(vm, kc->a[info])) {
        for (int i = 0; i < 4; i++) {
            x->buf[i] = vm_host(vm, kc->a[info] + 4 * (uint32_t)i) ? vm_rd32(vm, kc->a[info] + 4 * (uint32_t)i) : 0;
        }
    }
    size_t nl = strnlen(kc->note, sizeof(kc->note)), cap = sizeof(x->note) - 1;
    const char *from = nl > cap ? kc->note + nl - cap : kc->note; /* el final de la ruta */
    memcpy(x->note, from, nl > cap ? cap : nl);
}

/* Etapa 5: las que solo leen la hora se contestan sin salir de cpu_run (ni
 * anotarlas en el registro de llamadas). Halo 2 (DirectSound, en cada voz)
 * llama a KeQuerySystemTime hasta 250 000 veces por segundo, y cada una
 * salía del JIT, pasaba por el despachador y volvía. La hora es la misma que
 * daría la llamada normal: la del final de lo ya ejecutado. */
static bool kernel_fast(Cpu *c, unsigned ord)
{
    if (ord - VIGIA_ORD < VIGIA_N) {
        return vigia_call(c, ord - VIGIA_ORD);
    }
    Runner *r = (Runner *)(void *)((char *)c - offsetof(Runner, cpu));
    Kernel *k = r->k;
    if (ord == XMV_COLOR_ORD) { /* v0.20.43: el color de los videos de la XDK */
        uint32_t a[7], esp = c->r[R_ESP];
        for (uint32_t i = 0; i < 7; i++) {
            a[i] = vm_rd32(c->vm, esp + 4 + 4 * i);
        }
        xmv_color_bloque(c->vm, a);
        if (k) {
            k->video_visto = true; /* que se vea a su velocidad (kps_carga_reloj) */
        }
        c->eip = vm_rd32(c->vm, esp);
        c->r[R_ESP] = esp + 4 + XMV_COLOR_POP;
        return true;
    }
    if (!k || ord >= K_ORDINAL_MAX || !k->impl[ord]) {
        return false;
    }
    { /* v0.22.14: prioridad y secciones críticas sin disputa */
        uint32_t v, pop4, at = c->r[R_ESP];
        if (kps_fast_call(k, c, ord, &v, &pop4)) {
            c->r[R_EAX] = v;
            c->r[R_EDX] = 0;
            c->eip = vm_rd32(c->vm, at);
            c->r[R_ESP] = at + 4 + pop4;
            r->counts[ord]++;
            r->kfast_ps++;
            k->bajadas += ord == 161;
            return true;
        }
    }
    uint64_t now = k->now_ns + (c->icount + 1 - c->clock_icount) * (c->ns_per_instr ? c->ns_per_instr : 1);
    uint32_t esp = c->r[R_ESP], back, pop;
    uint64_t ret;
    if (ord == 128 || ord == 125 || ord == 126) {
        /* v0.20.49: el que solo mira la hora sale cada tanto, para que su reloj
         * se ponga al día (kps_carga_reloj) */
        if (!(++k->horas & 63) && k->horas - k->hora_base > HORA_VECES) {
            k->irq_kick = 1;
        }
        /* v0.18.70: un bucle que solo pregunta la hora desde el mismo sitio
         * (DirectSound de Halo 2 espera así, hasta medio segundo, el aviso de
         * cada voz que apaga) es una espera: como en los bucles vacíos, el
         * tiempo salta al siguiente evento (el próximo cuadro del APU) en
         * vez de dar decenas de miles de vueltas. Si el hilo del sonido
         * todavía tiene cuadros por hacer, no se adelanta más. */
        uint32_t from = vm_rd32(c->vm, esp);
        uint64_t ic = c->icount;
        if (from == r->spin_back && ic - r->spin_ic < 160) {
            if (++r->spin_n >= 12) {
                r->spin_n = 0;
                if (!k->in_isr && !apu_busy()) { /* v0.20.24: en un DPC también */
                    c->idle = true;
                    c->idle_own = false;
                    c->idle_ea = 0;
                    k->irq_kick = 1; /* cpu_run vuelve en el próximo bloque */
                    r->spin_skips++;
                }
            }
        } else {
            r->spin_back = from;
            r->spin_n = 0;
        }
        r->spin_ic = ic;
    }
    switch (ord) {
    case 128: { /* KeQuerySystemTime(*CurrentTime) */
        uint32_t p = vm_rd32(c->vm, esp + 4);
        uint64_t t = kps_system_time_at(k, now);
        uint8_t *h = vm_host(c->vm, p);
        if (!h || (p & 0xFFFu) > 0xFF8u) {
            return false; /* fuera de la RAM o entre dos páginas: la normal */
        }
        if (!vm_wr32(c->vm, p, (uint32_t)t) || !vm_wr32(c->vm, p + 4, (uint32_t)(t >> 32))) {
            return false;
        }
        ret = 0;
        pop = 4;
        break;
    }
    case 125: /* KeQueryInterruptTime() */
        ret = now / 100;
        pop = 0;
        break;
    case 126: /* KeQueryPerformanceCounter() */
        ret = (uint64_t)((unsigned __int128)now * 3375000u / 1000000000u);
        pop = 0;
        break;
    default:
        return false;
    }
    back = vm_rd32(c->vm, esp);
    c->r[R_EAX] = (uint32_t)ret;
    c->r[R_EDX] = (uint32_t)(ret >> 32);
    c->eip = back;
    c->r[R_ESP] = esp + 4 + pop;
    r->counts[ord]++;
    r->kfast++;
    { /* quién la pide (para resumen.txt): el que más se queda; el menor se reemplaza */
        unsigned lo = 0;
        for (unsigned j = 0; j < 8; j++) {
            if (r->kf_who[j] == back) {
                r->kf_n[j]++;
                goto counted;
            }
            if (r->kf_n[j] < r->kf_n[lo]) {
                lo = j;
            }
        }
        r->kf_who[lo] = back;
        r->kf_n[lo] = 1;
    counted:;
    }
    { /* v0.18.68: el que llamó a la función que pide la hora */
        uint32_t w2 = vm_rd32(c->vm, c->r[R_EBP] + 4);
        unsigned lo = 0;
        for (unsigned j = 0; j < 8; j++) {
            if (r->kf_who2[j] == w2) {
                r->kf_n2[j]++;
                goto counted2;
            }
            if (r->kf_n2[j] < r->kf_n2[lo]) {
                lo = j;
            }
        }
        r->kf_who2[lo] = w2;
        r->kf_n2[lo] = 1;
    counted2:;
    }
    return true;
}

static void kernel_call(Runner *r)
{
    Cpu *c = &r->cpu;
    Kernel *k = r->k;
    unsigned ord = c->kcall_ordinal;
    uint32_t esp = c->r[R_ESP];
    if (ord == K_ORD_THREAD_RETURN) { /* la rutina del hilo volvió */
        kps_exit(k, c->r[R_EAX]);
        reschedule(r, false);
        return;
    }
    if (ord == K_ORD_DPC_RETURN) {
        kps_dpc_return(k, c);
        reschedule(r, false);
        return;
    }
    if (ord == K_ORD_APC_RETURN) {
        kps_apc_return(k, c);
        c->stop = CPU_RUNNING;
        return;
    }
    if (ord == K_ORD_ISR_RETURN) {
        if (kps_isr_return(k, c)) {
            c->stop = CPU_RUNNING; /* v0.20.24: había interrumpido un DPC */
            return;
        }
        reschedule(r, false);
        return;
    }
    if (ord == K_ORD_SIN_ATENDER) { /* v0.20.37 */
        r->state = RUN_CPU_STOP;
        c->stop_eip = vm_rd32(c->vm, c->r[R_ESI] + 0xC);
        snprintf(r->end, sizeof(r->end), TR("el juego lanzó un error que nadie atrapó: %.80s"), k->excepcion);
        return;
    }
    if (ord == K_ORD_CS_ESPERA || ord == K_ORD_CS_DESPIERTA) { /* v0.20.49: lo que falta de una sección crítica */
        k->cs_ya = true;
        ord = ord == K_ORD_CS_ESPERA ? 277 : 294;
    }
    const KExport *e = kernel_export(ord);
    KCallRec *rec = log_new(r);
    rec->ordinal = ord;
    rec->name = e ? e->name : "?";
    rec->kind = e ? e->kind : KX_TODO;
    rec->caller = vm_rd32(c->vm, esp);
    rec->icount = c->icount;
    rec->thread = k->cur >= 0 ? k->threads[k->cur].id : 0;
    if (e && e->conv == KC_FAST) {
        rec->args[0] = c->r[R_ECX];
        rec->args[1] = c->r[R_EDX];
        rec->args[2] = vm_rd32(c->vm, esp + 4);
        rec->args[3] = vm_rd32(c->vm, esp + 8);
    } else {
        for (int i = 0; i < 4; i++) {
            rec->args[i] = vm_rd32(c->vm, esp + 4 + 4 * (uint32_t)i);
        }
    }
    if (ord < K_ORDINAL_MAX) {
        r->counts[ord]++;
    }
    {
        /* v0.18.95: una llamada al kernel cuesta en el Xbox como unas 600
         * instrucciones (entrar al kernel, el despachador, volver); aquí no
         * contaba casi nada del tiempo del juego ni del turno del hilo. La
         * intro de Halo 2 pregunta en un bucle (NtWaitForSingleObjectEx +
         * NtReleaseMutant, ~280 000 veces por segundo, sin esperar nunca):
         * cada vuelta costaba ~2 us de la Switch y casi 0 del Xbox, así que
         * el tiempo del juego casi no avanzaba (5 FPS) */
        unsigned cost = KCALL_COST_INSTR;
        k->now_ns += (uint64_t)cost * (k->ns_per_instr ? k->ns_per_instr : 1);
        r->quantum_left = r->quantum_left > cost ? r->quantum_left - cost : 0;
    }
    if (ord < K_ORDINAL_MAX && !r->seen[ord]) {
        r->seen[ord] = 1;
        r->distinct++;
    }
    if (!e) {
        finish(r, RUN_SYSTEM_STOP, "Llamada a un ordinal del kernel desconocido%s (%u)", "", ord);
        return;
    }
    if (ord == 49) { /* HalReturnToFirmware */
        rec->real = true;
        read_launch(r);
        uint32_t how = vm_rd32(c->vm, esp + 4);
        if (r->has_launch && r->launch_path[0] && (how == 1 || how == 2)) { /* HalRebootRoutine, HalQuickRebootRoutine */
            r->relaunch = true;
            finish(r, RUN_SYSTEM_STOP, "El juego pasa a otro ejecutable%s (%u)", "", how);
            return;
        }
        finish(r, RUN_SYSTEM_STOP, "El juego pidió volver al menú del Xbox (HalReturnToFirmware%s %u)", "",
               vm_rd32(c->vm, esp + 4));
        return;
    }
    if (ord == 360) { /* v0.20.56: HalInitiateShutdown */
        rec->real = true;
        finish(r, RUN_SYSTEM_STOP, "El juego pidió apagar la consola%s (%u)", "", ord);
        return;
    }
    if (ord == 95 || ord == 96) { /* KeBugCheck / v0.18.87: KeBugCheckEx */
        rec->real = true;
        finish(r, RUN_SYSTEM_STOP, "Error fatal del juego (KeBugCheck%s 0x%X)", ord == 96 ? "Ex" : "",
               vm_rd32(c->vm, esp + 4));
        return;
    }
    /* la implementación real, o un 0 simulado */
    uint64_t ret = 0;
    KFn fn = k->impl[ord];
    KCall kc = {.k = k, .vm = c->vm, .cpu = c};
    if (fn) {
        unsigned at = 0;
        if (e->conv == KC_FAST) {
            kc.a[at++] = c->r[R_ECX];
            kc.a[at++] = c->r[R_EDX];
        }
        for (unsigned i = 0; at < 12; i++) {
            kc.a[at++] = vm_rd32(c->vm, esp + 4 + 4 * i);
        }
        ret = fn(&kc);
    } else {
        r->simulated++;
    }
    rec->real = fn != NULL;
    rec->ret = (uint32_t)ret;
    memcpy(rec->note, kc.note, sizeof(rec->note));
    io_log(r, ord, &kc, (uint32_t)ret, rec->caller, rec->thread);
    if (kc.ended) { /* el hilo terminó: no vuelve */
        reschedule(r, false);
        return;
    }
    if (kc.apc) { /* espera alertable con APC pendientes: corren y vuelve STATUS_USER_APC */
        kps_apc_start(k, c, vm_rd32(c->vm, esp), esp + 4 + kernel_pop_bytes(e));
        c->stop = CPU_RUNNING;
        return;
    }
    if (kc.sigue_en) {
        c->eip = kc.sigue_en;
        c->stop = CPU_RUNNING;
        return;
    }
    if (kc.tail_eip && kc.tail_n == 3) { /* otra función de 3 argumentos con la misma vuelta */
        for (int i = 0; i < 3; i++) {
            vm_wr32(c->vm, esp + 4 + 4 * (uint32_t)i, kc.tail_args[i]);
        }
        c->eip = kc.tail_eip;
        c->stop = CPU_RUNNING;
        return;
    }
    if (kc.tail_eip) { /* saltar a tail_eip(tail_arg) con la vuelta del que llamó */
        uint32_t back = vm_rd32(c->vm, esp);
        uint32_t nesp = esp + 4 + kernel_pop_bytes(e) - 8;
        vm_wr32(c->vm, nesp, back);
        vm_wr32(c->vm, nesp + 4, kc.tail_arg);
        c->r[R_ESP] = nesp;
        c->eip = kc.tail_eip;
        c->stop = CPU_RUNNING;
        return;
    }
    /* volver al que llamó */
    c->r[R_EAX] = (uint32_t)ret;
    c->r[R_EDX] = (uint32_t)(ret >> 32);
    c->eip = vm_rd32(c->vm, esp);
    c->r[R_ESP] = esp + 4 + kernel_pop_bytes(e);
    c->stop = CPU_RUNNING;
    if (kc.block || kc.resched) {
        reschedule(r, false);
    }
}

/* v0.20.55: el ISR de DirectSound recibe el aviso de una voz parada, la busca en
 * su tabla y lee cuántas voces tiene su grupo sin mirar si está:
 *   mov ecx, [ecx + eax*4 + tabla] / movzx edx, byte [ecx + 64h] /
 *   movzx edx, word [ecx + edx*2 + 0Ah] / cmp eax, edx / jne fin
 * Con una voz que ya soltó (o que nunca tuvo) lee de NULL y el juego se para. Ahí
 * no hay nada que soltar: se sigue por donde iría si no fuera la última del
 * grupo. Los registros cambian de un DirectSound a otro; los campos no. */
static bool voz_nula(Runner *r)
{
    Cpu *c = &r->cpu;
    uint8_t b[13];
    if (!r->k->in_isr || c->fault_write || c->fault_addr != 0x64 || c->eip != c->stop_eip || !vm_read(c->vm, c->eip, b, sizeof(b)) ||
        b[0] != 0x0F || b[1] != 0xB6 || (b[2] & 0xC0) != 0x40 || (b[2] & 7) == 4 || b[3] != 0x64 || c->r[b[2] & 7] || /* movzx r, [v + 64h] */
        b[4] != 0x0F || b[5] != 0xB7 || (b[6] & 0xC7) != 0x44 || b[7] != (0x40 | (b[2] & 0x38) | (b[2] & 7)) || b[8] != 0x0A ||
        b[9] != 0x3B || b[11] != 0x75 || b[12] > 0x7F) {
        return false;
    }
    c->eip += sizeof(b) + b[12];
    c->stop = CPU_RUNNING;
    r->k->voces_nulas++;
    return true;
}

RunState runner_slice(Runner *r, uint64_t max)
{
    Kernel *k = r->k;
    if (r->t_fin) { /* v0.20.49 */
        r->fuera_ns += prof_now_ns() - r->t_fin;
    }
    while (r->state == RUN_ACTIVE && max) {
        uint64_t n = max < r->quantum_left ? max : r->quantum_left;
        uint64_t before = r->cpu.icount;
        r->cpu.clock_icount = before; /* rdtsc: k->now_ns vale hasta aquí */
        r->cpu.ns_per_instr = k->ns_per_instr ? k->ns_per_instr : 1;
        prof_push(PROF_CPU);
        CpuStop st;
        if (r->mira && !k->in_isr && !k->in_dpc) {
            n = n < r->mira ? n : r->mira;
            uint64_t i0 = r->inv.instr;
            st = cpu_run_mira(&r->cpu, n, &r->inv);
            i0 = r->inv.instr - i0;
            r->mira -= i0 < r->mira ? i0 : r->mira;
        } else {
            st = cpu_run(&r->cpu, n);
        }
        prof_pop();
        uint64_t done = r->cpu.icount - before;
        max = done + 1 >= max ? 0 : max - done - 1; /* al menos 1 por vuelta */
        r->quantum_left = done >= r->quantum_left ? 0 : r->quantum_left - done;
        k->now_ns += done * (k->ns_per_instr ? k->ns_per_instr : 1);
        k->cpu_ns += done * (k->ns_per_instr ? k->ns_per_instr : 1);
        if (k->cur >= 0 && !k->in_dpc) {
            KThread *t = &k->threads[k->cur];
            t->instructions += done;
            t->impulso = done < t->impulso ? t->impulso - (uint32_t)done : 0; /* v0.20.35 */
        }
        k->horas += r->cpu.tsc_n; /* v0.20.49: leer el reloj con rdtsc también es mirar la hora */
        r->cpu.tsc_n = 0;
        if (kps_carga_reloj(k, prof_now_ns)) { /* v0.20.27; v0.20.49: ya tocaba algo (un vblank): ahora, no al final del turno */
            r->quantum_left = 0;
        }
        if (kps_adelanta_flip(k)) {
            k->irq_kick = 1; /* su ISR, ahora, y sigue el mismo hilo */
        }
        /* v0.18.70: el hilo del sonido sigue al tiempo del juego en cada
         * vuelta (antes solo al replanificar: un hilo que calculaba o
         * esperaba sin llamar al kernel lo dejaba parado hasta 16 ms) */
        apu_tick(k);
        kio_async_poll(k); /* v0.18.71: las lecturas de la SD que terminaron */
        if (st == CPU_LIMIT) {
            if (k->irq_kick) {
                /* una interrupción del hardware (la trampa del GPU): su ISR ya,
                 * sin esperar al final del turno; luego sus DPC y el mismo hilo */
                k->irq_kick = 0;
                /* en medio de un DPC no: entra si el DPC espera (más abajo) o si
                 * se le va el turno */
                if (r->quantum_left && !k->in_dpc && kps_interrupt(k, &r->cpu)) {
                    r->cpu.stop = CPU_RUNNING;
                }
            }
            if (k->sondea) { /* v0.20.40: solo pregunta si la GPU terminó */
                k->sondea = false;
                if (!k->in_isr) {
                    k->sondeos++;
                    kps_idle_skip(k, false);
                    r->quantum_left = 0;
                    r->idle_skips++;
                }
            }
            if (k->lower_now) {
                k->lower_now = false;
                if (!k->in_isr && !k->in_dpc && *vm_host(r->cpu.vm, K_KPCR_VA + 0x24) < 2) {
                    r->quantum_left = 0;
                }
            }
            if (r->cpu.idle) {
                /* un bucle que solo espera: en vez de dar vueltas millones de
                 * veces, el tiempo salta al siguiente evento (vblank, USB,
                 * temporizador) y se reparte el turno */
                r->cpu.idle = false;
                { /* v0.20.35: dónde, los que más (para resumen.txt) */
                    unsigned j = 0, lo = 0;
                    while (j < 8 && r->spin_who[j] != r->cpu.eip) {
                        lo = r->spin_cnt[j] < r->spin_cnt[lo] ? j : lo;
                        j++;
                    }
                    if (j == 8) {
                        j = lo;
                        r->spin_who[j] = r->cpu.eip;
                        r->spin_cnt[j] = 0;
                    }
                    r->spin_cnt[j]++;
                    r->spin_th[j] = (uint8_t)(k->cur + 1);
                }
                if (kps_espera_pasada(k, &r->cpu)) {
                    r->cpu.idle_own = false;
                    if (!r->quantum_left) {
                        reschedule(r, true);
                    }
                    continue;
                }
                if (!r->cpu.idle_ea || !kps_espera_dsp(k, r->cpu.idle_ea)) {
                    kps_idle_skip(k, r->cpu.idle_own);
                }
                r->cpu.idle_ea = 0;
                r->cpu.idle_own = false;
                r->quantum_left = 0;
                r->idle_skips++;
            }
            if (!r->quantum_left) {
                reschedule(r, true);
            }
            continue;
        }
        if (st == CPU_KCALL) {
            prof_push(PROF_KERNEL);
            unsigned ord = r->cpu.kcall_ordinal;
            uint64_t t0 = prof_now_ns();
            kernel_call(r);
            uint64_t dt = prof_now_ns() - t0;
            if (ord < K_ORDINAL_MAX) {
                r->kns[ord] += dt;
            }
            r->kns_total += dt;
            prof_pop();
            continue;
        }
        if (st == CPU_FAULT && voz_nula(r)) {
            continue;
        }
        r->state = RUN_CPU_STOP;
        snprintf(r->end, sizeof(r->end), "%s", cpu_stop_text(st));
    }
    r->t_fin = prof_now_ns();
    return r->state;
}
