/*
 * XboxNX — etapa 2d.2: JIT a ARM64 (incluido en cpu.c, solo en aarch64).
 *
 * Cada bloque decodificado (Insn) que se repite se traduce a una función
 * ARM64 que hace todas sus instrucciones seguidas, sin el bucle de
 * run_blocks. Las más comunes van en código nativo (mov, add/sub/cmp/and/
 * or/xor, test, lea, push, pop, cargas y guardados de 32 bits con la tabla
 * de páginas en línea); las demás llaman a su función de siempre (x_*). Los
 * flags siguen perezosos (lf_*), igual que en el intérprete.
 *
 * La función devuelve cuántas instrucciones terminó. Si una paró la CPU
 * (c->stop), es la siguiente a esas; si una saltó (EIP distinto de next)
 * o escribió en el código del bloque, se sale tras ella.
 */

/* (c, cuántas instrucciones puede hacer como mucho): las que hizo, entre
 * este bloque y los que encadenó */
typedef uint32_t (*JitFn)(Cpu *c, uint64_t budget);
/* etapa 5: la entrada común (prólogo) salta a la entrada del bloque */
typedef uint32_t (*JitEnter)(Cpu *c, uint64_t budget, void *entry);

/* Encadenar: al terminar, un bloque traducido busca el siguiente (por su
 * EIP) en esta tabla y salta a su entrada sin volver a run_blocks. Cada
 * entrada comprueba presupuesto, interrupción, página y generación del
 * código antes de correr; si algo no va, vuelve a run_blocks. */
#define JTAB (1u << 18) /* etapa 5: con 65536 Halo 2 (cientos de miles de bloques) volvía mucho a run_blocks */
typedef struct JSlot {
    uint32_t eip, pad;
    void *entry;
} JSlot;
static JSlot g_jtab[JTAB];
/* v0.18.61, bloques unidos: una salida a un EIP fijo salta por una casilla
 * de 8 bytes junto al código (ldr x13, casilla; br x13). Al principio la
 * casilla apunta a un trocito que busca el bloque en g_jtab; si lo
 * encuentra, escribe su entrada en la casilla (por la vista escribible del
 * búfer: g_link_delta = rw - rx) y la próxima vez se salta directo. La
 * entrada del otro bloque sigue comprobando presupuesto, interrupción,
 * página y código. Sin dos vistas (Horizon sin CodeMemory) no se escribe. */
static int64_t g_link_delta;
static uint8_t g_link_on;
/* v0.20.50, las vueltas de las llamadas: un ret buscaba a dónde seguir en la
 * caché de su último destino; una función a la que se llama desde varios sitios
 * falla casi siempre: buscar en g_jtab (4 MB, casi nunca en la caché del
 * procesador), escribir la caché y un salto que el procesador no adivina. Ahora
 * cada call deja en c->pv (en la casilla que dice ESP) la dirección a la que hay
 * que volver, la del x86 y la del código traducido, y salta con "bl"; el ret mira
 * la casilla de su ESP y, si es esa, vuelve con "ret", que el procesador adivina
 * con su propia pila. Si no coincide (otro hilo, una pila cambiada), lo de antes. */
static int g_pv_on = -1; /* CPU_SIN_VUELTAS=1 (pruebas) */
static int g_jit_no_dead = -1; /* CPU_SIN_MUERTOS=1: guardar siempre los flags (pruebas) */
/* veces que corrió cada bloque traducido (para el perfil) */
#define JCNT (1u << 19)
static uint32_t g_jcnt[JCNT];
static uint32_t g_jcnt_next = 1;

static void jit_table_clear(void)
{
    memset(g_jtab, 0, sizeof(g_jtab));
}

#ifndef JIT_SIZE_MAX
#define JIT_SIZE_MAX (128u << 20) /* con 32 MB, Halo 2 lo vaciaba decenas de veces */
#endif

/* v0.20.40: el código que corre, junto; lo demás (las Insn, los caminos lentos,
 * los trocitos que unen bloques), aparte. Antes cada bloque iba entero, uno tras
 * otro: de cada 1100 bytes corrían menos de 200, y el procesador, para seguir al
 * juego, tenía que recorrer (y recordar) seis veces más páginas. El búfer va por
 * trozos de 32 KB, primero lo que corre y luego lo demás: de lo uno a lo otro
 * alcanza el salto más corto (tbnz, 32 KB). */
#define JIT_TROZO 32768u
#ifndef JIT_CORRE
#define JIT_CORRE 8192u /* lo que se guarda para lo que corre */
#endif

static struct {
    uint8_t *rw, *rx;
    size_t size, used; /* used: hasta dónde llegan los trozos empezados */
    size_t hot, hot_end, cold, cold_end; /* v0.20.40: el trozo de ahora */
    uint64_t nhot, ncold; /* bytes de lo uno y de lo otro (pruebas) */
    uint64_t compiled; /* bloques traducidos (para la pantalla) */
    uint32_t epoch; /* sube al vaciar el búfer: los bloques de antes ya no valen */
    bool tried, ok;
    size_t base;      /* etapa 5: [0, base) son las rutinas comunes (no se vacían) */
    uintptr_t slow_rx; /* la rutina común que llama a la función de C de una instrucción */
    uintptr_t rut_rx;  /* v0.20.66: las de cpu_rut.inc */
    uintptr_t enter_rx, epi_rx; /* el prólogo y el epílogo comunes */
    uintptr_t resolve_rx; /* v0.18.61: busca el bloque de una salida fija y la une */
    uintptr_t same_rx;    /* v0.18.62: lo mismo dentro de la misma página (a la entrada rápida) */
    uintptr_t ret_rx, retn_rx; /* v0.20.50: el final de todos los ret (w9 = EIP; retn: w12 = dónde estaba en la pila) */
    uintptr_t nada_rx;    /* v0.20.50: una casilla de vuelta sin usar: al despachador con el EIP de w9 */
    uintptr_t ic_rx;      /* v0.18.63: busca un EIP variable (ret, saltos indirectos) y lo guarda en la caché del bloque */
#ifdef __SWITCH__
    Jit j;
#endif
} g_jit;

#ifdef __SWITCH__
bool vm_jit_crear(Jit *j, size_t size); /* v0.20.40: en páginas de 2 MB (vm_flat.inc) */
#endif

static bool jit_init(void)
{
    if (g_jit.tried) {
        return g_jit.ok;
    }
    g_jit.tried = true;
    g_jit.epoch = 1;
#ifdef __SWITCH__
    /* 32 MB (el código de Halo 2 traducido no cabía en 8 y se vaciaba
     * seguido); si no hay memoria, menos */
    for (g_jit.size = JIT_SIZE_MAX; !vm_jit_crear(&g_jit.j, g_jit.size); g_jit.size /= 2) {
        if (g_jit.size <= (4u << 20)) {
            return false;
        }
    }
    if (g_jit.j.type != JitType_CodeMemory && R_FAILED(jitTransitionToExecutable(&g_jit.j))) {
        return false;
    }
    g_jit.rw = jitGetRwAddr(&g_jit.j);
    g_jit.rx = jitGetRxAddr(&g_jit.j);
#else
    g_jit.size = JIT_SIZE_MAX;
    uint8_t *p = mmap(NULL, g_jit.size + (2u << 20), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return false;
    }
    p = (uint8_t *)(((uintptr_t)p + (2u << 20) - 1) & ~(uintptr_t)((2u << 20) - 1));
#ifdef MADV_HUGEPAGE
    madvise(p, g_jit.size, MADV_HUGEPAGE); /* v0.20.50: como en la Switch (para medir) */
#endif
    g_jit.rw = g_jit.rx = p;
#endif
    g_jit.ok = true;
#ifdef __SWITCH__
    /* las casillas se escriben por la otra vista (solo con CodeMemory) */
    g_link_on = g_jit.j.type == JitType_CodeMemory && !getenv("XBOXNX_SIN_UNIR");
    g_link_delta = (int64_t)((intptr_t)g_jit.rw - (intptr_t)g_jit.rx);
#else
    g_link_on = !getenv("XBOXNX_SIN_UNIR");
    g_link_delta = 0;
#endif
    return true;
}

/* Antes de escribir código (con svcSetProcessMemoryPermission el búfer
 * no puede ser ejecutable y escribible a la vez; con CodeMemory hay dos vistas). */
static void jit_begin_write(void)
{
#ifdef __SWITCH__
    if (g_jit.j.type != JitType_CodeMemory) {
        jitTransitionToWritable(&g_jit.j);
    }
#endif
}

/* Vacía el búfer (todo menos las rutinas comunes). */
static void jit_flush(void)
{
    g_jit.used = (g_jit.base + JIT_TROZO - 1) & ~(size_t)(JIT_TROZO - 1);
    g_jit.hot = g_jit.hot_end = g_jit.cold = g_jit.cold_end = 0;
    g_jit.epoch++;
    jit_table_clear();
    memset(g_jcnt, 0, sizeof(g_jcnt));
    g_jcnt_next = 1;
}

/* v0.20.50: el código cambió (o es la primera vez): las casillas de vuelta, vacías */
static void jit_pv_clear(Cpu *c)
{
    for (unsigned i = 0; i < CPU_PV; i++) {
        c->pv[i].host = g_jit.nada_rx;
        c->pv[i].eip = 0xFFFFFFFFu;
    }
    c->pv_epoch = g_jit.epoch;
}

/* Otro trozo; si no queda, vacía todo. */
static void jit_trozo(void)
{
    if (g_jit.used + JIT_TROZO > g_jit.size) {
        jit_flush();
    }
    g_jit.hot = g_jit.used;
    g_jit.cold = g_jit.hot_end = g_jit.hot + JIT_CORRE;
    g_jit.used += JIT_TROZO;
    g_jit.cold_end = g_jit.used;
}

/* El código nuevo [off, off + len) ya escrito: visible para ejecutar. */
static void jit_publish(size_t off, size_t len)
{
#ifdef __SWITCH__
    if (g_jit.j.type == JitType_CodeMemory) {
        armDCacheFlush(g_jit.rw + off, len);
        armICacheInvalidate(g_jit.rx + off, len);
    } else {
        jitTransitionToExecutable(&g_jit.j);
    }
#else
    __builtin___clear_cache((char *)g_jit.rx + off, (char *)g_jit.rx + off + len);
#endif
}

/* ---------------------------------------------------------- emisor */

/* v0.22.14: el x87 en registros (cpu_jit_x87.inc): lo que se sabe al traducir */
typedef struct FkSt {
    bool on, td;          /* td: top o empty cambiaron (falta guardarlos) */
    uint8_t ft, ev;       /* top y empty */
    uint8_t fl, fd, fs, fr; /* por st físico: cargado, cambiado, en float, cargado tal cual con fld m32 */
    uint8_t pv[8];        /* st físico -> d(8 + pv) */
} FkSt;

typedef struct Em {
    uint32_t *p, *end;
    const Insn *insn_rx; /* las Insn del bloque copiadas junto al código */
    uint32_t *exits[512]; /* "b epílogo" por parchear */
    unsigned nexits;
    bool full;
    bool fallback; /* emitiendo el camino de respaldo (no cuenta como lento) */
    unsigned lf_kind; /* LF_* de 32 bits que dejó la instrucción anterior (0: no se sabe) */
    bool lf_zres;     /* v0.18.71: lf_res guarda el resultado (de cualquier tamaño, sin
                       * extender el signo) de add/sub/lógica/inc/dec: ZF = (lf_res == 0) */
    bool lf_dead;     /* etapa 5: los flags de esta instrucción no los lee nadie (no guardarlos) */
    bool cf_dead;     /* v0.18.86: CF después de esta instrucción no lo lee nadie (inc/dec: no hace falta el de antes) */
    bool nzcv_only;   /* v0.18.86: solo los lee el jcc que sigue (con NZCV): sin guardarlos en lf_* */
    unsigned nzcv_cc; /* la condición de ese jcc */
    /* v0.18.61: los caminos lentos van al final del bloque (el rápido sigue
     * de largo, sin saltar por encima de ellos) */
    struct {
        uint32_t *back;
        uint16_t first, n, i;
        uint16_t xd, xl; /* v0.18.80: xmm (y v0.20.35, mm) por guardar antes y por recargar después */
        uint8_t nzk; /* v0.18.86: tras C, NZCV de los flags que dejó, con este tipo (0: no) */
        uint8_t nzl; /* v0.22.14: NZCV lleva flags sin guardar de este tipo (0: no) */
        bool x87;    /* es del x87: tras C, recargar los st de k1 */
        FkSt k0, k1; /* los st: a guardar antes de C; los que el rápido espera */
        bool w9;     /* al volver, w9 = c->eip (ret, jmp y call indirectos) */
    } cold[128];
    unsigned ncold, npool;
    uint32_t *pool[400];
    /* v0.20.73: lo lento de un grupo de movs / stos (emit_cad_run), también aparte */
    struct {
        uint32_t *duda[2], *mal[2]; /* la página que sigue no sirve: ¿se llega a ella?; DF (y pruebas): la de siempre */
        uint32_t *back;
        uint16_t i, xd, xl;
        uint8_t k, nzl;
        FkSt st;
    } cad[16];
    unsigned ncad;
    /* v0.18.61: los flags de ARM (NZCV) dicen lo mismo que los del x86 de la
     * instrucción anterior (LF_SUB o LF_LOGIC; 0: no) */
    unsigned nzcv, nzcv_prev;
    uint32_t *jcc_site; /* un jcc a mitad del bloque hecho con b.cond: lo une jit_compile */
    bool jcc_none;      /* un jcc a la siguiente instrucción: sin salida */
    uint32_t exit_eip;  /* la última instrucción dejó un EIP fijo (jmp, call): 0 si no */
    bool fj;            /* la última es un jcc con los flags de ARM: dos salidas fijas */
    int fj_cc;
    uint32_t fj_taken, fj_next;
    struct {
        uint32_t *at; /* v0.22.14: el "b" de la salida (al principio, a su trocito) */
        uint32_t target;
        bool lejos; /* v0.20.50: siempre a la entrada que comprueba */
    } link[80];
    uint32_t page; /* la página virtual del bloque (las salidas dentro de ella van a la entrada rápida) */
    /* v0.18.86: el presupuesto y las interrupciones se miran al salir hacia
     * atrás (o a un EIP variable), no al entrar: todo ciclo pasa por ahí */
    uint32_t blk_last;    /* la última instrucción del bloque: las salidas a <= esto se miran */
    struct {
        uint32_t *at[2];
        uint32_t eip; /* 1: está en w9 */
    } xfail[BLK_MAX + 4]; /* a lo sumo una por jcc, dos al final y la de un EIP variable */
    unsigned nxfail;
    uint32_t *ic_ldr_eip, *ic_ldr_entry, *ic_adr; /* v0.18.63: la caché del último EIP variable (NULL: no hay) */
    unsigned nlink;
    /* v0.18.80, la página del último operando: x27 = la página en el host,
     * w28 = el offset de [base + index*scale + pc_d0] dentro de ella. Otro
     * operando con la misma base (sin tocar) y un desplazamiento cerca se
     * hace con add/cmp en vez de leer la tabla de páginas otra vez. */
    const Block *cur_b;
    const Insn *cur_in, *ea_in;
    unsigned cur_i;
    uint32_t *ea_mark;   /* el código justo tras emit_ea de cur_in (w9 = su dirección) */
    bool pc_cand;        /* cur_in puede usar o fijar la página (la primera vez) */
    /* v0.18.86: dos (x27/w28 y x29/w25): la última que se usó queda */
    struct {
        bool live, wr; /* valen (y se comprobó el código: sirve para guardar) */
        uint8_t base, index, scale;
        int32_t d0;
        unsigned stamp;
        uint64_t est[4]; /* instrucciones que la fijan: su camino lento la invalida */
    } pc[2];
    unsigned pc_clock;
    bool pc_stack; /* v0.18.86: w9 es el operando de pila de push/pop/call/ret (no de emit_ea) */
    /* v0.18.80, los xmm en v16..v23 dentro del bloque: xl = cargados de
     * c->fp.xmm, xd = cambiados (hay que guardarlos antes de C y al salir).
     * v0.20.35: los bits 8..15 son los mm (c->fp.mm), en v24..v31. */
    bool xc_on, xc_locked, xc_bad;
    uint8_t xz; /* v0.22.14: los que tienen a cero los tres carriles de arriba (tras un movss de memoria) */
    bool mm1; /* v0.20.35: fp.mmx ya vale 1 (lo puso una instrucción de este bloque) */
    uint16_t xl, xd, xd_before; /* xd_before: al empezar la instrucción */
    uint16_t xc_cd, xc_cl;      /* el camino lento que se emite: guardar xc_cd, recargar xc_cl */
    uint32_t *xw_first;        /* la primera escritura a un xmm de esta instrucción */
    uint8_t nzk;               /* v0.18.86: la instrucción deja NZCV de este tipo: su lento lo rehace */
    /* v0.22.14: unos flags que solo están en NZCV (nzcv_only) siguen ahí
     * aunque en medio haya mov, push, cargas... La rutina de los caminos
     * lentos guarda y repone NZCV; si se sale del bloque a mitad, los pasa a
     * c->flags (nzl: su tipo). */
    uint8_t nzl, c_nzk, c_nzl; /* de esta instrucción; del lento que se emite */
    unsigned nz_until;         /* la última que los lee */
    unsigned nz_lvl;           /* qué se admite en medio (baja si algo tocó NZCV) */
    bool nz_bad;
    /* v0.18.88: memoria plana. flat: este bloque la usa (x27 = vm->flat, x28 =
     * vm->fslow; sin la página guardada). Tras emit_page, x10 = x27 y x11 = w9
     * (fx_at: justo después de esos dos mov); acc1 los quita si lo que sigue
     * es un solo acceso [x10, x11], que pasa a ser [x27, w9, uxtw] (fold). */
    bool flat, fold;
    uint32_t *fx_at;
    /* v0.22.14, varios campos de un mismo objeto ([esi + 8], [esi + 12]...):
     * una sola comprobación para todos (sus dos páginas) y la dirección del
     * host en un registro (k_hp): cada acceso queda en una instrucción. Si la
     * comprobación falla, el bloque se traduce otra vez sin esto (nogrp). */
    struct {
        bool live, wr;
        uint8_t base;   /* registro del x86; NOREG: direcciones fijas */
        int32_t d0;     /* el registro del host apunta a [base + d0] */
        unsigned stamp;
    } hp[4];
    unsigned hp_clock;
    bool grp;            /* se puede (unir activo y el bloque no falló antes) */
    int fx_h;            /* el acceso que sigue: por hp[fx_h] + fx_off (-1: [x27, w9]) */
    int32_t fx_off;
    uint32_t *ea_start;
    struct {
        uint32_t *at;
        uint16_t xd;
        uint8_t i, nzl;
        bool x87; /* la comprobación del x87 (no un grupo) */
        FkSt k;
    } gmiss[BLK_MAX];
    unsigned ngmiss;
    FkSt k, k0, c_k0, c_k1; /* v0.22.14, x87: ahora; al empezar la instrucción; del lento que se emite */
    bool c_x87, fk_can, fk_cwx, force_cold; /* se puede empezar; el cw cambió dentro del bloque */
    uint8_t fk_top, fk_emp;
    uint16_t fk_cw;
    struct {
        uint32_t *at, *back, *slow;
        unsigned cold; /* su camino lento */
        uint8_t op, a, b;
        bool ds;
    } zero[32];
    unsigned nzero;
    bool call_w12;   /* v0.20.50: un call acaba de dejar su dirección de vuelta en w12 */
    bool eip_w9;     /* el EIP variable al que va el bloque está en w9 (y no en c->eip) */
    uint32_t *hp_at; /* dónde esta instrucción empezó a preparar hp[hp_new] (NULL: no) */
    int hp_new;
} Em;
static const uint8_t k_hp[5] = {25, 29, 20, 22, 13 /* v0.20.50: el de una dirección fija, solo para ese acceso */}; /* libres con la memoria plana; C los conserva */
#define HP_SPAN 4000 /* todo en la página del primero o en la siguiente */
/* v0.18.80: lf_kind/nzcv tras comiss/ucomiss hechos aquí (NZCV = fcmp a, b) */
#define LFK_FCMP 32u
/* v0.18.86: solo en NZCV (nzcv_only), de test / cmp de 8 y 16 bits */
#define LFK_TZ 33u   /* test: solo ZF */
#define LFK_TP 35u   /* v0.22.15, test de 8 bits para un jp / jnp: Z = paridad par */
#define LFK_CMPN 34u /* cmp con los dos extendidos (sin signo, o con signo para jl/jge/jle/jg) */

static inline void E_raw(Em *e, uint32_t ins)
{
    if (e->p < e->end) {
        *e->p++ = ins;
    } else {
        e->full = true;
    }
}

#define XFLAT 27 /* v0.18.88: vm->flat (con la memoria plana) */
#define XFS 28   /* vm->fslow */

#define MOV_X10_FLAT (0xAA0003EAu | (uint32_t)XFLAT << 16) /* mov x10, x27 */
#define MOV_W11_W9 0x2A0903EBu                             /* mov w11, w9: x10 + x11 = la dirección */

/* add xd, xn, #off (con signo, |off| < 16 MB) */
static void addx_off(Em *e, int rd, int rn, int32_t off)
{
    uint32_t op = off < 0 ? 0xD1000000u : 0x91000000u, k = off < 0 ? (uint32_t)-off : (uint32_t)off;
    if (k >> 12) {
        E_raw(e, op | 1u << 22 | (k >> 12) << 10 | (uint32_t)rn << 5 | (uint32_t)rd);
        rn = rd;
    }
    if ((k & 0xFFFu) || !k) {
        E_raw(e, op | (k & 0xFFFu) << 10 | (uint32_t)rn << 5 | (uint32_t)rd);
    }
}

/* v0.18.88: el acceso que sigue a acc1 */
static void fold_emit(Em *e, uint32_t ins)
{
    e->fold = false;
    int h = e->fx_h;
    int32_t off = e->fx_off;
    /* ldr/str (de cualquier tamaño, también SIMD) [x10, x11]: [x27, w9, uxtw] */
    if ((ins & 0x3B20FC00u) == 0x38206800u && ((ins >> 5) & 31u) == 10u && ((ins >> 16) & 31u) == 11u) {
        if (h < 0) {
            E_raw(e, (ins & ~(0x1Fu << 5 | 0x1Fu << 16 | 7u << 13)) | (uint32_t)XFLAT << 5 | 9u << 16 | 2u << 13);
            return;
        }
        unsigned lg = ins >> 30 | ((ins >> 26 & 1u) ? (ins >> 23 & 1u) << 2 : 0);
        uint32_t keep = ins & 0xC4C0001Fu, rn = k_hp[h];
        if (off < 0 || (off & ((1 << lg) - 1)) || (off >> lg) >= 4096) {
            if (off >= -256 && off < 256) { /* ldur / stur */
                E_raw(e, keep | 0x38000000u | ((uint32_t)off & 0x1FFu) << 12 | rn << 5);
                return;
            }
            addx_off(e, 11, (int)rn, off);
            rn = 11;
            off = 0;
        }
        E_raw(e, keep | 0x39000000u | ((uint32_t)off >> lg) << 10 | rn << 5);
        return;
    }
    if (ins == 0x8B0B014Du) { /* add x13, x10, x11: add x13, x27, w9, uxtw */
        if (h >= 0) {
            addx_off(e, 13, k_hp[h], off);
        } else {
            E_raw(e, 0x8B204000u | 9u << 16 | (uint32_t)XFLAT << 5 | 13u);
        }
        return;
    }
    if (h >= 0) { /* no era: x10 + x11 */
        addx_off(e, 10, k_hp[h], off);
        E_raw(e, 0x5280000Bu);
    } else {
        E_raw(e, MOV_X10_FLAT);
        E_raw(e, MOV_W11_W9);
    }
    E_raw(e, ins);
}

static inline void E(Em *e, uint32_t ins)
{
    if (__builtin_expect(e->fold, 0)) {
        fold_emit(e, ins);
        return;
    }
    E_raw(e, ins);
}

/* v0.18.88: lo próximo es un solo acceso [x10, x11] y después nadie usa x10 ni
 * x11: sin los dos mov de la memoria plana (si vienen justo antes) */
static void acc1(Em *e)
{
    if (e->flat && e->fx_at && e->fx_at == e->p && !e->full) {
        e->p -= 2 + (e->fx_h >= 0 && e->fx_off > 0xFFF && (e->fx_off & 0xFFF));
        e->fold = true;
    }
    e->fx_at = NULL;
}

enum { X0 = 0, X1 = 1, W9 = 9, W10 = 10, W11 = 11, W12 = 12, W13 = 13, XC = 19, XRAM = 20, XPT = 21, XCODE = 22,
       XZR = 31 };
#define OFF(f) ((uint32_t)offsetof(Cpu, f))
#define ROFF(n) (OFF(r) + 4u * (uint32_t)(n))

static void movw(Em *e, int rd, uint32_t v)
{
    E(e, 0x52800000u | ((v & 0xFFFFu) << 5) | (uint32_t)rd);
    if (v >> 16) {
        E(e, 0x72A00000u | ((v >> 16) << 5) | (uint32_t)rd);
    }
}

static void movx(Em *e, int rd, uint64_t v)
{
    E(e, 0xD2800000u | ((uint32_t)(v & 0xFFFFu) << 5) | (uint32_t)rd);
    for (unsigned hw = 1; hw < 4; hw++) {
        uint32_t part = (uint32_t)(v >> (16 * hw)) & 0xFFFFu;
        if (part) {
            E(e, 0xF2800000u | (hw << 21) | (part << 5) | (uint32_t)rd);
        }
    }
}

/* Los 8 registros x86 viven en registros de ARM64 mientras corre el código
 * traducido (eax w2, ecx w3, edx w4, ebx w5, esp w6, ebp w7, esi w8, edi
 * w16): se cargan de c->r al entrar, se guardan al salir y alrededor de cada
 * llamada a C. Las lecturas/escrituras de c->r que piden los emisores (con
 * x19 y un offset < 32) se vuelven movimientos entre registros. */
#define JIT_REGS 1
static const uint8_t k_rmap[8] = {2, 3, 4, 5, 6, 7, 8, 16};
static inline bool reg_off(int rn, uint32_t off) { return JIT_REGS && rn == 19 && off < 32; }
static void mov_w(Em *e, int d, int m)
{
    if (d != m) {
        E(e, 0x2A0003E0u | (uint32_t)m << 16 | (uint32_t)d); /* mov wd, wm */
    }
}
/* c->r de/hacia los registros (stp/ldp de pares de 32 bits) */
static void regs_spill(Em *e)
{
    if (!JIT_REGS) {
        return;
    }
    for (unsigned k = 0; k < 8; k += 2) {
        E(e, 0x29000000u | (k) << 15 | (uint32_t)k_rmap[k + 1] << 10 | 19u << 5 | k_rmap[k]); /* stp */
    }
}
static void regs_load(Em *e)
{
    if (!JIT_REGS) {
        return;
    }
    for (unsigned k = 0; k < 8; k += 2) {
        E(e, 0x29400000u | (k) << 15 | (uint32_t)k_rmap[k + 1] << 10 | 19u << 5 | k_rmap[k]); /* ldp */
    }
}
static void ldrw(Em *e, int rt, int rn, uint32_t off)
{
    if (reg_off(rn, off)) {
        mov_w(e, rt, k_rmap[off / 4]);
        return;
    }
    E(e, 0xB9400000u | ((off / 4) << 10) | (uint32_t)rn << 5 | (uint32_t)rt);
}
static void strw(Em *e, int rt, int rn, uint32_t off)
{
    if (reg_off(rn, off)) {
        mov_w(e, k_rmap[off / 4], rt == 31 ? 31 : rt);
        return;
    }
    E(e, 0xB9000000u | ((off / 4) << 10) | (uint32_t)rn << 5 | (uint32_t)rt);
}
static void strx(Em *e, int rt, int rn, uint32_t off) { E(e, 0xF9000000u | ((off / 8) << 10) | (uint32_t)rn << 5 | (uint32_t)rt); }
static void ldrx(Em *e, int rt, int rn, uint32_t off) { E(e, 0xF9400000u | ((off / 8) << 10) | (uint32_t)rn << 5 | (uint32_t)rt); }
static void strb(Em *e, int rt, int rn, uint32_t off)
{
    if (reg_off(rn, off)) { /* bfi wR, wt, #8*(off%4), #8 */
        uint32_t lsb = 8u * (off & 3u);
        E(e, 0x33000000u | ((32u - lsb) & 31u) << 16 | 7u << 10 | (uint32_t)rt << 5 | k_rmap[off / 4]);
        return;
    }
    E(e, 0x39000000u | (off << 10) | (uint32_t)rn << 5 | (uint32_t)rt);
}
static void rrr(Em *e, uint32_t op, int rd, int rn, int rm) { E(e, op | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rd); }
/* v0.18.86: el inmediato lógico de ARM64 (and/orr/eor/ands de 32 bits) para
 * v: true y en *enc los campos immr:imms (bits 16..21 y 10..15) */
static bool logimm32(uint32_t v, uint32_t *enc)
{
    if (v == 0 || v == 0xFFFFFFFFu) {
        return false;
    }
    unsigned size = 32;
    while (size > 2) {
        unsigned h = size / 2;
        uint32_t m = (1u << h) - 1;
        if ((v & m) != ((v >> h) & m)) {
            break;
        }
        size = h;
    }
    uint32_t mask = size == 32 ? 0xFFFFFFFFu : (1u << size) - 1;
    uint32_t pat = v & mask;
    unsigned ones = (unsigned)__builtin_popcount(pat);
    uint32_t run = ones == 32 ? 0xFFFFFFFFu : (1u << ones) - 1;
    for (unsigned r = 0; r < size; r++) {
        uint32_t rot = r ? ((pat >> r) | (pat << (size - r))) & mask : pat;
        if (rot == run) {
            unsigned immr = (size - r) % size;
            unsigned imms = ((~(size - 1) << 1) & 0x3Fu) | (ones - 1);
            *enc = immr << 16 | imms << 10;
            return true;
        }
    }
    return false;
}
#define LOGI_AND 0x12000000u
#define LOGI_ORR 0x32000000u
#define LOGI_EOR 0x52000000u
#define LOGI_ANDS 0x72000000u
#define ADDW 0x0B000000u
#define SUBW 0x4B000000u
#define ANDW 0x0A000000u
#define ORRW 0x2A000000u
#define EORW 0x4A000000u
static void addw_lsl(Em *e, int rd, int rn, int rm, unsigned sh) { E(e, 0x0B000000u | (uint32_t)rm << 16 | sh << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void addx_lsl(Em *e, int rd, int rn, int rm, unsigned sh) { E(e, 0x8B000000u | (uint32_t)rm << 16 | sh << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void lslw_i(Em *e, int rd, int rn, unsigned s) { E(e, 0x53000000u | ((32u - s) & 31u) << 16 | (31u - s) << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void lsrw(Em *e, int rd, int rn, unsigned s) { E(e, 0x53000000u | s << 16 | 31u << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void ubfx12(Em *e, int rd, int rn) { E(e, 0x53000000u | 0u << 16 | 11u << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void subwi(Em *e, int rd, int rn, uint32_t imm) { E(e, 0x51000000u | imm << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void addwi(Em *e, int rd, int rn, uint32_t imm) { E(e, 0x11000000u | imm << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void cmpwi(Em *e, int rn, uint32_t imm) { E(e, 0x7100001Fu | imm << 10 | (uint32_t)rn << 5); }
static void cmpw(Em *e, int rn, int rm) { E(e, 0x6B00001Fu | (uint32_t)rm << 16 | (uint32_t)rn << 5); }
static void ldrw_lsl2(Em *e, int rt, int rn, int rm) { E(e, 0xB8607800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rt); }
static void ldrw_r(Em *e, int rt, int rn, int rm) { E(e, 0xB8606800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rt); }
static void strw_r(Em *e, int rt, int rn, int rm) { E(e, 0xB8206800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rt); }
static void ldrb_r(Em *e, int rt, int rn, int rm) { E(e, 0x38606800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rt); }
static void movx_r(Em *e, int rd, int rm) { E(e, 0xAA0003E0u | (uint32_t)rm << 16 | (uint32_t)rd); }

/* saltos hacia adelante: se deja el hueco y se parchea */
enum { J_CBZ = 0x34000000u, J_CBNZ = 0x35000000u };
#define COND_EQ 0
#define COND_NE 1
#define COND_HI 8
static uint32_t *fwd_cb(Em *e, uint32_t kind, int rt)
{
    uint32_t *at = e->p;
    E(e, kind | (uint32_t)rt);
    return at;
}
static uint32_t *fwd_bcond(Em *e, int cond)
{
    uint32_t *at = e->p;
    E(e, 0x54000000u | (uint32_t)cond);
    return at;
}
static uint32_t *fwd_b(Em *e)
{
    uint32_t *at = e->p;
    E(e, 0x14000000u);
    return at;
}
static void patch(Em *e, uint32_t *at)
{
    if (e->full || !at) {
        return;
    }
    int32_t d = (int32_t)(e->p - at);
    if ((*at & 0x7C000000u) == 0x14000000u) { /* b / bl */
        *at |= (uint32_t)d & 0x3FFFFFFu;
    } else if ((*at & 0x7E000000u) == 0x36000000u) { /* tbz / tbnz */
        if (d >= 8192 || d < -8192) {
            e->full = true; /* no alcanza (JIT_TROZO lo evita) */
        }
        *at |= ((uint32_t)d & 0x3FFFu) << 5;
    } else {
        *at |= ((uint32_t)d & 0x7FFFFu) << 5;
    }
}

/* salir con k instrucciones del bloque hechas (al epílogo van las que faltan) */
static void xc_store(Em *e, unsigned m);
static void xc_load(Em *e, unsigned m);
static void xc_flush(Em *e);
static void fk_store(Em *e, const FkSt *k);
static void fk_flush(Em *e);
static void fk_reload(Em *e, const FkSt *k);
static void fk_lose(Em *e);
static void emit_zeros(Em *e);
static bool emit_vec(Em *e, const Block *b, unsigned i, const Vm *vm);
static bool fk_x87(const Insn *in);
static inline void exit_k(Em *e, unsigned k)
{
    if (e->xw_first) {
        e->xc_bad = true; /* saldría con la escritura a medias */
    }
    xc_store(e, e->xd);
    fk_store(e, &e->k0);
    movw(e, X0, e->cur_b->n - k);
    if (e->nexits < sizeof(e->exits) / sizeof(e->exits[0])) {
        e->exits[e->nexits++] = fwd_b(e);
    } else {
        e->full = true;
    }
}

/* w9 = la dirección del operando de memoria. v0.18.61: con los registros
 * del x86 que viven en ARM directo y el desplazamiento como inmediato
 * (antes: mov+movk del desplazamiento, mov del registro y add). */
static void emit_ea_at(Em *e, const Insn *in, bool with_fs, int dst)
{
    int32_t d = (int32_t)in->disp;
    int src = -1;
    e->ea_start = e->p;
    if (in->base != NOREG && in->index != NOREG) {
        addw_lsl(e, W9, k_rmap[in->base], k_rmap[in->index], in->scale);
        src = W9;
    } else if (in->base != NOREG) {
        src = k_rmap[in->base];
    } else if (in->index != NOREG) {
        if (in->scale) {
            lslw_i(e, W9, k_rmap[in->index], in->scale);
            src = W9;
        } else {
            src = k_rmap[in->index];
        }
    }
    if (src < 0) {
        movw(e, dst, in->disp);
    } else if (d == 0) {
        mov_w(e, dst, src);
    } else if (d > 0 && d < 4096) {
        addwi(e, dst, src, (uint32_t)d);
    } else if (d < 0 && d > -4096) {
        subwi(e, dst, src, (uint32_t)-d);
    } else {
        movw(e, W10, in->disp);
        rrr(e, ADDW, dst, src, W10);
    }
    if (with_fs && in->fs) {
        ldrw(e, W10, XC, OFF(fs_base));
        rrr(e, ADDW, dst, dst, W10);
    }
    if (dst == W9) {
        e->ea_mark = e->p;
        e->ea_in = in;
    }
}
static void emit_ea(Em *e, const Insn *in, bool with_fs) { emit_ea_at(e, in, with_fs, W9); }

/* v0.18.80, pruebas: CPU_JIT_LENTO=1 manda cada consulta de página al camino
 * lento (para probar los caminos lentos con los xmm y la página guardados) */
static int g_jit_lento = -1;
static uint32_t *fwd_cb(Em *e, uint32_t op, int rt);
/* el salto al lento si la página no está (pruebas: 1 siempre, 2 si el bit 4
 * de la dirección está puesto) */
static uint32_t *page_miss(Em *e)
{
    if (g_jit_lento == 1) {
        return fwd_cb(e, J_CBZ, 31);
    }
    if (g_jit_lento == 2) {
        E(e, 0x721C013Fu); /* tst w9, #0x10 */
        E(e, 0x1A8A13EAu); /* csel w10, wzr, w10, ne: como si no estuviera */
    }
    return fwd_cb(e, J_CBZ, W10);
}

/* ---- v0.18.80: la página del operando anterior (x27, w28) ---- */
static bool fp_flag_neutral(const Insn *in);
static bool is_mmx_op(InsnFn f);
#define PC_INVALID 0xFFFF0000u

/* Instrucciones con un operando de memoria del modrm que pueden usarla. */
static bool pc_cand_insn(const Insn *in)
{
    if (in->is_reg || in->fs) {
        return false;
    }
    InsnFn f = in->fn;
    return f == x_mov_ge || f == x_mov_eg || f == x_mov_ei || f == x_alu_eg || f == x_alu_ge || f == x_alu_ei ||
           f == x_test_eg || f == x_test_ei || f == x_movx || f == x_imul || f == x_movd_load || f == x_movd_store ||
           f == x_movq_load || f == x_movq_store || is_mmx_op(f) || fp_flag_neutral(in) ||
           (f == x_interp && (in->sz & (INTERP_MARK | INTERP_0F)) == (INTERP_MARK | INTERP_0F) &&
            (in->aop == 0x2E || in->aop == 0x2F));
}

/* F6 / F7: not, neg, mul, imul, div, idiv (sz: 1, 2 o 4, sin marca) */
static bool is_grp3(const Insn *in)
{
    return in->fn == x_interp && !(in->sz & INTERP_MARK) && (in->aop == 0xF6 || in->aop == 0xF7);
}

static unsigned wreg(unsigned r, unsigned sz) { return sz == 1 ? (r & 3u) : r; }

/* ¿Puede la instrucción cambiar el registro r del x86? (si no se sabe, sí) */
static bool pc_writes(const Insn *in, unsigned r)
{
    InsnFn f = in->fn;
    if (f == x_nop || f == x_test_eg || f == x_test_ei || f == x_movq_load || f == x_movq_store ||
        f == x_movd_load || f == x_mmx_shift_i || f == x_emms || is_mmx_op(f)) {
        return false;
    }
    if (f == x_mov_ge || f == x_lea || f == x_imul) {
        return wreg(in->reg, in->sz) == r;
    }
    if (f == x_movx) {
        return in->reg == r;
    }
    if (f == x_mov_eg || f == x_mov_ei || f == x_incdec || f == x_shift || f == x_movd_store) {
        return in->is_reg && wreg(in->rm, in->sz) == r;
    }
    if (f == x_alu_eg || f == x_alu_ei) {
        return in->is_reg && in->aop != OP_CMP && wreg(in->rm, in->sz) == r;
    }
    if (f == x_alu_ge) {
        return in->aop != OP_CMP && wreg(in->reg, in->sz) == r;
    }
    if (f == x_cdq) {
        return r == R_EDX;
    }
    if (f == x_jcc) {
        return false;
    }
    if (f == x_cmov) {
        return wreg(in->reg, in->sz) == r;
    }
    if (f == x_setcc) {
        return in->is_reg && wreg(in->rm, 1) == r;
    }
    if (f == x_interp && (in->sz & (INTERP_MARK | INTERP_0F)) == (INTERP_MARK | INTERP_0F) &&
        (in->aop == 0x2E || in->aop == 0x2F)) {
        return false; /* comiss: solo flags */
    }
    if (f == x_push_r || f == x_push_i || f == x_ret_in) {
        return r == R_ESP;
    }
    /* v0.20.73: las que caían en "no se sabe" y hacían revisar otra vez la página de todo */
    if (f == x_pop_r) {
        return r == R_ESP || (in->sz == 4 ? in->reg : 8u) == r || in->sz != 4;
    }
    if (f == x_push_e) {
        return r == R_ESP;
    }
    if (f == x_str) {
        return r == R_ESI || r == R_EDI || (in->imm && r == R_ECX) || ((in->aop & 0xFEu) == 0xACu && r == R_EAX);
    }
    if (f == x_leave) {
        return r == R_ESP || r == R_EBP;
    }
    if (f == x_xchg) {
        return wreg(in->reg, in->sz) == r || (in->is_reg && wreg(in->rm, in->sz) == r);
    }
    if (is_grp3(in)) {
        return in->reg >= 4 ? r == R_EAX || r == R_EDX : in->reg >= 2 && in->is_reg && wreg(in->rm, in->sz) == r;
    }
    if (f == x_ftol) {
        return r == R_EAX || r == R_EDX;
    }
    if (f == x_vec) { /* v0.20.66 */
        unsigned fl = k_vec[in->aop].fl;
        return (r == R_EAX && (fl & (VF_EAX | VF_EAXR))) || (r == R_ESP && (in->rm || (fl & VF_COLA))) || (r == R_ESI && (fl & VF_COLA));
    }
    if (fp_flag_neutral(in)) {
        unsigned op = in->aop;
        if (in->sz & INTERP_0F) {
            if (op == 0x2C || op == 0x2D || op == 0x50 || op == 0xC5 || op == 0xD7) {
                return in->reg == r;
            }
            if (op == 0x7E) {
                return in->is_reg && in->rm == r;
            }
            return false;
        }
        return op == 0xDF && in->is_reg && in->reg == 4 && r == R_EAX; /* fnstsw ax */
    }
    return true;
}


/* v0.18.86: el operando de memoria de una instrucción que puede usar la
 * página guardada: el del modrm, o la pila de push / pop / call / ret */
typedef struct {
    uint8_t base, index, scale;
    int32_t disp;
} PcRef;

static bool pc_stack_op(const Insn *in)
{
    InsnFn f = in->fn;
    return (f == x_push_r && in->sz == 4 && in->reg != R_ESP) || (f == x_push_i && in->sz == 4) ||
           (f == x_pop_r && in->sz == 4 && in->reg != R_ESP) || f == x_call || (f == x_ret && in->imm < 4092) || f == x_ret_in;
}

static bool pc_ref(const Insn *in, PcRef *r)
{
    if (pc_cand_insn(in)) {
        *r = (PcRef){in->base, in->index, in->scale, (int32_t)in->disp};
        return true;
    }
    if (pc_stack_op(in)) {
        InsnFn f = in->fn;
        *r = (PcRef){R_ESP, NOREG, 0, (f == x_pop_r || f == x_ret || f == x_ret_in) ? 0 : -4};
        return true;
    }
    return false;
}

/* v0.18.86: ¿cambia ESP en una cantidad fija (y nada más de ESP)? */
static bool esp_adjust(const Insn *x, int32_t *delta)
{
    InsnFn f = x->fn;
    if ((f == x_push_r && x->sz == 4 && x->reg != R_ESP) || (f == x_push_i && x->sz == 4)) {
        *delta = -4;
        return true;
    }
    if (f == x_pop_r && x->sz == 4 && x->reg != R_ESP) {
        *delta = 4;
        return true;
    }
    if (f == x_ret_in) {
        *delta = 4 + (int32_t)x->imm;
        return true;
    }
    if (f == x_vec) {
        *delta = k_vec[x->aop].fl & VF_COLA ? 0x30 : 4 * x->rm;
        return true;
    }
    if (f == x_alu_ei && x->is_reg && x->rm == R_ESP && x->sz == 4 && (x->aop == OP_ADD || x->aop == OP_SUB) &&
        (x->imm < 0x10000u || x->imm > 0xFFFF0000u)) {
        *delta = x->aop == OP_ADD ? (int32_t)x->imm : -(int32_t)x->imm;
        return true;
    }
    if (f == x_lea && x->sz == 4 && x->reg == R_ESP && x->base == R_ESP && x->index == NOREG && !x->fs) {
        *delta = (int32_t)x->disp;
        return true;
    }
    return false;
}

/* ¿Vale la pena fijarla en la instrucción i? (otra más adelante la usaría) */
static bool pc_worth(const Block *b, unsigned i)
{
    PcRef a, r;
    if (!pc_ref(&b->in[i], &a)) {
        return false;
    }
    int32_t cum = 0, dl;
    if (a.base == R_ESP && a.index == NOREG && esp_adjust(&b->in[i], &dl)) {
        cum = dl;
    }
    for (unsigned j = i + 1; j < b->n && j < i + 24; j++) {
        const Insn *x = &b->in[j];
        if (pc_ref(x, &r) && r.base == a.base && r.index == a.index && (a.index == NOREG || r.scale == a.scale)) {
            int32_t d = r.disp + cum - a.disp;
            if (d > -4000 && d < 4000) {
                return true;
            }
        }
        if (a.base == R_ESP && a.index == NOREG && esp_adjust(x, &dl)) {
            cum += dl; /* la misma página sigue valiendo, con ESP corrido */
            continue;
        }
        if ((a.base != NOREG && pc_writes(x, a.base)) || (a.index != NOREG && pc_writes(x, a.index))) {
            return false;
        }
    }
    return false;
}

/* Antes de la consulta de la página de w9: si la de antes sirve, x10/x11
 * salen de x27/w28 y se salta la consulta (devuelve ese salto). */
static const uint8_t k_pc_base[2] = {27, 29}, k_pc_off[2] = {28, 25};

static void pc_drop_all(Em *e)
{
    e->pc[0].live = e->pc[1].live = false;
}

/* Antes de la consulta de la página de w9: si una de las guardadas sirve,
 * x10/x11 salen de ella y se salta la consulta (devuelve ese salto). *est:
 * en cuál fijarla después (-1: en ninguna). */
static uint32_t *pc_pre(Em *e, bool write, unsigned n, int *est)
{
    *est = -1;
    bool stack = e->pc_stack;
    e->pc_stack = false;
    if (!e->pc_cand || (!stack && (e->ea_mark != e->p || e->ea_in != e->cur_in))) {
        return NULL;
    }
    e->pc_cand = false;
    PcRef rf;
    if (!pc_ref(e->cur_in, &rf)) {
        return NULL;
    }
    const PcRef *in = &rf;
    for (int k = 0; k < 2; k++) {
        if (!(e->pc[k].live && in->base == e->pc[k].base && in->index == e->pc[k].index &&
              (in->index == NOREG || in->scale == e->pc[k].scale) && (!write || e->pc[k].wr))) {
            continue;
        }
        int32_t d = in->disp - e->pc[k].d0;
        if (d > -4096 && d < 4096) {
            if (d >= 0) {
                addwi(e, W11, k_pc_off[k], (uint32_t)d);
            } else {
                subwi(e, W11, k_pc_off[k], (uint32_t)-d);
            }
            cmpwi(e, W11, 0x1000u - n);
            uint32_t *miss = fwd_bcond(e, COND_HI);
            movx_r(e, W10, k_pc_base[k]);
            uint32_t *hit = fwd_b(e);
            patch(e, miss);
            e->pc[k].stamp = ++e->pc_clock;
            return hit;
        }
    }
    if (pc_worth(e->cur_b, e->cur_i)) {
        /* la que no vale, o la que se usó hace más; la de la misma base se reemplaza */
        int v = !e->pc[0].live ? 0 : !e->pc[1].live ? 1 : e->pc[0].stamp <= e->pc[1].stamp ? 0 : 1;
        for (int k = 0; k < 2; k++) {
            if (e->pc[k].live && e->pc[k].base == in->base && e->pc[k].index == in->index) {
                v = k;
            }
        }
        *est = v;
    }
    return NULL;
}

static void pc_post(Em *e, uint32_t *hit, int est, bool write)
{
    if (est >= 0) {
        movx_r(e, k_pc_base[est], W10);
        mov_w(e, k_pc_off[est], W11);
        PcRef rf;
        pc_ref(e->cur_in, &rf);
        const PcRef *in = &rf;
        e->pc[est].live = true;
        e->pc[est].wr = write;
        e->pc[est].base = in->base;
        e->pc[est].index = in->index;
        e->pc[est].scale = in->scale;
        e->pc[est].d0 = in->disp;
        e->pc[est].stamp = ++e->pc_clock;
        e->pc[est].est[(e->cur_i >> 6) & 3] |= 1ull << (e->cur_i & 63);
    }
    patch(e, hit);
}
/* lea: al registro del x86 (sin segmento) */
static void emit_ea_to(Em *e, const Insn *in, int dst) { emit_ea_at(e, in, false, dst); }

/* v0.22.14: ¿cambia el registro r en una cantidad fija, y nada más de él? */
static bool reg_adjust(const Insn *x, unsigned r, int32_t *delta)
{
    if (r == R_ESP) {
        return esp_adjust(x, delta);
    }
    if (x->sz != 4) {
        return false;
    }
    InsnFn f = x->fn;
    if (f == x_alu_ei && x->is_reg && x->rm == r && (x->aop == OP_ADD || x->aop == OP_SUB) &&
        (x->imm < 0x1000u || x->imm > 0xFFFFF000u)) {
        *delta = x->aop == OP_ADD ? (int32_t)x->imm : -(int32_t)x->imm;
        return true;
    }
    if (f == x_incdec && x->is_reg && x->rm == r) {
        *delta = x->aop ? -1 : 1;
        return true;
    }
    if (f == x_lea && x->reg == r && x->base == r && x->index == NOREG && !x->fs && (int32_t)x->disp > -4096 &&
        (int32_t)x->disp < 4096) {
        *delta = (int32_t)x->disp;
        return true;
    }
    return false;
}

/* ¿Escribe en su operando de memoria? (de las de pc_cand_insn y otras) */
static bool mem_writes(const Insn *x)
{
    InsnFn f = x->fn;
    if (f == x_mov_eg || f == x_mov_ei || f == x_movd_store || f == x_movq_store || f == x_incdec || f == x_shift ||
        f == x_setcc) {
        return true;
    }
    if (f == x_alu_eg || f == x_alu_ei) {
        return x->aop != OP_CMP;
    }
    if (f == x_interp && (x->sz & INTERP_MARK)) {
        unsigned op = x->aop;
        if (x->sz & INTERP_0F) {
            return op == 0x11 || op == 0x13 || op == 0x17 || op == 0x29 || op == 0x2B || op == 0x7E || op == 0x7F ||
                   op == 0xD6 || op == 0xE7;
        }
        return (op == 0xD9 && (x->reg == 2 || x->reg == 3 || x->reg >= 6)) ||
               ((op == 0xDB || op == 0xDD || op == 0xDF) && x->reg >= 1 && x->reg != 5 && !(op == 0xDD && x->reg == 4));
    }
    return false;
}

/* El operando de memoria [base + disp] (o [disp]) de una instrucción, para hp */
static bool hp_ref(const Insn *x)
{
    InsnFn f = x->fn;
    return !x->is_reg && x->index == NOREG && !x->fs &&
           (pc_cand_insn(x) || f == x_incdec || f == x_shift || f == x_setcc || f == x_push_e || f == x_call_e ||
            f == x_jmp_e);
}

/* Tras la instrucción x: lo que sigue valiendo en hp. seg: su código. */
static void hp_after(Em *e, const Insn *x, const uint32_t *seg)
{
    int32_t dl;
    if (e->hp_at && !e->full) {
        /* un salto de antes de prepararlo (a su camino lento, que vuelve al
         * final de la instrucción) se lo brinca: no sirve para las que siguen */
        for (const uint32_t *p = seg; p < e->hp_at; p++) {
            uint32_t w = *p;
            int32_t d;
            if ((w & 0xFC000000u) == 0x14000000u) {
                d = (int32_t)(w << 6) >> 6;
            } else if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) {
                d = (int32_t)(w << 8) >> 13;
            } else if ((w & 0x7E000000u) == 0x36000000u) {
                d = (int32_t)(w << 13) >> 18;
            } else {
                continue;
            }
            bool out = false;
            for (unsigned g = 0; g < e->ngmiss && !out; g++) {
                out = e->gmiss[g].at == p; /* sale del bloque: no vuelve aquí */
            }
            if (!out && (!d || p + d > e->hp_at)) {
                e->hp[e->hp_new].live = false;
                break;
            }
        }
    }
    e->hp_at = NULL;
    for (int k = 0; k < 4; k++) {
        if (!e->hp[k].live || e->hp[k].base == NOREG) {
            continue;
        }
        if (reg_adjust(x, e->hp[k].base, &dl)) {
            e->hp[k].d0 -= dl;
            if (e->hp[k].d0 > 0x100000 || e->hp[k].d0 < -0x100000) {
                e->hp[k].live = false;
            }
        } else if (pc_writes(x, e->hp[k].base)) {
            e->hp[k].live = false;
        }
    }
    if (x->fn == x_kcall) { /* el kernel puede cambiar la memoria */
        for (int k = 0; k < 4; k++) {
            e->hp[k].live = false;
        }
    }
}

/* El acceso de cur_in por un registro del host; false: el de siempre. */
static bool hp_access(Em *e, bool write)
{
    const Insn *in = e->cur_in;
    if (!e->grp || !in || in->index != NOREG || in->fs || e->ea_mark != e->p || e->ea_in != in) {
        return false;
    }
    if (e->cur_b->nogrp & (1u << (in->base < 8 ? in->base : 8))) {
        return false; /* v0.20.50: solo los de ese registro */
    }
    bool stk = in->base == R_ESP;
    int32_t d = (int32_t)in->disp;
    for (int k = 0; k < 4; k++) {
        if (!e->hp[k].live || e->hp[k].base != in->base || (write && !e->hp[k].wr)) {
            continue;
        }
        int64_t off = (int64_t)d - e->hp[k].d0;
        if (off > HP_SPAN || off < (stk ? -256 : 0)) {
            continue;
        }
        e->p = e->ea_start; /* w9 no hace falta */
        e->hp[k].stamp = ++e->hp_clock;
        e->fx_h = k;
        e->fx_off = (int32_t)off;
        return true;
    }
    /* ¿cuántos más usarían uno nuevo? */
    const Block *b = e->cur_b;
    int32_t lo = d, hi = d, cum = 0, dl;
    bool wr = write || stk;
    unsigned n = 1;
    if (in->base != NOREG && !reg_adjust(in, in->base, &cum) && pc_writes(in, in->base)) {
        return false;
    }
    for (unsigned j = e->cur_i + 1; j < b->n; j++) {
        const Insn *x = &b->in[j];
        if (x->fn == x_kcall) {
            break;
        }
        if (hp_ref(x) && x->base == in->base) {
            int64_t dj = (int64_t)(int32_t)x->disp + cum;
            int64_t l2 = dj < lo ? dj : lo, h2 = dj > hi ? dj : hi;
            if (h2 - l2 <= HP_SPAN) {
                lo = (int32_t)l2;
                hi = (int32_t)h2;
                n++;
                wr = wr || mem_writes(x);
            }
        }
        if (in->base == NOREG) {
            continue;
        }
        if (reg_adjust(x, in->base, &dl)) {
            cum += dl;
        } else if (pc_writes(x, in->base)) {
            break;
        }
    }
    if (n < (stk ? 3u : 2u)) {
        return false;
    }
    int v = 0;
    for (int k = 0; k < 4; k++) {
        if (!e->hp[k].live) {
            v = k;
            break;
        }
        if (e->hp[k].stamp < e->hp[v].stamp) {
            v = k;
        }
    }
    /* w9 = [base + lo] (o el registro mismo) */
    e->p = e->ea_start;
    e->hp_at = e->p;
    e->hp_new = v;
    int rw = W9;
    if (in->base == NOREG) {
        movw(e, W9, (uint32_t)lo);
    } else if (!lo) {
        rw = k_rmap[in->base];
    } else if (lo > 0 && lo < 4096) {
        addwi(e, W9, k_rmap[in->base], (uint32_t)lo);
    } else if (lo < 0 && lo > -4096) {
        subwi(e, W9, k_rmap[in->base], (uint32_t)-lo);
    } else {
        movw(e, W10, (uint32_t)lo);
        rrr(e, ADDW, W9, k_rmap[in->base], W10);
    }
    if (!stk) {
        uint32_t pg = (uint32_t)lo >> 12;
        if (in->base == NOREG && pg < 4096) {
            E(e, 0x39400000u | pg << 10 | (uint32_t)XFS << 5 | (uint32_t)W13); /* ldrb w13, [x28, #pg] */
        } else {
            lsrw(e, W13, rw, 12);
            ldrb_r(e, W13, XFS, W13);
        }
        if (e->ngmiss < BLK_MAX) {
            e->gmiss[e->ngmiss].at = e->p;
            e->gmiss[e->ngmiss].i = (uint8_t)e->cur_i;
            e->gmiss[e->ngmiss].xd = e->xd_before;
            e->gmiss[e->ngmiss].k = e->k0;
            e->gmiss[e->ngmiss].x87 = false;
            e->gmiss[e->ngmiss++].nzl = e->nzl;
        } else {
            e->full = true; /* a lo sumo uno por instrucción */
        }
        E(e, 0x37000000u | (wr ? 3u : 2u) << 19 | (uint32_t)W13); /* tbnz w13, #2 / #3: esta página o la que sigue */
    }
    E(e, 0x8B204000u | (uint32_t)rw << 16 | (uint32_t)XFLAT << 5 | k_hp[v]); /* add xh, x27, w, uxtw */
    e->hp[v].live = true;
    e->hp[v].wr = wr;
    e->hp[v].base = in->base;
    e->hp[v].d0 = lo;
    e->hp[v].stamp = ++e->hp_clock;
    e->fx_h = v;
    e->fx_off = d - lo;
    return true;
}

/* v0.18.88: con la memoria plana, la página de w9 para n bytes: una mirada a
 * fslow (bit 0: no se puede leer directo; cualquiera: no se puede escribir)
 * y el acceso queda [x27, w9, uxtw] (fx). Cruzar a la página siguiente no se
 * mira: en la ventana es la que sigue. La pila (push, pop, call, ret, [esp +
 * d]) ni siquiera mira: siempre es RAM sin código. */
/* CPU_PILA_MIRA=1: la pila también mira fslow (las pruebas al azar ponen
 * cualquier cosa en ESP; un juego no hace push con ESP fuera de su pila) */
static int g_jit_stk_check = -1;
static void flat_page(Em *e, bool write, unsigned n, uint32_t **slow1, uint32_t **slow2, uint32_t **slow3)
{
    const Insn *in = e->cur_in;
    bool stk = e->pc_stack || (in && e->ea_mark == e->p && e->ea_in == in && in->base == R_ESP &&
                               in->index == NOREG && !in->fs);
    (void)n;
    e->pc_stack = false;
    e->pc_cand = false;
    *slow1 = *slow2 = *slow3 = NULL;
    e->fx_h = -1;
    if (hp_access(e, write)) {
        addx_off(e, W10, k_hp[e->fx_h], e->fx_off); /* acc1 los quita */
        E(e, 0x5280000Bu); /* movz w11, #0 */
        e->fx_at = e->p;
        return;
    }
    if (g_jit_lento == 1) {
        *slow2 = fwd_cb(e, J_CBZ, 31); /* pruebas: siempre el lento */
    } else if (g_jit_lento == 2) {
        *slow2 = e->p;
        E(e, 0x37000000u | 4u << 19 | (uint32_t)W9); /* tbnz w9, #4: la mitad de las veces */
    }
    if (g_jit_stk_check < 0) {
        g_jit_stk_check = getenv("CPU_PILA_MIRA") != NULL;
    }
    if (!stk || g_jit_lento || g_jit_stk_check) {
        uint32_t pg = in ? in->disp >> 12 : 4096;
        if (in && in->base == NOREG && in->index == NOREG && !in->fs && e->ea_in == in && e->ea_mark == e->p && pg < 4096) {
            bool sin_w9 = !g_jit_lento && !e->full; /* v0.20.50: x13 = su página en la ventana, y el resto en el acceso */
            if (sin_w9) {
                e->p = e->ea_start;
            }
            E(e, 0x39400000u | pg << 10 | (uint32_t)XFS << 5 | (uint32_t)W13); /* v0.22.14: ldrb w13, [x28, #pg] */
            if (sin_w9) {
                *slow1 = e->p;
                E(e, 0x37000000u | (write ? 1u : 0u) << 19 | (uint32_t)W13); /* tbnz w13, #0 / #1 */
                E(e, 0x91400000u | pg << 10 | (uint32_t)XFLAT << 5 | 13u); /* add x13, x27, #pg, lsl #12 */
                e->fx_h = 4;
                e->fx_off = (int32_t)(in->disp & 0xFFFu);
                addx_off(e, W10, 13, e->fx_off); /* acc1 los quita */
                E(e, 0x5280000Bu); /* movz w11, #0 */
                e->fx_at = e->p;
                return;
            }
        } else {
            lsrw(e, W13, W9, 12);
            ldrb_r(e, W13, XFS, W13);
        }
        if (write) {
            *slow1 = e->p;
            E(e, 0x37000000u | 1u << 19 | (uint32_t)W13); /* tbnz w13, #1 */
        } else {
            *slow1 = e->p;
            E(e, 0x37000000u | (uint32_t)W13); /* tbnz w13, #0 */
        }
    }
    E(e, MOV_X10_FLAT);
    E(e, MOV_W11_W9);
    e->fx_at = e->p;
}

/* v0.18.87: el operando es una dirección fija (mov eax, [0x404FE0]: las
 * variables globales): la página y el offset se saben al traducir; queda
 * leer la tabla, ver que esté (y que no tenga código si se escribe). */
static int g_jit_pc = -1;
static int g_jit_flat = -1; /* v0.18.88: CPU_SIN_FASTMEM=1 (sin_fastmem.txt): sin la memoria plana */
static unsigned g_jit_flat_fails; /* los vm->flat_fails que ya vio el despachador */
static bool page_const(Em *e, bool write, unsigned n, uint32_t **slow1, uint32_t **slow2, uint32_t **slow3)
{
    const Insn *in = e->cur_in;
    if (!g_jit_pc || e->flat || !in || e->pc_stack || e->ea_mark != e->p || e->ea_in != in || in->base != NOREG ||
        in->index != NOREG || in->fs) {
        return false;
    }
    uint32_t a = in->disp, off = a & 0xFFFu, pg = a >> 12;
    if (off > 0x1000u - n) {
        return false;
    }
    e->pc_cand = false;
    if (pg < 4096) {
        E(e, 0xB9400000u | pg << 10 | (uint32_t)XPT << 5 | (uint32_t)W10); /* ldr w10, [x21, #pg * 4] */
    } else {
        movw(e, W10, pg);
        ldrw_lsl2(e, W10, XPT, W10);
    }
    *slow2 = NULL;
    *slow1 = page_miss(e);
    *slow3 = NULL;
    if (write) {
        ldrb_r(e, W13, XCODE, W10);
        *slow3 = fwd_cb(e, J_CBNZ, W13);
    }
    addx_lsl(e, W10, XRAM, W10, 12);
    movw(e, W11, off);
    return true;
}

/* Página de w9 (4 bytes enteros dentro): x10 = memoria del host, x11 = offset.
 * Si no está (o es de código y se va a escribir) salta al camino lento. */
static void emit_page(Em *e, bool write, uint32_t **slow1, uint32_t **slow2, uint32_t **slow3)
{
    if (e->flat) {
        flat_page(e, write, 4, slow1, slow2, slow3);
        return;
    }
    if (page_const(e, write, 4, slow1, slow2, slow3)) {
        return;
    }
    int est;
    uint32_t *hit = pc_pre(e, write, 4, &est);
    lsrw(e, W10, W9, 12);
    ldrw_lsl2(e, W10, XPT, W10);
    ubfx12(e, W11, W9);
    cmpwi(e, W11, 0xFFC);
    *slow2 = fwd_bcond(e, COND_HI);
    *slow1 = page_miss(e); /* x10 = página + 1: x20 y x22 ya restan 1 */
    *slow3 = NULL;
    if (write) { /* página con código traducido: lo hace la función (vm_touch) */
        ldrb_r(e, W13, XCODE, W10);
        *slow3 = fwd_cb(e, J_CBNZ, W13);
    }
    addx_lsl(e, W10, XRAM, W10, 12);
    pc_post(e, hit, est, write);
}

/* Llamar a la función de siempre de la instrucción i (con sus comprobaciones). */
/* La cabecera antes de las copias de las Insn de un bloque (para la rutina común). */
typedef struct JHdr {
    uint32_t ppage, gen, eip, n; /* v0.22.14: jit_cur apunta a eip */
    uint32_t np, pp[BLK_PAG], pg[BLK_PAG], nada; /* v0.20.65: las de las funciones metidas */
} JHdr;

/* Lo que hace la rutina común (en C): la función de la instrucción i con
 * icount al día, y si hay que salir, k + 1 (k: las del bloque que faltaron). */
/* v0.22.14: los flags del x86 que dicen los de ARM (tipo kind; bits 28..31).
 * Solo se usan los que lee una condición de arm_cond con ese tipo. */
static void nz_to_flags(Cpu *c, unsigned kind, uint32_t nzcv)
{
    bool N = nzcv >> 31 & 1, Z = nzcv >> 30 & 1, C = nzcv >> 29 & 1, V = nzcv >> 28 & 1;
    uint32_t f = 0;
    if (kind == LFK_FCMP) {
        f = V ? F_ZF | F_PF | F_CF : Z ? F_ZF : N ? F_CF : 0;
    } else if (kind == LFK_TP) {
        f = Z ? F_PF : 0;
    } else {
        f = (Z ? F_ZF : 0) | (N ? F_SF : 0) | (V ? F_OF : 0);
        if (kind == LF_SUB || kind == LFK_CMPN) {
            f |= C ? 0 : F_CF;
        } else if (kind == LF_ADD) {
            f |= C ? F_CF : 0;
        }
    }
    c->flags = (c->flags & ~(F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)) | f;
    c->lf_op = LF_NONE;
}

/* Al revés: NZCV como lo habría dejado el camino rápido. */
static uint32_t nz_of_flags(const Cpu *c0, unsigned kind)
{
    static Cpu t; /* solo sus flags (Cpu es grande para la pila) */
    t.flags = c0->flags;
    t.lf_op = c0->lf_op;
    t.lf_sz = c0->lf_sz;
    t.lf_cin = c0->lf_cin;
    t.lf_a = c0->lf_a;
    t.lf_b = c0->lf_b;
    t.lf_res = c0->lf_res;
    flags_sync(&t);
    uint32_t f = t.flags;
    if (kind == LFK_FCMP) {
        return (f & F_PF) ? 3u << 28 : (f & F_ZF) ? 6u << 28 : (f & F_CF) ? 8u << 28 : 2u << 28;
    }
    if (kind == LFK_TP) {
        return (f & F_PF) ? 4u << 28 : 0;
    }
    uint32_t nz = ((f & F_SF) ? 8u << 28 : 0) | ((f & F_ZF) ? 4u << 28 : 0) | ((f & F_OF) ? 1u << 28 : 0);
    if (kind == LF_SUB || kind == LFK_CMPN) {
        nz |= (f & F_CF) ? 0 : 2u << 28;
    } else if (kind == LF_ADD) {
        nz |= (f & F_CF) ? 2u << 28 : 0;
    }
    return nz;
}

static uint32_t jit_slow_i(Cpu *c, const Insn *in, uint32_t iw, uint64_t x23);
static uint32_t jit_nogrp(Cpu *c, const Insn *in, uint32_t iw);
static uint32_t jit_slow_c(Cpu *c, const Insn *in, uint32_t iw, uint64_t x23)
{
    uint32_t r = iw >> 30 & 1u ? jit_nogrp(c, in, iw) : jit_slow_i(c, in, iw, x23);
    unsigned live = iw >> 8 & 0x3Fu, make = iw >> 16 & 0x3Fu;
    if (!r && iw >> 31) { /* v0.22.14: los st que el JIT quiere en float: exactos, o se sale tras ella */
        for (unsigned m = iw >> 22 & 0xFFu, p = 0; m; m >>= 1, p++) {
            if ((m & 1) && !((double)(float)c->fp.st[p] == c->fp.st[p])) {
                r = ((const JHdr *)((const uint8_t *)(in - (iw & 0xFFu)) - sizeof(JHdr)))->n - (iw & 0xFFu);
                break;
            }
        }
    }
    if (r) {
        if (live) {
            nz_to_flags(c, live, (uint32_t)c->jit_nz); /* sale: que no se pierdan */
        }
    } else if (make) {
        c->jit_nz = nz_of_flags(c, make);
    }
    return r;
}

static uint32_t jit_slow_i(Cpu *c, const Insn *in, uint32_t iw, uint64_t x23)
{
    uint32_t i = iw & 0xFFu;
    const JHdr *h = (const JHdr *)((const uint8_t *)(in - i) - sizeof(JHdr));
    if (iw >> 31) {
        c->st_cfb++;
    } else {
        c->st_ccall++;
    }
    uint64_t before = c->jit_b0 - x23 - h->n + i; /* x23 ya tiene restadas las n de este bloque */
    c->icount += before;
    c->eip = in->next;
    in->fn(c, in);
    c->icount -= before;
    if (c->stop != CPU_RUNNING) {
        c->jit_stop_eip = in->start;
        return h->n - i + 1;
    }
    if ((ends_block(in->fn) || in->fn == x_interp || in->fn == x_ret_in || in->fn == x_vec) && c->eip != in->next) {
        return h->n - i; /* saltó: sale tras ella */
    }
    if (c->vm->gen[h->ppage] != h->gen) {
        return h->n - i; /* escribió en el código de este bloque */
    }
    for (uint32_t k = 0; k < h->np; k++) {
        if (c->vm->gen[h->pp[k]] != h->pg[k]) {
            return h->n - i;
        }
    }
    return 0;
}

static uintptr_t em_rx(const Em *e) { return (uintptr_t)g_jit.rx + (uintptr_t)((uint8_t *)e->p - g_jit.rw); }

/* La rutina común: guarda los registros, llama a jit_slow_c(c, x1, w9, x23),
 * los vuelve a cargar y regresa con w0 (se pone una vez al principio del búfer). */
static void emit_slow_stub(Em *e)
{
    E(e, 0xA9BF7BFDu); /* stp x29, x30, [sp, #-16]! */
    E(e, 0xD53B420Au); /* mrs x10, nzcv */
    E(e, 0xF9000000u | (OFF(jit_nz) / 8) << 10 | 19u << 5 | W10); /* str x10, [x19, #jit_nz] */
    regs_spill(e);
    movx_r(e, X0, XC);
    E(e, 0x2A0903E2u); /* mov w2, w9 */
    E(e, 0xAA1703E3u); /* mov x3, x23 */
    movx(e, W9, (uint64_t)(uintptr_t)jit_slow_c);
    E(e, 0xD63F0000u | 9u << 5); /* blr x9 */
    regs_load(e);
    ldrx(e, W10, XC, OFF(jit_nz));
    E(e, 0xD51B420Au); /* msr nzcv, x10 */
    E(e, 0xA8C17BFDu); /* ldp x29, x30, [sp], #16 */
    E(e, 0xD65F03C0u); /* ret */
}

/* La instrucción i por su función de C (camino lento). Etapa 5: antes eran
 * ~40 instrucciones de ARM cada vez; ahora 5 y la rutina común. */
static void emit_call(Em *e, const Block *b, unsigned i, const Vm *vm)
{
    (void)vm;
    if (!e->fallback) {
        ((Block *)b)->slow |= 1ull << (i & 63); /* para el perfil (no el camino de respaldo) */
    }
    /* adr x1, la copia de la Insn (junto al código) */
    /* v0.18.80: los xmm cambiados, a memoria (en el camino lento: los de
     * antes de la instrucción; su propia escritura viene después del salto) */
    if (e->fallback) {
        xc_store(e, e->xc_cd);
        fk_store(e, &e->c_k0);
    } else {
        xc_flush(e);
        InsnFn cf = b->in[i].fn;
        if (cf == x_interp || cf == x_kcall || cf == x_ftol || cf == x_vec) { /* puede ser cualquier cosa del x87 (o cambiar de hilo) */
            fk_lose(e);
        } else {
            fk_flush(e);
        }
    }
    intptr_t d = (intptr_t)(uintptr_t)(e->insn_rx + i) - (intptr_t)em_rx(e);
    E(e, 0x10000000u | ((uint32_t)d & 3u) << 29 | (((uint32_t)(d >> 2)) & 0x7FFFFu) << 5 | 1u);
    movw(e, W9, i | (e->fallback ? 0x80000000u | (uint32_t)(e->c_x87 && e->c_k1.on ? (e->c_k1.fs & e->c_k1.fl) : 0) << 22 | (uint32_t)e->c_nzk << 16 | (uint32_t)e->c_nzl << 8 : (uint32_t)e->nzl << 8));
    intptr_t bl = ((intptr_t)g_jit.slow_rx - (intptr_t)em_rx(e)) >> 2;
    E(e, 0x94000000u | ((uint32_t)bl & 0x3FFFFFFu)); /* bl la rutina común */
    uint32_t *go = fwd_cb(e, J_CBZ, X0);
    E(e, 0x51000400u); /* sub w0, w0, #1: las que faltaron */
    if (e->nexits < sizeof(e->exits) / sizeof(e->exits[0])) {
        e->exits[e->nexits++] = fwd_b(e);
    } else {
        e->full = true;
    }
    patch(e, go);
    if (e->fallback) {
        if (e->c_x87) {
            fk_reload(e, &e->c_k1);
        }
        xc_load(e, e->xc_cl); /* lo que el camino rápido espera tener */
    } else {
        e->xl = 0;
        e->xz = 0;
        e->mm1 = false;
    }
    for (int k = 0; k < 2; k++) {
        if (e->fallback && (e->pc[k].est[(i >> 6) & 3] >> (i & 63) & 1)) {
            movw(e, k_pc_off[k], PC_INVALID); /* v0.18.80: no fijó la página: que nadie la use */
        }
    }
}

/* lf_* de una operación de 32 bits: w9 = a, w10 = b, w11 = res */
_Static_assert(offsetof(Cpu, lf_op) % 4 == 0 && offsetof(Cpu, lf_sz) == offsetof(Cpu, lf_op) + 1 &&
                   offsetof(Cpu, lf_cin) == offsetof(Cpu, lf_op) + 2,
               "lf_op, lf_sz, lf_cin: una palabra");

static void emit_lf(Em *e, unsigned kind)
{
    e->lf_kind = kind;
    if (e->lf_dead) {
        return;
    }
    movw(e, W12, kind | 4u << 8); /* lf_op, lf_sz = 4, lf_cin = 0 de una vez */
    strw(e, W12, XC, OFF(lf_op));
    if (kind != LF_LOGIC) { /* v0.18.66: las lógicas solo usan el resultado (flags_sync, cond) */
        strw(e, W9, XC, OFF(lf_a));
        strw(e, W10, XC, OFF(lf_b));
    }
    strw(e, W11, XC, OFF(lf_res));
}

/* w11 = w9 op w10 y sus flags; devuelve false si la operación no va aquí */
static bool emit_alu_op(Em *e, unsigned aop)
{
    unsigned kind;
    switch (aop) {
    case OP_ADD: rrr(e, ADDW, W11, W9, W10); kind = LF_ADD; break;
    case OP_SUB:
    case OP_CMP: rrr(e, SUBW, W11, W9, W10); kind = LF_SUB; break;
    case OP_AND: rrr(e, ANDW, W11, W9, W10); kind = LF_LOGIC; break;
    case OP_OR: rrr(e, ORRW, W11, W9, W10); kind = LF_LOGIC; break;
    case OP_XOR: rrr(e, EORW, W11, W9, W10); kind = LF_LOGIC; break;
    default: return false;
    }
    emit_lf(e, kind);
    return true;
}

static bool alu_native(unsigned aop) { return aop != OP_ADC && aop != OP_SBB; }

/* El camino lento de la instrucción i (sus saltos en sites; los NULL no
 * cuentan): al final del bloque, y de ahí vuelve aquí. Si no cabe, en línea. */
static void xc_sites(Em *e, uint32_t *const *sites, unsigned n)
{
    for (unsigned k = 0; k < n; k++) {
        if (sites[k] && e->xw_first && sites[k] > e->xw_first) {
            e->xc_bad = true; /* el lento repetiría la instrucción con el xmm ya cambiado */
        }
    }
}

static void slow_cold(Em *e, const Block *b, unsigned i, const Vm *vm, uint32_t *const *sites, unsigned n)
{
    bool any = false;
    for (unsigned k = 0; k < n; k++) {
        any = any || sites[k];
    }
    any = any || e->force_cold;
    if (!any) {
        return; /* v0.22.14: la pila no tiene camino lento */
    }
    xc_sites(e, sites, n);
    unsigned k0 = e->npool;
    if (e->ncold < sizeof(e->cold) / sizeof(e->cold[0]) && e->npool + n <= sizeof(e->pool) / sizeof(e->pool[0])) {
        for (unsigned k = 0; k < n; k++) {
            if (sites[k]) {
                e->pool[e->npool++] = sites[k];
            }
        }
        e->cold[e->ncold].back = e->p;
        e->cold[e->ncold].first = (uint16_t)k0;
        e->cold[e->ncold].n = (uint16_t)(e->npool - k0);
        e->cold[e->ncold].i = (uint16_t)i;
        e->cold[e->ncold].xd = e->xd_before;
        e->cold[e->ncold].xl = e->xl;
        e->cold[e->ncold].nzk = e->nzk;
        e->cold[e->ncold].nzl = e->nzl;
        e->cold[e->ncold].w9 = e->eip_w9;
        e->cold[e->ncold].k0 = e->k0;
        e->cold[e->ncold].k1 = e->k;
        e->cold[e->ncold].x87 = fk_x87(&b->in[i]);
        for (unsigned z = 0; z < e->nzero; z++) {
            if (e->zero[z].cold == ~0u) {
                e->zero[z].cold = e->ncold;
            }
        }
        e->ncold++;
        return;
    }
    if (e->force_cold) {
        e->full = true; /* no debería pasar: sus ceros necesitan el lento aparte */
        return;
    }
    uint32_t *done = fwd_b(e);
    for (unsigned k = 0; k < n; k++) {
        patch(e, sites[k]);
    }
    e->xc_cd = e->xd_before;
    e->xc_cl = e->xl;
    e->c_nzk = e->nzk;
    e->c_nzl = e->nzl;
    e->c_k0 = e->k0;
    e->c_k1 = e->k;
    e->c_x87 = fk_x87(&b->in[i]);
    e->fallback = true;
    emit_call(e, b, i, vm);
    e->fallback = false;
    if (e->eip_w9) {
        ldrw(e, W9, XC, OFF(eip));
    }
    patch(e, done);
}

/* Los caminos lentos guardados: cada uno llama a la función de siempre y
 * vuelve a donde estaba. */
static void emit_colds(Em *e, const Block *b, const Vm *vm)
{
    for (unsigned c = 0; c < e->ncold; c++) {
        for (unsigned k = 0; k < e->cold[c].n; k++) {
            patch(e, e->pool[e->cold[c].first + k]);
        }
        e->xc_cd = e->cold[c].xd;
        e->xc_cl = e->cold[c].xl;
        e->c_nzk = e->cold[c].nzk;
        e->c_nzl = e->cold[c].nzl;
        e->c_k0 = e->cold[c].k0;
        e->c_k1 = e->cold[c].k1;
        e->c_x87 = e->cold[c].x87;
        for (unsigned z = 0; z < e->nzero; z++) {
            if (e->zero[z].cold == c) {
                e->zero[z].slow = e->p;
            }
        }
        e->fallback = true;
        emit_call(e, b, e->cold[c].i, vm);
        e->fallback = false;
        if (e->cold[c].w9) {
            ldrw(e, W9, XC, OFF(eip));
        }
        E(e, 0x14000000u | ((uint32_t)(e->cold[c].back - e->p) & 0x3FFFFFFu)); /* b de vuelta */
    }
    e->ncold = e->npool = 0;
    emit_zeros(e);
    for (unsigned k = 0; k < e->ngmiss; k++) { /* v0.22.14: la comprobación de un grupo */
        patch(e, e->gmiss[k].at);
        xc_store(e, e->gmiss[k].xd);
        fk_store(e, &e->gmiss[k].k);
        intptr_t d = (intptr_t)(uintptr_t)(e->insn_rx + e->gmiss[k].i) - (intptr_t)em_rx(e);
        E(e, 0x10000000u | ((uint32_t)d & 3u) << 29 | (((uint32_t)(d >> 2)) & 0x7FFFFu) << 5 | 1u); /* adr x1 */
        movw(e, W9, e->gmiss[k].i | 0x40000000u | (e->gmiss[k].x87 ? 1u << 22 : 0u) | (uint32_t)e->gmiss[k].nzl << 8);
        intptr_t bl = ((intptr_t)g_jit.slow_rx - (intptr_t)em_rx(e)) >> 2;
        E(e, 0x94000000u | ((uint32_t)bl & 0x3FFFFFFu));
        E(e, 0x51000400u); /* sub w0, w0, #1 */
        if (e->nexits < sizeof(e->exits) / sizeof(e->exits[0])) {
            e->exits[e->nexits++] = fwd_b(e);
        } else {
            e->full = true;
        }
    }
    e->ngmiss = 0;
}

static void then_mov_ge(Em *e, const Insn *in);
/* Una carga de 32 bits de [ea] a w12, o la función de siempre. done: tras ambas. */
static void emit_load_or_call(Em *e, const Block *b, unsigned i, const Vm *vm, void (*then)(Em *, const Insn *))
{
    const Insn *in = &b->in[i];
    uint32_t *s1, *s2, *s3;
    emit_ea(e, in, true);
    emit_page(e, false, &s1, &s2, &s3);
    if (then == then_mov_ge) { /* v0.18.61: directo al registro del x86 */
        acc1(e); ldrw_r(e, k_rmap[in->reg], W10, W11);
    } else {
        acc1(e); ldrw_r(e, W12, W10, W11);
        then(e, in);
    }
    uint32_t *sites[2] = {s1, s2};
    (void)s3;
    slow_cold(e, b, i, vm, sites, 2);
}

static void then_mov_ge(Em *e, const Insn *in) { strw(e, W12, XC, ROFF(in->reg)); }

static void then_alu_ge(Em *e, const Insn *in)
{
    ldrw(e, W9, XC, ROFF(in->reg));
    E(e, 0x2A0003E0u | (uint32_t)W12 << 16 | (uint32_t)W10); /* mov w10, w12 */
    emit_alu_op(e, in->aop);
    if (in->aop != OP_CMP) {
        strw(e, W11, XC, ROFF(in->reg));
    }
}

/* Guardar w<src> en [w9] o la función de siempre. */
static void emit_store_src(Em *e, const Block *b, unsigned i, const Vm *vm, int src)
{
    uint32_t *s1, *s2, *s3;
    emit_page(e, true, &s1, &s2, &s3);
    acc1(e); strw_r(e, src, W10, W11);
    uint32_t *sites[3] = {s1, s2, s3};
    slow_cold(e, b, i, vm, sites, 3);
}

/* v0.20.11: mov [0xFE82xxxx], w<src>: la orden directo a la cola del sonido
 * (CpuPio). Con la cola llena o apagada, la función de siempre. */
static bool emit_pio_store(Em *e, const Block *b, unsigned i, const Vm *vm, int src)
{
    const Insn *in = &b->in[i];
    if (in->base != NOREG || in->index != NOREG || in->fs || (in->disp & 0xFFFF0003u) != CPU_PIO_BASE ||
        cpu_pio_now(in->disp & 0xFFFFu)) {
        return false;
    }
    _Static_assert(offsetof(CpuPio, h) == 0 && offsetof(CpuPio, lim) == 4 && offsetof(CpuPio, q) == 16 && CPU_PIO_LEN == 1024, "CpuPio");
    ldrx(e, W10, XC, OFF(pio));
    ldrw(e, W11, W10, 0);
    ldrw(e, W13, W10, 4);
    rrr(e, SUBW, W13, W13, W11);
    uint32_t *sites[1] = {fwd_cb(e, J_CBZ, W13)};
    movw(e, W9, in->disp & 0xFFFFu);
    E(e, 0xD37D2400u | (uint32_t)W11 << 5 | (uint32_t)W13);                     /* ubfiz x13, x11, #3, #10 */
    E(e, 0x8B000000u | (uint32_t)W13 << 16 | (uint32_t)W10 << 5 | (uint32_t)W13); /* add x13, x10, x13 */
    E(e, 0x29000000u | 4u << 15 | (uint32_t)src << 10 | (uint32_t)W13 << 5 | (uint32_t)W9); /* stp w9, src, [x13, #16] */
    addwi(e, W11, W11, 1);
    E(e, 0x889FFC00u | (uint32_t)W10 << 5 | (uint32_t)W11);                     /* stlr w11, [x10] */
    slow_cold(e, b, i, vm, sites, 1);
    return true;
}
static void emit_store_or_call(Em *e, const Block *b, unsigned i, const Vm *vm) { emit_store_src(e, b, i, vm, W12); }

/* ---- MMX en NEON (2d.3): los registros mm viven en c->fp.mm; v0 = destino,
 * v1 = fuente, v2 de paso. Halo 2 usa MMX sin parar. ---- */

#define MMOFF(n) (OFF(fp.mm) + 8u * (uint32_t)(n))

/* ---- v0.18.80: los xmm en registros (v16 + k) mientras corre el bloque ----
 * Las lecturas y escrituras de c->fp.xmm que piden los emisores (x19 +
 * XO + ...) se vuelven movimientos entre registros de NEON. Se guardan los
 * cambiados antes de cada llamada a C y al salir; tras C se vuelven a leer. */
#define XO OFF(fp.xmm)
#define XV(k) (16 + (k))
static void raw_ldrq(Em *e, int vt, int rn, uint32_t off) { E(e, 0x3DC00000u | ((off / 16) << 10) | (uint32_t)rn << 5 | (uint32_t)vt); }
static void raw_strq(Em *e, int vt, int rn, uint32_t off) { E(e, 0x3D800000u | ((off / 16) << 10) | (uint32_t)rn << 5 | (uint32_t)vt); }
static void vmov16(Em *e, int d, int n) { E(e, 0x4EA01C00u | (uint32_t)n << 16 | (uint32_t)n << 5 | (uint32_t)d); } /* orr vd.16b, vn, vn */
#define MMV(k) (24 + (int)(k)) /* v0.20.35: los mm, igual */
#define MMK(k) (8u + ((unsigned)(k) & 7u)) /* su bit en xl y xd */
static void xc_ldst(Em *e, unsigned k, bool load)
{
    if (k < 8) {
        load ? raw_ldrq(e, XV(k), 19, XO + 16u * k) : raw_strq(e, XV(k), 19, XO + 16u * k);
    } else { /* ldr / str d */
        E(e, (load ? 0xFD400000u : 0xFD000000u) | (MMOFF(k - 8u) / 8u) << 10 | 19u << 5 | (uint32_t)MMV(k - 8u));
    }
}
static void xc_store(Em *e, unsigned m)
{
    for (unsigned k = 0; k < 16; k++) {
        if (m >> k & 1) {
            xc_ldst(e, k, false);
        }
    }
}
static void xc_load(Em *e, unsigned m)
{
    for (unsigned k = 0; k < 16; k++) {
        if (m >> k & 1) {
            xc_ldst(e, k, true);
        }
    }
}
/* guardar los cambiados (siguen cargados) */
static void xc_flush(Em *e)
{
    xc_store(e, e->xd);
    e->xd = 0;
}
/* tras C: lo de c->fp.xmm puede ser otro */
static void xc_drop(Em *e)
{
    xc_flush(e);
    e->xl = 0;
    e->xz = 0;
    e->mm1 = false;
}
static void xc_need(Em *e, unsigned k)
{
    if (!(e->xl >> k & 1)) {
        if (e->xc_locked) {
            e->xc_bad = true; /* una carga a mitad de la instrucción: sin caché */
        }
        xc_ldst(e, k, true);
        e->xl |= (uint16_t)(1u << k);
    }
}
static void xc_wrote(Em *e, unsigned k)
{
    e->xl |= (uint16_t)(1u << k);
    e->xd |= (uint16_t)(1u << k);
    e->xz &= (uint8_t)~(1u << k);
    if (!e->xw_first) {
        e->xw_first = e->p - 1;
    }
}
static bool xc_at(const Em *e, int rn, uint32_t off, unsigned *k, unsigned *sub)
{
    if (!e->xc_on || rn != 19 || off < XO || off >= XO + 128u) {
        return false;
    }
    *k = (off - XO) / 16u;
    *sub = (off - XO) % 16u;
    return true;
}
/* blr x9 a C dentro del código de una instrucción: los cambiados a memoria
 * antes y todos los cargados de vuelta después (en los dos caminos queda igual) */
static void xc_blr(Em *e)
{
    xc_store(e, e->xd);
    E(e, 0xD63F0000u | 9u << 5); /* blr x9 */
    xc_load(e, e->xl);
}
static void ldrq_i(Em *e, int vt, int rn, uint32_t off)
{
    unsigned k, sub;
    if (xc_at(e, rn, off, &k, &sub)) {
        xc_need(e, k);
        vmov16(e, vt, XV(k));
        return;
    }
    raw_ldrq(e, vt, rn, off);
}
static void strq_i(Em *e, int vt, int rn, uint32_t off)
{
    unsigned k, sub;
    if (xc_at(e, rn, off, &k, &sub)) {
        vmov16(e, XV(k), vt);
        xc_wrote(e, k);
        return;
    }
    raw_strq(e, vt, rn, off);
}
static void ldrs_i(Em *e, int vt, int rn, uint32_t off)
{
    unsigned k, sub;
    if (xc_at(e, rn, off, &k, &sub)) {
        xc_need(e, k);
        if (sub == 0) {
            E(e, 0x1E204000u | (uint32_t)XV(k) << 5 | (uint32_t)vt); /* fmov st, sk */
        } else {
            E(e, 0x5E000400u | ((sub / 4u) << 3 | 4u) << 16 | (uint32_t)XV(k) << 5 | (uint32_t)vt); /* mov st, vk.s[i] */
        }
        return;
    }
    E(e, 0xBD400000u | ((off / 4) << 10) | (uint32_t)rn << 5 | (uint32_t)vt);
}
static void strs_i(Em *e, int vt, int rn, uint32_t off)
{
    unsigned k, sub;
    if (xc_at(e, rn, off, &k, &sub)) {
        xc_need(e, k);
        if (!sub && (e->xz >> k & 1)) { /* v0.22.14: arriba ya hay ceros */
            E(e, 0x1E204000u | (uint32_t)vt << 5 | (uint32_t)XV(k)); /* fmov sk, st */
            xc_wrote(e, k);
            e->xz |= (uint8_t)(1u << k);
            return;
        }
        E(e, 0x6E000400u | ((sub / 4u) << 3 | 4u) << 16 | (uint32_t)vt << 5 | (uint32_t)XV(k)); /* mov vk.s[i], vt.s[0] */
        xc_wrote(e, k);
        return;
    }
    E(e, 0xBD000000u | ((off / 4) << 10) | (uint32_t)rn << 5 | (uint32_t)vt);
}
static void ldrd(Em *e, int vt, int rn, uint32_t off)
{
    unsigned k, sub;
    if (xc_at(e, rn, off, &k, &sub) && (sub & 7) == 0) {
        xc_need(e, k);
        if (sub == 0) {
            E(e, 0x1E604000u | (uint32_t)XV(k) << 5 | (uint32_t)vt); /* fmov dt, dk */
        } else {
            E(e, 0x5E000400u | 0x18u << 16 | (uint32_t)XV(k) << 5 | (uint32_t)vt); /* mov dt, vk.d[1] */
        }
        return;
    }
    if (xc_at(e, rn, off, &k, &sub)) {
        e->xc_bad = true;
    }
    E(e, 0xFD400000u | ((off / 8) << 10) | (uint32_t)rn << 5 | (uint32_t)vt);
}
static void strd(Em *e, int vt, int rn, uint32_t off)
{
    unsigned k, sub;
    if (xc_at(e, rn, off, &k, &sub) && (sub & 7) == 0) {
        xc_need(e, k);
        E(e, 0x6E000400u | ((sub / 8u) << 4 | 8u) << 16 | (uint32_t)vt << 5 | (uint32_t)XV(k)); /* mov vk.d[i], vt.d[0] */
        xc_wrote(e, k);
        return;
    }
    if (xc_at(e, rn, off, &k, &sub)) {
        e->xc_bad = true;
    }
    E(e, 0xFD000000u | ((off / 8) << 10) | (uint32_t)rn << 5 | (uint32_t)vt);
}
static void ldrd_r(Em *e, int vt, int rn, int rm) { E(e, 0xFC606800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)vt); }
static void ldrs_r(Em *e, int vt, int rn, int rm) { E(e, 0xBC606800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)vt); }
static void strd_r(Em *e, int vt, int rn, int rm) { E(e, 0xFC206800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)vt); }

/* Como emit_page, para 8 bytes. */
static void emit_page8(Em *e, bool write, uint32_t **slow1, uint32_t **slow2, uint32_t **slow3)
{
    if (e->flat) {
        flat_page(e, write, 8, slow1, slow2, slow3);
        return;
    }
    if (page_const(e, write, 8, slow1, slow2, slow3)) {
        return;
    }
    int est;
    uint32_t *hit = pc_pre(e, write, 8, &est);
    lsrw(e, W10, W9, 12);
    ldrw_lsl2(e, W10, XPT, W10);
    ubfx12(e, W11, W9);
    cmpwi(e, W11, 0xFF8);
    *slow2 = fwd_bcond(e, COND_HI);
    *slow1 = page_miss(e); /* x10 = página + 1: x20 y x22 ya restan 1 */
    *slow3 = NULL;
    if (write) {
        ldrb_r(e, W13, XCODE, W10);
        *slow3 = fwd_cb(e, J_CBNZ, W13);
    }
    addx_lsl(e, W10, XRAM, W10, 12);
    pc_post(e, hit, est, write);
}

/* La operación NEON de 64 bits: vd = va op vb (v0.20.35: en cualquier
 * registro; usa v2 y v3 de paso); false si no la hay. Lo de arriba de vd
 * puede quedar con cualquier cosa: los mm solo se leen de a 64 bits. */
static bool neon_op(Em *e, InsnFn f, const Insn *in, int vd, int va, int vb)
{
    const uint32_t d = (uint32_t)vd, a = (uint32_t)va, b = (uint32_t)vb, abd = b << 16 | a << 5 | d;
#define V3(U, size, opc) (0x0E200400u | (uint32_t)(U) << 29 | (uint32_t)(size) << 22 | (uint32_t)(opc) << 11)
    uint32_t op = 0;
    if (f == x_paddb) op = V3(0, 0, 0x10);
    else if (f == x_paddw) op = V3(0, 1, 0x10);
    else if (f == x_paddd) op = V3(0, 2, 0x10);
    else if (f == x_psubb) op = V3(1, 0, 0x10);
    else if (f == x_psubw) op = V3(1, 1, 0x10);
    else if (f == x_psubd) op = V3(1, 2, 0x10);
    else if (f == x_paddsb) op = V3(0, 0, 0x01);
    else if (f == x_paddsw) op = V3(0, 1, 0x01);
    else if (f == x_psubsb) op = V3(0, 0, 0x05);
    else if (f == x_psubsw) op = V3(0, 1, 0x05);
    else if (f == x_paddusb) op = V3(1, 0, 0x01);
    else if (f == x_paddusw) op = V3(1, 1, 0x01);
    else if (f == x_psubusb) op = V3(1, 0, 0x05);
    else if (f == x_psubusw) op = V3(1, 1, 0x05);
    else if (f == x_pmullw) op = V3(0, 1, 0x13);
    else if (f == x_pcmpeqb) op = V3(1, 0, 0x11);
    else if (f == x_pcmpeqw) op = V3(1, 1, 0x11);
    else if (f == x_pcmpeqd) op = V3(1, 2, 0x11);
    else if (f == x_pcmpgtb) op = V3(0, 0, 0x06);
    else if (f == x_pcmpgtw) op = V3(0, 1, 0x06);
    else if (f == x_pcmpgtd) op = V3(0, 2, 0x06);
    else if (f == x_pminub) op = V3(1, 0, 0x0D);
    else if (f == x_pmaxub) op = V3(1, 0, 0x0C);
    else if (f == x_pminsw) op = V3(0, 1, 0x0D);
    else if (f == x_pmaxsw) op = V3(0, 1, 0x0C);
    else if (f == x_pavgb) op = V3(1, 0, 0x02);
    else if (f == x_pavgw) op = V3(1, 1, 0x02);
#undef V3
    if (op) {
        E(e, op | abd);
        return true;
    }
    if (f == x_mmx_logic) {
        switch (in->aop) {
        case 0xDB: E(e, 0x0E201C00u | abd); return true;                    /* and */
        case 0xDF: E(e, 0x0E601C00u | a << 16 | b << 5 | d); return true;   /* bic vd, vb, va: ~a & b */
        case 0xEB: E(e, 0x0EA01C00u | abd); return true;                    /* orr */
        default: E(e, a == b ? 0x2F00E400u | d : 0x2E201C00u | abd); return true; /* pxor mm, mm: movi #0; eor */
        }
    }
    if (f == x_pmulhw || f == x_pmulhuw) {
        E(e, (f == x_pmulhw ? 0x0E60C000u : 0x2E60C000u) | b << 16 | a << 5 | 2u); /* s/umull v2.4s, va.4h, vb.4h */
        E(e, 0x0F108400u | 2u << 5 | d);                                         /* shrn vd.4h, v2.4s, #16 */
        return true;
    }
    if (f == x_pmaddwd) {
        E(e, 0x0E60C000u | b << 16 | a << 5 | 2u); /* smull v2.4s, va.4h, vb.4h */
        E(e, 0x4EA0BC00u | 2u << 16 | 2u << 5 | d); /* addp vd.4s, v2.4s, v2.4s */
        return true;
    }
    if (f == x_punpck) {
        uint32_t size = (in->aop & 3) == 0 ? 0 : (in->aop & 3) == 1 ? 1 : 2;
        E(e, (in->aop >= 0x68 ? 0x0E007800u : 0x0E003800u) | size << 22 | abd); /* zip2 / zip1 vd, va, vb */
        return true;
    }
    if (f == x_pack) {
        E(e, 0x0E003800u | 3u << 22 | 1u << 30 | b << 16 | a << 5 | 2u); /* zip1 v2.2d, va.2d, vb.2d */
        if (in->aop == 0x63) {
            E(e, 0x0E214800u | 2u << 5 | d);            /* sqxtn vd.8b, v2.8h */
        } else if (in->aop == 0x67) {
            E(e, 0x2E212800u | 2u << 5 | d);            /* sqxtun vd.8b, v2.8h */
        } else {
            E(e, 0x0E614800u | 2u << 5 | d);            /* sqxtn vd.4h, v2.4s */
        }
        return true;
    }
    if (f == x_mmx_shift_r) { /* v0.20.35: la cuenta (64 bits) en vb; de 64 en adelante, 64 */
        uint32_t size = in->aop & 3u;
        bool left = in->aop >= 0xF0, sra = in->aop >= 0xE0 && !left;
        E(e, 0x7EA14800u | b << 5 | 3u);  /* uqxtn s3, db */
        E(e, 0x7E614800u | 3u << 5 | 3u); /* uqxtn h3, s3 */
        E(e, 0x7E214800u | 3u << 5 | 3u); /* uqxtn b3, h3 */
        E(e, 0x0F02E400u | 2u);           /* movi v2.8b, #64 */
        E(e, 0x2E206C00u | 2u << 16 | 3u << 5 | 3u); /* umin v3.8b, v3.8b, v2.8b */
        if (!left) {
            E(e, 0x2E20B800u | 3u << 5 | 3u); /* neg v3.8b, v3.8b */
        }
        E(e, 0x0E010400u | 3u << 5 | 3u); /* dup v3.8b, v3.b[0]: cada carril mira su byte bajo */
        if (size == 3) {
            E(e, 0x7EE04400u | 3u << 16 | a << 5 | d); /* ushl dd, da, d3 */
        } else {
            E(e, (sra ? 0x0E204400u : 0x2E204400u) | size << 22 | 3u << 16 | a << 5 | d); /* sshl / ushl */
        }
        return true;
    }
    return false;
}

static bool is_mmx_op(InsnFn f)
{
    return f == x_paddb || f == x_paddw || f == x_paddd || f == x_psubb || f == x_psubw || f == x_psubd ||
           f == x_paddsb || f == x_paddsw || f == x_psubsb || f == x_psubsw || f == x_paddusb || f == x_paddusw ||
           f == x_psubusb || f == x_psubusw || f == x_pmullw || f == x_pmulhw || f == x_pmulhuw || f == x_pcmpeqb ||
           f == x_pcmpeqw || f == x_pcmpeqd || f == x_pcmpgtb || f == x_pcmpgtw || f == x_pcmpgtd || f == x_pminub ||
           f == x_pmaxub || f == x_pminsw || f == x_pmaxsw || f == x_pavgb || f == x_pavgw || f == x_mmx_logic ||
           f == x_pmaddwd || f == x_punpck || f == x_pack || f == x_mmx_shift_r || f == x_pshufw;
}

/* v0.20.35, los mm en registros: el que tiene mm k (o tmp, cargado), el que
 * recibirá mm k (o v0) y el apunte de que ya está escrito. */
static int mm_reg(Em *e, int tmp, unsigned k)
{
    if (e->xc_on) {
        xc_need(e, MMK(k));
        return MMV(k & 7u);
    }
    ldrd(e, tmp, XC, MMOFF(k & 7u));
    return tmp;
}
static int mm_dst(const Em *e, unsigned k) { return e->xc_on ? MMV(k & 7u) : 0; }
static void mm_put(Em *e, unsigned k)
{
    if (e->xc_on) {
        xc_wrote(e, MMK(k));
    } else {
        strd(e, 0, XC, MMOFF(k & 7u));
    }
}
/* fp.mmx = true (una vez por bloque) */
static void mm_mode(Em *e)
{
    if (!e->mm1) {
        movw(e, W12, 1);
        strb(e, W12, XC, OFF(fp.mmx));
        e->mm1 = true;
    }
}

/* La fuente de 64 bits (registro mm o memoria, en v1): devuelve dónde quedó;
 * con memoria deja en *slow los saltos al camino de respaldo. */
static int mmx_src(Em *e, const Insn *in, uint32_t **s1, uint32_t **s2)
{
    *s1 = *s2 = NULL;
    if (in->is_reg) {
        return mm_reg(e, 1, in->rm);
    }
    uint32_t *s3;
    emit_ea(e, in, true);
    emit_page8(e, false, s1, s2, &s3);
    acc1(e); ldrd_r(e, 1, W10, W11);
    return 1;
}

/* v0.20.35, pshufw: vd = los cuatro de 16 bits de vn en el orden de imm */
static void emit_pshufw(Em *e, int vd, int vn, unsigned imm)
{
    static const struct {
        uint8_t imm;
        bool two; /* de dos fuentes (las dos vn) */
        uint32_t op;
    } T[] = {
        {0xE4, true, 0x0EA01C00u}, /* mov (orr) */
        {0x00, false, 0x0E020400u}, {0x55, false, 0x0E060400u}, {0xAA, false, 0x0E0A0400u}, {0xFF, false, 0x0E0E0400u}, /* dup .4h */
        {0x44, false, 0x0E040400u}, {0xEE, false, 0x0E0C0400u}, /* dup .2s */
        {0x50, true, 0x0E403800u}, {0xFA, true, 0x0E407800u}, /* zip1 zip2 .4h */
        {0x88, true, 0x0E401800u}, {0xDD, true, 0x0E405800u}, /* uzp1 uzp2 */
        {0xA0, true, 0x0E402800u}, {0xF5, true, 0x0E406800u}, /* trn1 trn2 */
        {0x4E, false, 0x0EA00800u}, {0x1B, false, 0x0E600800u}, {0xB1, false, 0x2E600800u}, /* rev64 .2s, rev64 .4h, rev32 .4h */
        {0x39, true, 0x2E001000u}, {0x93, true, 0x2E003000u}, /* ext #2 #6 */
    };
    unsigned bt = 0, best = 9;
    for (unsigned t = 0; t < sizeof(T) / sizeof(T[0]); t++) {
        unsigned miss = 0;
        for (unsigned k = 0; k < 4; k++) {
            miss += (T[t].imm >> (2 * k) & 3u) != (imm >> (2 * k) & 3u);
        }
        if (miss < best) {
            best = miss;
            bt = t;
        }
    }
    int to = best && vd == vn ? 2 : vd; /* con ins detrás hace falta el original */
    E(e, T[bt].op | (T[bt].two ? (uint32_t)vn << 16 : 0u) | (uint32_t)vn << 5 | (uint32_t)to);
    for (unsigned k = 0; k < 4 && best; k++) {
        unsigned l = imm >> (2 * k) & 3u;
        if ((T[bt].imm >> (2 * k) & 3u) != l) {
            E(e, 0x6E000400u | (k << 2 | 2u) << 16 | l << 12 | (uint32_t)vn << 5 | (uint32_t)to); /* ins vto.h[k], vn.h[l] */
        }
    }
    if (to != vd) {
        E(e, 0x1E604000u | (uint32_t)to << 5 | (uint32_t)vd); /* fmov dd, d2 */
    }
}

static void mmx_tail(Em *e, const Block *b, unsigned i, const Vm *vm, uint32_t *s1, uint32_t *s2)
{
    if (!s1) {
        return;
    }
    uint32_t *sites[2] = {s1, s2};
    slow_cold(e, b, i, vm, sites, 2);
}

static bool emit_mmx(Em *e, const Block *b, unsigned i, const Vm *vm)
{
    const Insn *in = &b->in[i];
    InsnFn f = in->fn;
    uint32_t *s1, *s2, *s3;
    int d = mm_dst(e, in->reg);
    if (f == x_pshufw) { /* v0.20.35 */
        int src = mmx_src(e, in, &s1, &s2);
        emit_pshufw(e, d, src, in->imm & 0xFFu);
        mm_put(e, in->reg);
        mmx_tail(e, b, i, vm, s1, s2);
        return true;
    }
    if (is_mmx_op(f)) {
        int src = mmx_src(e, in, &s1, &s2);
        neon_op(e, f, in, d, mm_reg(e, 0, in->reg), src);
        mm_put(e, in->reg);
        mmx_tail(e, b, i, vm, s1, s2);
        return true;
    }
    if (f == x_movq_load) {
        if (in->is_reg) {
            int src = mm_reg(e, 0, in->rm);
            if (src != d) {
                E(e, 0x1E604000u | (uint32_t)src << 5 | (uint32_t)d); /* fmov */
            }
            mm_put(e, in->reg);
            mm_mode(e);
            return true;
        }
        emit_ea(e, in, true);
        emit_page8(e, false, &s1, &s2, &s3);
        acc1(e); ldrd_r(e, d, W10, W11);
        mm_put(e, in->reg);
        mm_mode(e);
        mmx_tail(e, b, i, vm, s1, s2);
        return true;
    }
    if (f == x_movq_store) {
        int src = mm_reg(e, 0, in->reg);
        if (in->is_reg) {
            d = mm_dst(e, in->rm);
            if (src != d) {
                E(e, 0x1E604000u | (uint32_t)src << 5 | (uint32_t)d);
            }
            mm_put(e, in->rm);
            return true;
        }
        emit_ea(e, in, true);
        emit_page8(e, true, &s1, &s2, &s3);
        acc1(e); strd_r(e, src, W10, W11);
        uint32_t *sites[3] = {s1, s2, s3};
        slow_cold(e, b, i, vm, sites, 3);
        return true;
    }
    if (f == x_movd_load) {
        if (in->is_reg) {
            E(e, 0x1E270000u | (uint32_t)k_rmap[in->rm & 7u] << 5 | (uint32_t)d); /* fmov sd, wR (el resto en 0) */
            s1 = s2 = NULL;
        } else {
            emit_ea(e, in, true);
            emit_page(e, false, &s1, &s2, &s3);
            acc1(e); ldrs_r(e, d, W10, W11);
        }
        mm_put(e, in->reg);
        mm_mode(e);
        mmx_tail(e, b, i, vm, s1, s2);
        return true;
    }
    if (f == x_movd_store) {
        int src = mm_reg(e, 0, in->reg);
        if (in->is_reg) {
            E(e, 0x1E260000u | (uint32_t)src << 5 | (uint32_t)k_rmap[in->rm & 7u]); /* fmov wR, sN: la mitad baja */
            return true;
        }
        E(e, 0x1E260000u | (uint32_t)src << 5 | W12);
        emit_ea(e, in, true);
        emit_store_or_call(e, b, i, vm);
        return true;
    }
    if (f == x_mmx_shift_i) {
        unsigned bits = in->sz * 8u, cnt = in->imm, kind = in->reg;
        uint32_t n = (uint32_t)mm_reg(e, 0, in->rm), dn;
        d = mm_dst(e, in->rm);
        dn = n << 5 | (uint32_t)d;
        if (bits == 64) {
            if (cnt >= 64) {
                E(e, 0x2F00E400u | (uint32_t)d); /* movi dd, #0 */
            } else if (cnt) {
                if (kind == 2) {
                    E(e, 0x7F000400u | (128u - cnt) << 16 | dn); /* ushr dd, dn, #cnt */
                } else {
                    E(e, 0x5F005400u | (64u + cnt) << 16 | dn);  /* shl dd, dn, #cnt */
                }
            } else {
                return true; /* no cambia nada */
            }
        } else if (cnt >= bits && kind != 4) {
            E(e, 0x2F00E400u | (uint32_t)d);
        } else {
            unsigned c2 = cnt >= bits ? bits - 1 : cnt;
            if (!c2) {
                return true;
            }
            if (kind == 6) {
                E(e, 0x0F005400u | (bits + c2) << 16 | dn);      /* shl vd.4h/2s, vn, #c2 */
            } else {
                E(e, (kind == 4 ? 0x0F000400u : 0x2F000400u) | (2 * bits - c2) << 16 | dn); /* sshr / ushr */
            }
        }
        mm_put(e, in->rm);
        return true;
    }
    return false;
}

/* v0.20.35: antes de la instrucción, a registros los mm y xmm que lee (en
 * los dos caminos, el rápido y el lento, tienen que estar los mismos) */
static void xc_pre(Em *e, const Insn *in)
{
    InsnFn f = in->fn;
    unsigned g = in->reg & 7u, m = in->rm & 7u;
    if (is_mmx_op(f)) {
        if (f != x_pshufw) {
            xc_need(e, MMK(g));
        }
        if (in->is_reg) {
            xc_need(e, MMK(m));
        }
    } else if (f == x_movq_load) {
        if (in->is_reg) {
            xc_need(e, MMK(m));
        }
    } else if (f == x_movq_store || f == x_movd_store) {
        xc_need(e, MMK(g));
    } else if (f == x_mmx_shift_i) {
        xc_need(e, MMK(m));
    }
    if (f != x_interp || (in->sz & (INTERP_MARK | INTERP_0F)) != (INTERP_MARK | INTERP_0F) ||
        (in->sz & (INTERP_P66 | INTERP_PF2)) || in->aop == 0x18) { /* v0.18.86: prefetch no usa xmm */
        return;
    }
    unsigned op = in->aop;
    bool ss = (in->sz & INTERP_PF3) != 0;
    switch (op) {
    case 0x2A: /* cvtpi2ps, cvtsi2ss */
        xc_need(e, g);
        if (in->is_reg && !ss) {
            xc_need(e, MMK(m));
        }
        return;
    case 0x2C: case 0x2D: case 0x50: /* cvt(t)ps2pi, cvt(t)ss2si, movmskps: solo leen el xmm */
        if (in->is_reg) {
            xc_need(e, m);
        }
        return;
    case 0xC4: /* pinsrw */
        xc_need(e, MMK(g));
        return;
    case 0xF6: /* psadbw */
        xc_need(e, MMK(g));
        if (in->is_reg) {
            xc_need(e, MMK(m));
        }
        return;
    case 0xC5: case 0xD7: /* pextrw, pmovmskb */
        xc_need(e, MMK(m));
        return;
    default:
        break;
    }
    if ((op < 0x10 || op > 0x17) && (op < 0x28 || op > 0x2F) && (op < 0x50 || op > 0x5F) && op != 0xC2 && op != 0xC6) {
        return; /* no usa xmm */
    }
    bool full = (op == 0x10 || op == 0x28) && (!in->is_reg || !ss);
    if (!full) {
        xc_need(e, g);
    }
    if (in->is_reg) {
        xc_need(e, m);
    }
}

/* ---- 2d.3: más instrucciones en código nativo ---- */

static void ldrb_i(Em *e, int rt, int rn, uint32_t off)
{
    if (reg_off(rn, off)) { /* ubfx wt, wR, #8*(off%4), #8 */
        uint32_t lsb = 8u * (off & 3u);
        E(e, 0x53000000u | lsb << 16 | (lsb + 7u) << 10 | (uint32_t)k_rmap[off / 4] << 5 | (uint32_t)rt);
        return;
    }
    E(e, 0x39400000u | (off << 10) | (uint32_t)rn << 5 | (uint32_t)rt);
}
static void ldrh_i(Em *e, int rt, int rn, uint32_t off)
{
    if (reg_off(rn, off)) { /* uxth */
        E(e, 0x53000000u | 0u << 16 | 15u << 10 | (uint32_t)k_rmap[off / 4] << 5 | (uint32_t)rt);
        return;
    }
    E(e, 0x79400000u | ((off / 2) << 10) | (uint32_t)rn << 5 | (uint32_t)rt);
}
static void strh_i(Em *e, int rt, int rn, uint32_t off)
{
    if (reg_off(rn, off)) { /* bfi wR, wt, #0, #16 */
        E(e, 0x33000000u | 0u << 16 | 15u << 10 | (uint32_t)rt << 5 | k_rmap[off / 4]);
        return;
    }
    E(e, 0x79000000u | ((off / 2) << 10) | (uint32_t)rn << 5 | (uint32_t)rt);
}
static void ldrh_r(Em *e, int rt, int rn, int rm) { E(e, 0x78606800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rt); }
static void strb_r(Em *e, int rt, int rn, int rm) { E(e, 0x38206800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rt); }
static void strh_r(Em *e, int rt, int rn, int rm) { E(e, 0x78206800u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rt); }

/* Como emit_page, para un acceso de n bytes. */
static void emit_page_n(Em *e, bool write, unsigned n, uint32_t **slow1, uint32_t **slow2, uint32_t **slow3)
{
    if (e->flat) {
        flat_page(e, write, n, slow1, slow2, slow3);
        return;
    }
    if (page_const(e, write, n, slow1, slow2, slow3)) {
        return;
    }
    int est;
    uint32_t *hit = pc_pre(e, write, n, &est);
    lsrw(e, W10, W9, 12);
    ldrw_lsl2(e, W10, XPT, W10);
    ubfx12(e, W11, W9);
    *slow2 = NULL;
    if (n > 1) { /* v0.18.71: un byte nunca cruza de página */
        cmpwi(e, W11, 0x1000 - n);
        *slow2 = fwd_bcond(e, COND_HI);
    }
    *slow1 = page_miss(e); /* x10 = página + 1: x20 y x22 ya restan 1 */
    *slow3 = NULL;
    if (write) {
        ldrb_r(e, W13, XCODE, W10);
        *slow3 = fwd_cb(e, J_CBNZ, W13);
    }
    addx_lsl(e, W10, XRAM, W10, 12);
    pc_post(e, hit, est, write);
}

/* Dónde está un registro de 8 bits (AL..BH) dentro de c->r. */
static uint32_t r8off(unsigned r) { return r < 4 ? ROFF(r) : ROFF(r - 4) + 1; }

static void fallback_tail(Em *e, const Block *b, unsigned i, const Vm *vm, uint32_t *done, uint32_t *s1,
                          uint32_t *s2, uint32_t *s3)
{
    if (!e->full && done == e->p - 1) { /* el "b done" que se acaba de poner: no hace falta */
        e->p--;
        uint32_t *sites[3] = {s1, s2, s3};
        slow_cold(e, b, i, vm, sites, 3);
        return;
    }
    uint32_t *sites[3] = {s1, s2, s3};
    xc_sites(e, sites, 3);
    patch(e, s1);
    patch(e, s2);
    if (s3) {
        patch(e, s3);
    }
    e->xc_cd = e->xd_before;
    e->xc_cl = e->xl;
    e->c_nzk = e->nzk;
    e->c_nzl = e->nzl;
    e->c_k0 = e->k0;
    e->c_k1 = e->k;
    e->c_x87 = fk_x87(&b->in[i]);
    e->fallback = true;
    emit_call(e, b, i, vm);
    e->fallback = false;
    if (e->eip_w9) {
        ldrw(e, W9, XC, OFF(eip));
    }
    patch(e, done);
}

/* jcc tras cmp/sub/test/and/or/xor de 32 bits hechos aquí: los flags de
 * ARM64 dicen lo mismo (con el carry al revés). -1: no se puede. */
/* NZCV de ARM con lo que dejó la anterior en lf_* (para la condición de arm_cond) */
static void nzcv_of(Em *e, unsigned kind)
{
    if (kind == LF_SUB) {
        ldrw(e, W9, XC, OFF(lf_a));
        ldrw(e, W10, XC, OFF(lf_b));
        cmpw(e, W9, W10);
    } else if (kind == LF_ADD) {
        ldrw(e, W9, XC, OFF(lf_a));
        ldrw(e, W10, XC, OFF(lf_b));
        E(e, 0x2B0A013Fu); /* cmn w9, w10 */
    } else if (kind == LF_DEC) {
        ldrw(e, W9, XC, OFF(lf_a));
        cmpwi(e, W9, 1);
    } else if (kind == LF_INC) {
        ldrw(e, W9, XC, OFF(lf_a));
        E(e, 0x3100041Fu | (uint32_t)W9 << 5); /* cmn w9, #1 */
    } else {
        ldrw(e, W11, XC, OFF(lf_res));
        E(e, 0x6A0B017Fu); /* tst w11, w11 */
    }
}

static int arm_cond(unsigned kind, unsigned x86)
{
    static const int sub[16] = {6, 7, 3, 2, 0, 1, 9, 8, 4, 5, -1, -1, 11, 10, 13, 12};
    if (kind == LFK_FCMP) { /* NZCV de fcmp: OF = SF = 0 */
        static const int fc[16] = {16, 14, 11, 10, -1, -1, 13, 12, 16, 14, 6, 7, 16, 14, -1, -1};
        return fc[x86 & 15];
    }
    if (kind == LFK_TZ) {
        return (x86 & 15) == 4 ? 0 : (x86 & 15) == 5 ? 1 : -1;
    }
    if (kind == LFK_TP) {
        return (x86 & 15) == 10 ? 0 : (x86 & 15) == 11 ? 1 : -1;
    }
    if (kind == LFK_CMPN) { /* sin OF, SF ni PF (el resultado es de 8/16 bits) */
        static const int cn[16] = {-1, -1, 3, 2, 0, 1, 9, 8, -1, -1, -1, -1, 11, 10, 13, 12};
        return cn[x86 & 15];
    }
    if (kind == LF_ADD) { /* v0.18.86: tras adds, CF = C (jbe / ja no tienen una sola de ARM) */
        static const int ad[16] = {6, 7, 2, 3, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12};
        return ad[x86 & 15];
    }
    if (kind == LF_INC || kind == LF_DEC) { /* v0.18.86: sin las de CF (inc/dec no lo cambian) */
        static const int id[16] = {6, 7, -1, -1, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12};
        return id[x86 & 15];
    }
    if (kind == LF_SHL || kind == LF_SHR || kind == LF_SAR) { /* solo ZF y SF del resultado */
        static const int sh[16] = {-1, -1, -1, -1, 0, 1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1};
        return sh[x86 & 15];
    }
    if (kind == LF_LOGIC) {
        if (x86 == 2) return 16; /* nunca */
        if (x86 == 3) return 14; /* siempre */
        if (x86 == 6) return 0;  /* ZF */
        if (x86 == 7) return 1;
    }
    return sub[x86 & 15];
}

static bool emit_more(Em *e, const Block *b, unsigned i, const Vm *vm, unsigned prev_kind)
{
    const Insn *in = &b->in[i];
    InsnFn f = in->fn;
    uint32_t *s1, *s2, *s3;
    if (f == x_jcc && prev_kind == LFK_FCMP && e->nzcv_prev == LFK_FCMP) {
        /* v0.18.80: jcc tras comiss/ucomiss: NZCV de fcmp. OF = SF = 0 */
        static const int8_t fc[16] = {16, 14, 11, 10, -1, -1, 13, 12, 16, 14, 6, 7, 16, 14, -1, -1};
        int cc = fc[in->aop & 15];
        if (cc < 0) {
            return false;
        }
        if (i + 1 < b->n && in->imm == in->next) {
            e->jcc_none = true;
            return true;
        }
        if (i + 1 == b->n && g_link_on && cc != 14 && cc != 16) {
            e->fj = true;
            e->fj_cc = cc;
            e->fj_taken = in->imm;
            e->fj_next = in->next;
            return true;
        }
        if (i + 1 < b->n && cc != 14 && cc != 16) {
            e->jcc_site = fwd_bcond(e, cc);
            e->nzcv = prev_kind; /* un b.cond no lo toca: otro jcc detrás lo usa */
            return true;
        }
        movw(e, W12, in->next);
        if (cc == 14) {
            movw(e, W12, in->imm);
        } else if (cc != 16) {
            movw(e, W13, in->imm);
            E(e, 0x1A800000u | (uint32_t)W12 << 16 | (uint32_t)cc << 12 | (uint32_t)W13 << 5 | (uint32_t)W12); /* csel */
        }
        strw(e, W12, XC, OFF(eip));
        return true;
    }
    if (f == x_jcc && (prev_kind == LF_SUB || prev_kind == LF_LOGIC || prev_kind == LF_INC || prev_kind == LF_DEC || prev_kind == LF_ADD ||
                       ((prev_kind == LFK_TZ || prev_kind == LFK_CMPN || prev_kind == LFK_TP) && e->nzcv_prev == prev_kind) ||
                       prev_kind == LF_SHL || prev_kind == LF_SHR || prev_kind == LF_SAR)) {
        int cc = arm_cond(prev_kind, in->aop);
        if (cc < 0) {
            return false;
        }
        if (i + 1 < b->n && in->imm == in->next) {
            e->jcc_none = true; /* salta a la siguiente: no hace nada */
            return true;
        }
        if (i + 1 == b->n && g_link_on && cc != 14 && cc != 16) {
            /* v0.18.61: el último: dos salidas fijas (jit_compile) */
            if (e->nzcv_prev != prev_kind) {
                nzcv_of(e, prev_kind);
            }
            e->fj = true;
            e->fj_cc = cc;
            e->fj_taken = in->imm;
            e->fj_next = in->next;
            return true;
        }
        if (i + 1 < b->n && cc != 14 && cc != 16) {
            /* v0.18.61: a mitad del bloque, un b.cond a la salida (que pone
             * el EIP); si no salta, sigue sin tocar nada */
            if (e->nzcv_prev != prev_kind) {
                nzcv_of(e, prev_kind);
            }
            e->jcc_site = fwd_bcond(e, cc);
            e->nzcv = prev_kind; /* un b.cond no lo toca: otro jcc detrás lo usa */
            return true;
        }
        movw(e, W12, in->next);
        if (cc == 14) {
            movw(e, W12, in->imm);
        } else if (cc != 16) {
            if (e->nzcv_prev != prev_kind) { /* si no, los flags de ARM ya son los de la anterior */
                nzcv_of(e, prev_kind);
            }
            movw(e, W13, in->imm);
            E(e, 0x1A800000u | (uint32_t)W12 << 16 | (uint32_t)cc << 12 | (uint32_t)W13 << 5 | (uint32_t)W12); /* csel w12, w13, w12, cc */
        }
        strw(e, W12, XC, OFF(eip));
        return true;
    }
    if (f == x_movx && in->sz == 4 && (in->aop == 1 || in->aop == 2)) {
        bool sx = in->imm != 0;
        if (in->is_reg) {
            if (in->aop == 1) {
                ldrb_i(e, W12, XC, r8off(in->rm));
            } else {
                ldrh_i(e, W12, XC, ROFF(in->rm));
            }
            s1 = s2 = NULL;
        } else {
            emit_ea(e, in, true);
            emit_page_n(e, false, in->aop, &s1, &s2, &s3);
            if (in->aop == 1) {
                acc1(e); ldrb_r(e, W12, W10, W11);
            } else {
                acc1(e); ldrh_r(e, W12, W10, W11);
            }
        }
        if (sx) {
            E(e, (in->aop == 1 ? 0x13001C00u : 0x13003C00u) | (uint32_t)W12 << 5 | (uint32_t)W12); /* sxtb / sxth */
        }
        strw(e, W12, XC, ROFF(in->reg));
        if (s1) {
            uint32_t *done = fwd_b(e);
            fallback_tail(e, b, i, vm, done, s1, s2, NULL);
        }
        return true;
    }
    if ((f == x_mov_ge || f == x_mov_eg || f == x_mov_ei) && (in->sz == 1 || in->sz == 2)) {
        unsigned n = in->sz;
        uint32_t ro = n == 1 ? r8off(in->reg) : ROFF(in->reg);
        if (f == x_mov_ge) { /* registro <- E */
            if (in->is_reg) {
                if (n == 1) {
                    ldrb_i(e, W12, XC, r8off(in->rm));
                    strb(e, W12, XC, ro);
                } else {
                    ldrh_i(e, W12, XC, ROFF(in->rm));
                    strh_i(e, W12, XC, ro);
                }
                return true;
            }
            emit_ea(e, in, true);
            emit_page_n(e, false, n, &s1, &s2, &s3);
            if (n == 1) {
                acc1(e); ldrb_r(e, W12, W10, W11);
                strb(e, W12, XC, ro);
            } else {
                acc1(e); ldrh_r(e, W12, W10, W11);
                strh_i(e, W12, XC, ro);
            }
            uint32_t *done = fwd_b(e);
            fallback_tail(e, b, i, vm, done, s1, s2, NULL);
            return true;
        }
        /* E <- registro o inmediato */
        if (f == x_mov_eg) {
            if (n == 1) {
                ldrb_i(e, W12, XC, ro);
            } else {
                ldrh_i(e, W12, XC, ro);
            }
        } else {
            movw(e, W12, in->imm & (n == 1 ? 0xFFu : 0xFFFFu));
        }
        if (in->is_reg) {
            if (n == 1) {
                strb(e, W12, XC, r8off(in->rm));
            } else {
                strh_i(e, W12, XC, ROFF(in->rm));
            }
            return true;
        }
        emit_ea(e, in, true);
        emit_page_n(e, true, n, &s1, &s2, &s3);
        if (n == 1) {
            acc1(e); strb_r(e, W12, W10, W11);
        } else {
            acc1(e); strh_r(e, W12, W10, W11);
        }
        uint32_t *done = fwd_b(e);
        fallback_tail(e, b, i, vm, done, s1, s2, s3);
        return true;
    }
    return false;
}

#include "cpu_jit_fp.inc"

/* Una instrucción; true si puede quedar en código nativo (EIP sin poner;
 * su camino lento pone el mismo next). false: la función, que pone el EIP. */
/* v0.18.80: SSE/MMX (0F) y x87 que ni leen ni escriben EFLAGS: antes
 * cortaban la búsqueda y los flags de la instrucción de antes se guardaban
 * aunque nadie los leyera (en el código de Halo 2, mucho entre cuentas). */
static bool fp_flag_neutral(const Insn *in)
{
    if (in->fn != x_interp || !(in->sz & INTERP_MARK)) {
        return false;
    }
    unsigned op = in->aop;
    if (in->sz & INTERP_0F) {
        return (op >= 0x10 && op <= 0x18) || (op >= 0x28 && op <= 0x2D) || (op >= 0x50 && op <= 0x7F) || /* 18: prefetch */
               op == 0xC2 || (op >= 0xC4 && op <= 0xC6) || (op >= 0xD0 && op <= 0xFE);
    }
    if (op < 0xD8 || op > 0xDF) {
        return false;
    }
    if (in->is_reg && (op == 0xDB || op == 0xDF) && (in->reg == 5 || in->reg == 6)) {
        return false; /* fcomi / fucomi (y con pop) */
    }
    if (in->is_reg && (op == 0xDA || op == 0xDB) && in->reg < 4) {
        return false; /* fcmov */
    }
    return true;
}

/* v0.18.61: no leen ni escriben los flags (ni en su camino lento) */
static bool lf_neutral(const Insn *in)
{
    InsnFn f = in->fn;
    return f == x_nop || f == x_lea || f == x_mov_ge || f == x_mov_eg || f == x_mov_ei || f == x_movx ||
           f == x_push_r || f == x_push_i || f == x_pop_r || is_mmx_op(f) || f == x_movq_load || f == x_movq_store ||
           f == x_movd_load || f == x_movd_store || f == x_mmx_shift_i || f == x_cdq || f == x_emms ||
           fp_flag_neutral(in);
}

static bool is_fcomi(const Insn *in)
{
    return in->fn == x_interp && (in->sz & (INTERP_MARK | INTERP_0F | 7u)) == INTERP_MARK && in->is_reg &&
           (in->aop == 0xDB || in->aop == 0xDF) && (in->reg == 5 || in->reg == 6);
}

/* pisa todos los flags sin leerlos (alu sin adc/sbb, test; de cualquier
 * tamaño, también con memoria: su camino lento los calcula de cero) */
static bool lf_writer_all(const Insn *in)
{
    InsnFn f = in->fn;
    if (f == x_alu_eg || f == x_alu_ge || f == x_alu_ei) {
        return in->aop != OP_ADC && in->aop != OP_SBB;
    }
    /* v0.18.80: imul (mul_flags) y shl/shr/sar con cuenta fija no nula */
    if (f == x_imul) {
        return true;
    }
    if (f == x_shift) {
        return in->aop >= 4 && in->imm != 0xFF && (in->imm & 31) != 0;
    }
    if (f == x_interp && (in->sz & (INTERP_MARK | INTERP_0F)) == (INTERP_MARK | INTERP_0F) &&
        (in->aop == 0x2E || in->aop == 0x2F) && !(in->sz & (INTERP_PF3 | INTERP_PF2))) {
        return true; /* v0.18.80: (u)comiss / (u)comisd: ZF PF CF y el resto a cero */
    }
    if (is_fcomi(in)) {
        return true; /* v0.22.14 */
    }
    return f == x_test_eg || f == x_test_ei || (is_grp3(in) && (in->reg < 2 || (in->reg >= 3 && in->reg <= 5)));
}

/* v0.20.73: no los leen; si los pisan, no todos o no siempre (un rep de cero vueltas,
 * bt): los de antes pueden hacer falta a la que siga. Caían en "lo que no se
 * conoce lee todo", y cada suma de antes de un movs, leave, neg... guardaba los suyos. */
static bool fl_pasa(const Insn *in)
{
    InsnFn f = in->fn;
    if (f == x_str || f == x_leave || f == x_xchg) {
        return true;
    }
    if (is_grp3(in)) {
        return in->reg == 2; /* not; div e idiv pueden detenerse ahí, con todo a la vista */
    }
    if (f != x_interp || !(in->sz & INTERP_MARK)) {
        return false;
    }
    const unsigned op = in->aop;
    if (in->sz & INTERP_0F) {
        return (op >= 0xC8 && op <= 0xCF) || op == 0xA3 || op == 0xAB || op == 0xB3 || op == 0xBB || op == 0xBA || op == 0xA4 ||
               op == 0xA5 || op == 0xAC || op == 0xAD || op == 0xBC || op == 0xBD || op == 0x31; /* bswap, bt*, shld, shrd, bsf, bsr, rdtsc */
    }
    return (op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF) || (op >= 0x91 && op <= 0x99) || op == 0x8F || op == 0x60 ||
           op == 0x61 || op == 0x90 || op == 0x9B || op == 0xFC || op == 0xFD || op == 0xD7;
}



/* Los flags de la instrucción i no hacen falta si después, en el mismo
 * bloque y antes de que nadie los lea, otra los pisa todos (v0.18.61: no
 * solo la siguiente; puede haber movs, lea, push/pop... en medio). */
/* las que saben no guardar sus flags (e->lf_dead) */
static bool lf_dead_src(const Insn *a)
{
    return lf_writer_all(a) || (a->fn == x_incdec && a->is_reg) || is_rot_reg(a) ||
           (a->fn == x_shift && a->is_reg && a->aop >= 4); /* v0.18.80: también por CL (si es 0 no cambian) */
}

static __attribute__((unused)) bool lf_dead_at(const Block *b, unsigned i)
{
    const Insn *a = &b->in[i];
    if (!lf_dead_src(a)) {
        return false;
    }
    for (unsigned j = i + 1; j < b->n && j < i + 32; j++) {
        if (lf_writer_all(&b->in[j])) {
            return true;
        }
        if (!lf_neutral(&b->in[j])) {
            return false;
        }
    }
    return false;
}

/* ---- v0.18.86: vida de los flags por grupos (CF / los demás), también
 * mirando el código que sigue al bloque ---- */
enum { FL_C = 1u, FL_R = 2u, FL_ALL = 3u };

/* lo que lee una condición del x86 (jcc, setcc, cmov) */
static unsigned fl_cond(unsigned cc)
{
    unsigned k = (cc & 15u) >> 1;
    return k == 1 ? FL_C : k == 3 ? FL_ALL : FL_R;
}

/* rd: grupos que la instrucción lee (o deja pasar si no sabe); wr: los que
 * pisa del todo sin leerlos. Lo que no se conoce lee todo. */
static void fl_info(const Insn *in, unsigned *rd, unsigned *wr)
{
    InsnFn f = in->fn;
    *rd = 0;
    *wr = 0;
    if (lf_writer_all(in) || f == x_ftol || f == x_vec) { /* x_ftol: la de verdad los deja con basura */
        *wr = FL_ALL;
    } else if (f == x_alu_eg || f == x_alu_ge || f == x_alu_ei) { /* adc / sbb */
        *rd = FL_C;
        *wr = FL_ALL;
    } else if (f == x_incdec) {
        *wr = FL_R; /* CF sigue igual */
    } else if (f == x_jcc || f == x_setcc || f == x_cmov) {
        *rd = fl_cond(in->aop);
    } else if (f == x_shift) {
        /* por CL o rotaciones: puede que no cambien (pasan); no pisan nada
         * seguro. rcl / rcr leen CF. */
        if (in->aop == 2 || in->aop == 3) {
            *rd = FL_C;
        }
    } else if (lf_neutral(in) || f == x_jmp || f == x_call || f == x_ret || f == x_call_e || f == x_jmp_e ||
               f == x_kcall || f == x_push_e || f == x_ret_in || fl_pasa(in)) {
        /* no los tocan */
    } else {
        *rd = FL_ALL;
    }
}

/* Decodifica la instrucción de eip sin tocar los bloques (false: no se puede). */
static bool fl_decode(Cpu *c, uint32_t eip, Insn *in)
{
    uint32_t e = c->vm->pt[eip >> 12];
    if (!e) {
        return false;
    }
    Rd r = {c->vm->ram + ((size_t)(e - 1) << 12), eip & 0xFFFu, false};
    if (decode(&r, eip & ~0xFFFu, in) && !r.bad) {
        return true;
    }
    if (!r.bad || (eip & 0xFFFu) < 0x1000u - 16) {
        return false;
    }
    /* v0.20.53: entre dos páginas (antes, "no se sabe", y los flags se perdían) */
    uint8_t b[32] = {0};
    if (!vm_read(c->vm, eip, b, 16)) {
        return false;
    }
    Rd q = {b, 0, false};
    return decode(&q, eip, in) && !q.bad && in->next - eip <= 16;
}

typedef struct {
    uint32_t eip[48];
    uint8_t need[48];
    unsigned n, budget;
    bool unsure; /* v0.22.14: contestó que se leen solo por no saber */
} FlSeen;

/* v0.22.14: los ret que devuelven flags a quien llamó. Las funciones
 * matemáticas del compilador (acos, asin, atan2...) llaman a una que compara
 * y vuelve, y leen el resultado después (hasta dentro de otro call): antes se
 * daban por muertos y acos(1) tomaba el camino del error. Se anotan al
 * decodificar cada call (flret_call). */
/* v0.20.53: una tabla, que no se llena. Eran 256 en fila: un juego grande (Max
 * Payne) los gastaba, el ret de acos y asin ya no cabía y volvían a dar un número
 * inválido según lo último que se hubiera comparado: ruedas y objetos que
 * aparecían y desaparecían, y animaciones que no existen. Si aun así se llena,
 * todos los ret devuelven flags: más lento, pero bien. */
#define FLRET_N 32768u
static uint32_t g_flret[FLRET_N]; /* por su dirección; 0: libre */
static unsigned g_nflret;
static bool g_flret_todos;
static uint32_t flret_h(uint32_t eip) { return (eip * 2654435761u) >> 17; }
static bool is_flret(uint32_t eip)
{
    for (uint32_t k = flret_h(eip); g_flret[k]; k = (k + 1) & (FLRET_N - 1)) {
        if (g_flret[k] == eip) {
            return true;
        }
    }
    return g_flret_todos;
}
static void flret_pon(uint32_t eip)
{
    uint32_t k = flret_h(eip);
    while (g_flret[k]) {
        k = (k + 1) & (FLRET_N - 1);
    }
    g_flret[k] = eip;
    g_flret_todos = ++g_nflret >= FLRET_N / 4 * 3;
}
static void flret_vacia(void)
{
    memset(g_flret, 0, sizeof(g_flret));
    g_nflret = 0;
    g_flret_todos = false;
}

/* Los grupos de need que el código desde eip lee antes de pisarlos. Tras un
 * ret (salvo los de g_flret), saltos indirectos y llamadas al kernel no se
 * leen; un call sigue en la función. Si no se sabe, todos.
 * v0.20.50: todos los que se leen, no solo los de la primera que lee alguno: tras
 * "inc", un js que venía después hacía dar el CF de antes por muerto, aunque más
 * adelante alguien lo leyera. */
static unsigned fl_peek(Cpu *c, uint32_t eip, unsigned need, unsigned depth, FlSeen *sn)
{
    unsigned got = 0;
    while (need) {
        for (unsigned k = 0; k < sn->n; k++) {
            if (sn->eip[k] == eip && (sn->need[k] & need) == need) {
                return got; /* ya se miró desde aquí con lo mismo (o más) */
            }
        }
        if (!sn->budget || sn->n >= 48) {
            sn->unsure = true;
            return got | need;
        }
        sn->budget--;
        sn->eip[sn->n] = eip;
        sn->need[sn->n++] = (uint8_t)need;
        Insn in;
        if (!fl_decode(c, eip, &in)) {
            sn->unsure = true;
            return got | need;
        }
        unsigned rd, wr;
        fl_info(&in, &rd, &wr);
        got |= rd & need;
        need &= ~(rd | wr);
        InsnFn f = in.fn;
        if (f == x_ret && need && is_flret(in.start)) {
            return got | need;
        }
        if (!need || f == x_ret || f == x_call_e || f == x_jmp_e || f == x_kcall) {
            return got;
        }
        if (f == x_jmp || f == x_call) {
            eip = in.imm;
            continue;
        }
        if (f == x_jcc) {
            if (!depth) {
                sn->unsure = true;
                return got | need;
            }
            unsigned l = fl_peek(c, in.imm, need, depth - 1, sn);
            got |= l;
            need &= ~l;
        }
        eip = in.next;
    }
    return got;
}

static int g_jit_no_peek = -1;

/* El tipo de flags que deja (para el jcc) una alu/test/inc/dec de registros de 32 bits; 0: otra */
static unsigned nzcv_kind(const Insn *in)
{
    InsnFn f = in->fn;
    if (in->sz == 1 || in->sz == 2) { /* v0.22.14: también con memoria */
        if (f == x_test_eg || f == x_test_ei) {
            return LFK_TZ;
        }
        if ((f == x_alu_eg || f == x_alu_ge || f == x_alu_ei) && in->aop == OP_CMP) {
            return LFK_CMPN;
        }
        return 0;
    }
    if (f == x_interp && (in->sz & (INTERP_MARK | INTERP_0F)) == (INTERP_MARK | INTERP_0F) &&
        (in->aop == 0x2E || in->aop == 0x2F) && !(in->sz & (INTERP_P66 | INTERP_PF2 | INTERP_PF3))) {
        return LFK_FCMP; /* v0.18.86: (u)comiss */
    }
    if (is_fcomi(in)) {
        return LFK_FCMP; /* v0.22.14 */
    }
    if (in->sz != 4 || (!in->is_reg && f == x_incdec)) {
        return 0;
    }
    if (f == x_test_eg || f == x_test_ei) {
        return LF_LOGIC;
    }
    if (f == x_incdec) {
        return in->aop ? LF_DEC : LF_INC;
    }
    if (f == x_alu_eg || f == x_alu_ge || f == x_alu_ei) {
        switch (in->aop) {
        case OP_ADD: return LF_ADD;
        case OP_SUB:
        case OP_CMP: return LF_SUB;
        case OP_AND:
        case OP_OR:
        case OP_XOR: return LF_LOGIC;
        default: return 0;
        }
    }
    return 0;
}

static int arm_cond(unsigned kind, unsigned x86);

static bool is_lahf(const Insn *x)
{
    return x->fn == x_interp && (x->sz & (INTERP_MARK | INTERP_0F)) == INTERP_MARK && x->aop == 0x9F;
}

/* test r8 / m8, imm seguido de jp o jnp (así compara floats el compilador del
 * Xbox: comiss; lahf; test ah, 44h; jnp) */
static bool nzcv_tp(const Block *b, unsigned i)
{
    const Insn *a = &b->in[i], *j = a + 1;
    return i + 1 < b->n && a->fn == x_test_ei && a->sz == 1 && j->fn == x_jcc && (j->aop & 14u) == 10;
}

/* Las que pueden ir entre unos flags que solo están en NZCV y quien los lee:
 * no los tocan (ni aquí ni, por la rutina común, en su camino lento).
 * lvl 0: solo entre registros; 1: con memoria y la pila; 2: también x87,
 * MMX y SSE (las que usan NZCV se notan al emitir: nz_clobber). */
static bool nz_keep(const Insn *x, unsigned lvl)
{
    InsnFn f = x->fn;
    if (f == x_nop || (x->sz == 4 && (f == x_lea || ((f == x_mov_ge || f == x_mov_eg || f == x_mov_ei) && x->is_reg)))) {
        return true;
    }
    if (lvl >= 1 && (f == x_mov_ge || f == x_mov_eg || f == x_mov_ei || (f == x_movx && x->sz == 4) || (f == x_cdq && x->sz == 4) ||
                     ((f == x_push_r || f == x_pop_r) && x->sz == 4 && x->reg != R_ESP) || (f == x_push_i && x->sz == 4))) {
        return true;
    }
    return lvl >= 2 && (fp_flag_neutral(x) || is_mmx_op(f) || f == x_movq_load || f == x_movq_store || f == x_movd_load ||
                        f == x_movd_store || f == x_mmx_shift_i);
}

/* ¿Alguna de estas instrucciones de ARM escribe NZCV (o llama a C)? */
static bool nz_clobber(const uint32_t *p, const uint32_t *end)
{
    for (; p < end; p++) {
        uint32_t w = *p;
        if ((w & 0x3F000000u) == 0x2B000000u || (w & 0x3F000000u) == 0x31000000u || /* adds subs */
            (w & 0x7F800000u) == 0x72000000u || (w & 0x7F000000u) == 0x6A000000u || /* ands bics */
            (w & 0x3FE00000u) == 0x3A400000u || (w & 0x3FE00000u) == 0x3A000000u || /* ccmp adcs */
            (w & 0xFF20FC07u) == 0x1E202000u || (w & 0xFF200C00u) == 0x1E200400u || /* fcmp fccmp */
            (w & 0xFFFFFFE0u) == 0xD51B4200u || (w & 0xFFFFFC1Fu) == 0xD63F0000u) { /* msr nzcv, blr */
            return true;
        }
    }
    return false;
}

/* v0.18.86: ¿los flags de i solo los leen jcc / setcc / cmov de este bloque,
 * con NZCV y sin nada que los toque en medio? v0.22.14: varios (cmp; jl; jg)
 * y con cargas, guardados o pila entre ellos. *until: el último que los lee. */
static bool nzcv_only_at(const Block *b, unsigned i, const uint8_t *tgt, const uint8_t *live, unsigned *jcc_cc,
                         unsigned lvl, unsigned *until)
{
    unsigned kind = nzcv_kind(&b->in[i]);
    if (!kind) {
        return false;
    }
    if (lvl && nzcv_tp(b, i)) {
        *until = i + 1;
        *jcc_cc = 10;
        return !tgt[i + 1] && !live[i + 1] && !(i + 2 < b->n && b->in[i + 1].imm == b->in[i + 1].next);
    }
    int sg = -1; /* LFK_CMPN: 1 si se leen con signo, 0 sin signo, -1 da igual */
    *jcc_cc = 4;
    for (unsigned j = i + 1; j < b->n; j++) {
        const Insn *x = &b->in[j];
        InsnFn f = x->fn;
        if (kind == LFK_FCMP && is_lahf(x) && lvl) { /* v0.22.15: AH sale de NZCV */
            if (!live[j]) {
                *until = j;
                return true;
            }
            continue;
        }
        bool jc = f == x_jcc, sc = (f == x_setcc && x->is_reg) || (f == x_cmov && x->is_reg && x->sz == 4);
        if (jc || sc) {
            int cc = arm_cond(kind, x->aop);
            if (cc < 0 || (jc && (tgt[j] || (j + 1 < b->n && x->imm == x->next))) ||
                (sc && (cc == 14 || cc == 16 || kind == LFK_FCMP))) {
                return false;
            }
            if (kind == LFK_CMPN && (x->aop & 15u) != 4 && (x->aop & 15u) != 5) {
                int s = (x->aop & 15u) >= 12;
                if (sg >= 0 && sg != s) {
                    return false;
                }
                sg = s;
                *jcc_cc = x->aop & 15u;
            }
            if (!live[j]) {
                *until = j;
                return true;
            }
            if (!lvl || cc == 14 || cc == 16) {
                return false;
            }
            continue;
        }
        if (!nz_keep(x, lvl)) {
            return false;
        }
    }
    return false;
}

/* v0.22.14: cada consulta empieza sin visitas: "ya se miró" vale 0 solo
 * dentro de una misma (antes, si otro salto de este bloque iba al mismo sitio
 * y ahí sí se leían, la segunda contestaba que no). */
static unsigned fl_ask(Cpu *c, uint32_t eip, FlSeen *sn)
{
    sn->n = 0;
    return fl_peek(c, eip, FL_ALL, 3, sn);
}

/* live[i]: los grupos que se leen después de la instrucción i (un jcc: si no
 * salta); tgt[i] (jcc): los que se leen donde salta */
static void fl_live(Cpu *c, const Block *b, uint8_t *live, uint8_t *tgt)
{
    if (g_jit_no_peek < 0) {
        g_jit_no_peek = getenv("CPU_SIN_VECINOS") != NULL;
    }
    FlSeen sn;
    sn.n = 0;
    sn.budget = 192;
    const Insn *last = &b->in[b->n - 1];
    unsigned l = FL_ALL;
    sn.unsure = false;
    if (!g_jit_no_peek) {
        InsnFn f = last->fn;
        if (f == x_ret) {
            l = is_flret(last->start) ? FL_ALL : 0;
        } else if (f == x_call_e || f == x_jmp_e || f == x_kcall) {
            l = 0;
        } else if (f == x_jmp || f == x_call) {
            l = fl_ask(c, last->imm, &sn);
        } else {
            l = fl_ask(c, last->next, &sn); /* también el jcc del final (su salto, abajo) */
        }
    }
    for (unsigned i = b->n; i-- > 0;) {
        const Insn *in = &b->in[i];
        live[i] = (uint8_t)l;
        unsigned rd, wr;
        fl_info(in, &rd, &wr);
        tgt[i] = 0;
        if (in->fn == x_jcc) {
            tgt[i] = (uint8_t)(g_jit_no_peek ? FL_ALL : fl_ask(c, in->imm, &sn));
            l |= tgt[i];
        }
        l = (l & ~wr) | rd;
    }
}

/* v0.22.14: el "b" de at (vista ejecutable) va a to. Solo lo hace el hilo que
 * corre el JIT; el búfer mide 128 MB, lo que alcanza un "b". */
static void jit_patch_b(uintptr_t at, uintptr_t to)
{
    uint32_t *w = (uint32_t *)(at + (uintptr_t)g_link_delta);
    /* v0.20.50: un "bl" (una llamada) sigue siendo "bl" */
    *(volatile uint32_t *)w = 0x14000000u | (*(volatile uint32_t *)w >> 26 == 0x25u ? 0x80000000u : 0) |
                              ((uint32_t)((intptr_t)(to - at) >> 2) & 0x3FFFFFFu);
#ifdef __SWITCH__
    armDCacheFlush(w, 4);
    armICacheInvalidate((void *)at, 4);
#else
    __builtin___clear_cache((char *)at, (char *)at + 4);
#endif
}

/* Lo traducido de b deja de valer: sus dos entradas van al despachador; al
 * traducirlo otra vez, al código nuevo (los enlaces de otros siguen ahí). */
static void jit_kill(Block *b)
{
    if (!b->jit || b->jit_epoch != g_jit.epoch) {
        return;
    }
    if (g_link_on) {
        jit_patch_b((uintptr_t)b->jit_chain, (uintptr_t)b->jit_out);
        jit_patch_b((uintptr_t)b->jit_fast, (uintptr_t)b->jit_out);
    }
    b->old_chain = b->jit_chain;
    b->old_fast = b->jit_fast;
    b->old_epoch = b->jit_epoch;
    b->jit = NULL;
}

/* Un grupo de accesos no pudo ir directo (su página, o la que sigue, no es
 * RAM normal): sale antes de la instrucción i y el bloque se traduce otra vez
 * mirando cada acceso. */
static inline uint16_t grp_bit(uint8_t base) { return (uint16_t)(1u << (base < 8 ? base : 8)); }

static uint32_t jit_nogrp(Cpu *c, const Insn *in, uint32_t iw)
{
    uint32_t i = iw & 0xFFu;
    const JHdr *h = (const JHdr *)((const uint8_t *)(in - i) - sizeof(JHdr));
    BlockSlot *tab = c->blocks;
    for (Block *t = tab ? tab[(h->eip ^ (h->eip >> 16)) & (BLK_HASH - 1)].b : NULL; t; t = t->next) {
        if (t->eip == h->eip) {
            if (iw >> 22 & 1u) { /* el x87 no estaba como al traducir: otra vez con lo de ahora */
                t->x87miss++;
            } else {
                t->nogrp |= grp_bit(in->base);
            }
            jit_kill(t);
        }
    }
    c->eip = in->start;
    if (iw >> 22 & 1u) {
        c->st_x87miss++;
    } else {
        c->st_nogrp++;
    }
    return h->n - i + 1;
}

/* v0.20.53: si no se sabe (hay que mirar demasiado lejos), también se anotan.
 * Un call a fn que vuelve a ret: si ahí se leen flags antes de pisarlos, los
 * ret de fn los devuelven: se anotan y se traduce otra vez lo de fn. Solo
 * desde el despachador. */
static void flret_call(Cpu *c, uint32_t fn, uint32_t ret)
{
    FlSeen sn;
    sn.n = 0;
    sn.budget = 24;
    sn.unsure = false;
    if (!fl_peek(c, ret, FL_ALL, 2, &sn)) {
        return;
    }
    uint32_t todo[32], seen[96];
    unsigned nt = 0, ns = 0;
    bool added = false;
    todo[nt++] = fn;
    while (nt && ns < 96) {
        uint32_t a = todo[--nt];
        while (ns < 96) {
            bool old = false;
            for (unsigned k = 0; k < ns && !old; k++) {
                old = seen[k] == a;
            }
            Insn in;
            if (old || !fl_decode(c, a, &in)) {
                break;
            }
            seen[ns++] = a;
            if (in.fn == x_ret) {
                if (!is_flret(a)) {
                    flret_pon(a);
                    added = true;
                }
                break;
            }
            if (in.fn == x_jmp_e || in.fn == x_kcall) {
                break;
            }
            if (in.fn == x_jcc && nt < 32) {
                todo[nt++] = in.imm;
            }
            a = in.fn == x_jmp ? in.imm : in.next;
        }
    }
    if (!added || !c->blocks) {
        return;
    }
    /* v0.20.55: los bloques de fn, uno por uno: empiezan en alguna de las
     * instrucciones vistas. Antes se recorría toda la tabla de bloques (medio
     * millón de casillas) por cada función anotada: 1500 pausas de varios
     * milisegundos mientras arranca un juego grande, que cortaban el sonido. */
    for (unsigned k = 0; k < ns; k++) {
        const uint32_t a = seen[k];
        for (Block *t = ((BlockSlot *)c->blocks)[(a ^ (a >> 16)) & (BLK_HASH - 1)].b; t; t = t->next) {
            if (t->eip == a && t->n && t->jit) {
                jit_kill(t);
                c->st_flret++;
            }
        }
    }
}

static void flret_partida(Cpu *c, uint32_t eip)
{
    Insn in;
    if (fl_decode(c, eip, &in) && in.fn == x_call) {
        flret_call(c, in.imm, in.next);
    }
}

static bool emit_insn(Em *e, const Block *b, unsigned i, const Vm *vm)
{
    const Insn *in = &b->in[i];
    InsnFn f = in->fn;
    bool r32 = in->sz == 4;
    unsigned prev_kind = e->lf_kind;
    bool prev_z = e->lf_zres;
    /* v0.18.71: mov entre registros o de un inmediato a un registro, lea y
     * nop no emiten nada que toque NZCV: lo que dejó la anterior sigue ahí
     * (antes un mov entre el cmp y el jcc obligaba a recargar los flags) */
    bool keep_nzcv = nz_keep(in, e->nz_lvl) || (e->nz_lvl && e->nzcv_prev == LFK_FCMP && is_lahf(in)); /* v0.22.14 */
    e->nzcv_prev = e->nzcv;
    e->nzcv = keep_nzcv ? e->nzcv_prev : 0;
    if (f == x_kcall) { /* v0.18.68: la hora sin salir del JIT */
        e->lf_kind = 0;
        emit_kcall(e, b, i, vm);
        e->k.on = e->fk_can = false; /* ya en memoria; el kernel pudo cambiar el x87 */
        return false; /* el EIP lo puso kfast (o paró) */
    }
    if (f == x_nop || f == x_lea || f == x_mov_ge || f == x_mov_eg || f == x_mov_ei || f == x_movx || f == x_push_r ||
        f == x_push_i || f == x_pop_r || is_mmx_op(f) || f == x_movq_load || f == x_movq_store || f == x_movd_load ||
        f == x_movd_store || f == x_mmx_shift_i || f == x_jcc || f == x_setcc || f == x_cmov || (keep_nzcv && e->nz_lvl)) {
        /* no tocan los flags: lo que dejó la anterior sigue valiendo (v0.18.61:
         * también jcc, setcc y cmov, que solo los leen) */
    } else {
        e->lf_kind = 0;
        e->lf_zres = false;
    }
    if (f == x_nop) {
        return true;
    }
    if (emit_mmx(e, b, i, vm)) {
        return true;
    }
    unsigned jk = prev_kind;
    if (!jk && prev_z && f == x_jcc && (in->aop == 4 || in->aop == 5)) {
        jk = LF_LOGIC; /* v0.18.71: jz/jnz tras una operación de 8 o 16 bits: tst del resultado */
    }
    if (emit_more(e, b, i, vm, jk)) {
        return f != x_jcc; /* el jcc pone el EIP él mismo */
    }
    if (f == x_vec && emit_vec(e, b, i, vm)) { /* v0.20.66 */
        return true;
    }
    if (e->fk_can || e->k.on) {
        if (emit_x87k(e, b, i, vm)) {
            return true;
        }
        if (f == x_interp && (!(in->sz & INTERP_MARK) || ((in->sz & INTERP_0F) && in->aop == 0xAE))) {
            fk_lose(e); /* no se sabe qué hace con el x87 */
        }
        if (e->k.on && f == x_emms) {
            fk_flush(e);
            e->k.fl = 0;
            e->k.ev = 0xFF;
        }
        if (e->k.on && fk_x87(in)) { /* por C, con todo en memoria */
            int pop = fk_c_pop(in);
            if (pop < 0) {
                fk_lose(e);
            } else {
                fk_flush(e);
                e->k0 = e->k;
                e->k.fl = 0;
                if (pop) {
                    e->k.ev |= (uint8_t)(1u << e->k.ft);
                    e->k.ft = (e->k.ft + 1) & 7u;
                }
            }
        }
    }
    if (emit_x87(e, b, i, vm) || emit_sse(e, b, i, vm)) {
        return true;
    }
    bool nat;
    if (emit_int(e, b, i, vm, prev_kind, &nat)) {
        return nat;
    }
    if (f == x_mov_eg && r32) {
        if (in->is_reg) {
            mov_w(e, k_rmap[in->rm], k_rmap[in->reg]); /* v0.18.71: una sola instrucción */
            return true;
        }
        if (emit_pio_store(e, b, i, vm, k_rmap[in->reg])) {
            return true;
        }
        emit_ea(e, in, true);
        emit_store_src(e, b, i, vm, k_rmap[in->reg]); /* directo del registro del x86 */
        return true;
    }
    if (f == x_mov_ei && r32) {
        if (in->is_reg) {
            movw(e, k_rmap[in->rm], in->imm); /* v0.18.71: directo al registro */
            return true;
        }
        movw(e, W12, in->imm);
        if (emit_pio_store(e, b, i, vm, W12)) {
            return true;
        }
        emit_ea(e, in, true);
        emit_store_or_call(e, b, i, vm);
        return true;
    }
    if (f == x_mov_ge && r32) {
        if (in->is_reg) {
            mov_w(e, k_rmap[in->reg], k_rmap[in->rm]);
            return true;
        }
        if (in->disp == CPU_PIO_FREE && in->base == NOREG && in->index == NOREG && !in->fs) {
            movw(e, k_rmap[in->reg], 0x80); /* v0.20.11 */
            return true;
        }
        emit_load_or_call(e, b, i, vm, then_mov_ge);
        return true;
    }
    if (f == x_lea && r32) {
        emit_ea_to(e, in, k_rmap[in->reg]); /* v0.18.61: directo al registro */
        return true;
    }
    if ((f == x_alu_eg || f == x_alu_ge) && r32 && alu_native(in->aop)) {
        if (in->is_reg) {
            int dst = f == x_alu_eg ? in->rm : in->reg, src = f == x_alu_eg ? in->reg : in->rm;
            ldrw(e, W9, XC, ROFF(dst));
            ldrw(e, W10, XC, ROFF(src));
            emit_alu_op(e, in->aop);
            if (in->aop != OP_CMP) {
                strw(e, W11, XC, ROFF(dst));
            }
            return true;
        }
        if (f == x_alu_ge) {
            emit_load_or_call(e, b, i, vm, then_alu_ge);
            return true;
        }
    }
    if (f == x_alu_ei && r32 && in->is_reg && alu_native(in->aop)) {
        ldrw(e, W9, XC, ROFF(in->rm));
        movw(e, W10, in->imm);
        emit_alu_op(e, in->aop);
        if (in->aop != OP_CMP) {
            strw(e, W11, XC, ROFF(in->rm));
        }
        return true;
    }
    if ((f == x_test_eg || f == x_test_ei) && r32 && in->is_reg) {
        ldrw(e, W9, XC, ROFF(in->rm));
        if (f == x_test_eg) {
            ldrw(e, W10, XC, ROFF(in->reg));
        } else {
            movw(e, W10, in->imm);
        }
        emit_alu_op(e, OP_AND);
        return true;
    }
    if ((f == x_push_r && in->reg != R_ESP) || f == x_push_i) {
        if (r32) {
            int src = W12;
            if (f == x_push_r) {
                src = k_rmap[in->reg];
            } else {
                movw(e, W12, in->imm);
            }
            subwi(e, W9, k_rmap[R_ESP], 4);
            uint32_t *s1, *s2, *s3;
            e->pc_stack = true;
            emit_page(e, true, &s1, &s2, &s3);
            acc1(e); strw_r(e, src, W10, W11);
            strw(e, W9, XC, ROFF(R_ESP));
            uint32_t *sites[3] = {s1, s2, s3};
            slow_cold(e, b, i, vm, sites, 3);
            return true;
        }
    }
    if (f == x_pop_r && r32 && in->reg != R_ESP) {
        uint32_t *s1, *s2, *s3;
        mov_w(e, W9, k_rmap[R_ESP]);
        e->pc_stack = true;
        emit_page(e, false, &s1, &s2, &s3);
        acc1(e); ldrw_r(e, k_rmap[in->reg], W10, W11);
        addwi(e, k_rmap[R_ESP], W9, 4);
        uint32_t *sites[2] = {s1, s2};
        slow_cold(e, b, i, vm, sites, 2);
        return true;
    }
    if (emit_extra(e, b, i, vm)) {
        return true;
    }
    emit_call(e, b, i, vm);
    return false;
}

/* Una salida a otra página: la entrada normal (mira vgen) de la tabla. */
static void *jit_resolve_far(Cpu *c, uint32_t eip, uintptr_t site)
{
    (void)c;
    const JSlot *s = &g_jtab[(eip ^ (eip >> 16)) & (JTAB - 1)];
    if (s->eip != eip || !s->entry) {
        return NULL;
    }
    if (g_link_on && site) {
        jit_patch_b(site, (uintptr_t)s->entry);
    }
    return s->entry;
}

/* v0.18.62: una salida a un bloque de la misma página. Quien salta pasó al
 * entrar las comprobaciones de página y de código, y si escribió en su
 * página ya salió (jit_slow_c); entonces el destino, si se tradujo con la
 * misma página física y el mismo código, no las necesita: su entrada
 * rápida. Si luego alguien escribe en la página, el que salta tampoco
 * vuelve a correr (su entrada normal falla), así que la casilla no se usa.
 * Devuelve la entrada (y la escribe en la casilla) o NULL: a run_blocks. */
static void *jit_resolve_same(Cpu *c, uint32_t eip, uintptr_t site)
{
    uint32_t pe = c->vm->pt[eip >> 12];
    if (!pe) {
        return NULL;
    }
    uint32_t pp = pe - 1;
    BlockSlot *tab = c->blocks;
    if (!tab) {
        return NULL;
    }
    for (Block *t = tab[(eip ^ (eip >> 16)) & (BLK_HASH - 1)].b; t; t = t->next) {
        if (t->eip == eip && t->jit && t->jit_fast && t->jit_epoch == g_jit.epoch && t->ppage == pp &&
            t->gen == c->vm->gen[pp] && !t->spin) {
            if (g_link_on && site) {
                jit_patch_b(site, (uintptr_t)t->jit_fast);
            }
            return t->jit_fast;
        }
    }
    return NULL;
}

/* Una salida al EIP fijo target por su casilla (x24 ya contado). */
/* v0.18.86: ¿queda presupuesto y no hay una interrupción? Si no, sale al
 * despachador con c->eip = eip (1: el de w9) */
static void exit_check(Em *e, uint32_t eip)
{
    if (e->nxfail >= sizeof(e->xfail) / sizeof(e->xfail[0])) {
        e->full = true; /* no debería pasar: se vuelve a intentar sin espacio */
        return;
    }
    uint32_t *a = e->p;
    E(e, 0xB6F80000u | 23u | 0x01000000u); /* tbnz x23, #63, fallo */
    E(e, 0x39400000u | 24u << 5 | W10);    /* ldrb w10, [x24] (v0.22.14: x24 = c->yield) */
    uint32_t *b2 = fwd_cb(e, J_CBNZ, W10);
    e->xfail[e->nxfail].at[0] = a;
    e->xfail[e->nxfail].at[1] = b2;
    e->xfail[e->nxfail].eip = eip;
    e->nxfail++;
}

static void emit_link_op(Em *e, uint32_t target, uint32_t op, bool lejos)
{
    if (target <= e->blk_last) {
        exit_check(e, target); /* puede cerrar un ciclo */
    }
    if (e->nlink >= sizeof(e->link) / sizeof(e->link[0])) {
        /* sin lugar: el resolvedor sin casilla (x14 = 0), como la tabla de antes */
        movw(e, W9, target);
        strw(e, W9, XC, OFF(eip));
        E(e, 0xD280000Eu); /* mov x14, #0 */
        intptr_t d = ((intptr_t)g_jit.resolve_rx - (intptr_t)em_rx(e)) >> 2;
        E(e, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu));
        return;
    }
    e->link[e->nlink].at = e->p;
    e->link[e->nlink].target = target;
    e->link[e->nlink].lejos = lejos;
    e->nlink++;
    E(e, op);                       /* b (o bl) a su trocito; jit_patch_b lo apunta al bloque */
}

static void emit_link(Em *e, uint32_t target) { emit_link_op(e, target, 0x14000000u, false); }

/* v0.20.50: x12 = la casilla de vuelta de la dirección w<r> de la pila */
static void pv_slot(Em *e, int r)
{
    _Static_assert(CPU_PV == 256 && sizeof(((Cpu *)0)->pv[0]) == 16 && OFF(pv) + 8 < 16380 && !(OFF(pv) & 7), "pv");
    E(e, 0x53000000u | 2u << 16 | 9u << 10 | (uint32_t)r << 5 | W12); /* ubfx w12, w<r>, #2, #8 */
    E(e, 0x8B000000u | (uint32_t)W12 << 16 | 4u << 10 | (uint32_t)XC << 5 | W12); /* add x12, xc, x12, lsl #4 */
}

/* v0.20.50: tras el push de un call (ESP ya apunta a la dirección de vuelta):
 * deja su casilla. Devuelve el adr que hay que apuntar a donde se vuelve. */
static uint32_t *emit_pv_push(Em *e, uint32_t next, bool w12)
{
    if (!w12) {
        movw(e, W12, next);
    }
    E(e, 0x53000000u | 2u << 16 | 9u << 10 | (uint32_t)k_rmap[R_ESP] << 5 | W11); /* ubfx w11, esp, #2, #8 */
    E(e, 0x8B000000u | (uint32_t)W11 << 16 | 4u << 10 | (uint32_t)XC << 5 | W11); /* add x11, xc, x11, lsl #4 */
    uint32_t *adr = e->p;
    E(e, 0x10000000u | 13u);         /* adr x13, vuelta (se parchea) */
    strx(e, W13, W11, OFF(pv));
    strw(e, W12, W11, OFF(pv) + 8);
    return adr;
}

/* Aquí se vuelve: a la siguiente del call. Por la entrada que comprueba: lo
 * que se llamó pudo escribir en la página de este bloque. */
static void emit_pv_back(Em *e, uint32_t *adr, uint32_t next)
{
    if (!e->full) {
        *adr |= ((uint32_t)(e->p - adr) & 0x7FFFFu) << 5;
    }
    emit_link_op(e, next, 0x14000000u, true);
}

/* Al final del bloque: los trocitos que buscan (pone el EIP y va al
 * resolvedor común con x14 = el "b" que hay que apuntar). */
static void emit_links(Em *e)
{
    for (unsigned k = 0; k < e->nlink; k++) {
        patch(e, e->link[k].at);
        movw(e, W9, e->link[k].target);
        strw(e, W9, XC, OFF(eip));
        uint32_t da = (uint32_t)(e->link[k].at - e->p); /* en palabras */
        E(e, 0x10000000u | (da & 0x7FFFFu) << 5 | 14u); /* adr x14, el "b" */
        bool same = (e->link[k].target >> 12) == e->page && !e->link[k].lejos;
        intptr_t d = ((intptr_t)(same ? g_jit.same_rx : g_jit.resolve_rx) - (intptr_t)em_rx(e)) >> 2;
        E(e, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu));
    }
    e->nlink = 0;
}

/* La caché del último EIP variable: datos que se leen en cada ret, junto al
 * código que corre (v0.20.40). */
static void emit_ic(Em *e)
{
    if (e->ic_ldr_eip && ((uintptr_t)e->p & 7u) != 0) {
        E(e, 0xD503201Fu); /* nop: alineada a 8 */
    }
    if (e->ic_ldr_eip && !e->full) { /* la caché: EIP (8 bytes con relleno) y su entrada */
        uint32_t *ic = e->p;
        /* al principio: un EIP que no existe y, por si acaso, la entrada es
         * el camino de la búsqueda */
        uint64_t miss = (uint64_t)((uintptr_t)g_jit.rx + (uintptr_t)((uint8_t *)e->ic_adr - g_jit.rw));
        E(e, 0xFFFFFFFFu);
        E(e, 0);
        E(e, (uint32_t)miss);
        E(e, (uint32_t)(miss >> 32));
        if (!e->full) {
            int32_t d1 = (int32_t)(ic - e->ic_ldr_eip), d2 = (int32_t)(ic + 2 - e->ic_ldr_entry);
            *e->ic_ldr_eip |= ((uint32_t)d1 & 0x7FFFFu) << 5;
            *e->ic_ldr_entry |= ((uint32_t)d2 & 0x7FFFFu) << 5;
            int32_t da = (int32_t)((uint8_t *)ic - (uint8_t *)e->ic_adr);
            *e->ic_adr |= ((uint32_t)da & 3u) << 29 | (((uint32_t)da >> 2) & 0x7FFFFu) << 5;
        }
        e->ic_ldr_eip = NULL;
    }
}

/* Traduce el bloque; false si no hay JIT o no cupo. */
/* v0.18.71: una racha de push (o de pop) de 32 bits, como en la entrada y la
 * salida de cada función: una sola comprobación de página para todos (el
 * rango entero en la misma página, mapeada y sin código) y luego cada
 * escritura o lectura con su desplazamiento. Si la comprobación falla, el
 * código de siempre de cada uno. Devuelve cuántas instrucciones tomó (0:
 * ninguna, no es una racha). */
static int g_jit_no_runs = -1;
static int g_jit_no_x87 = -1; /* v0.22.14, pruebas: CPU_SIN_X87=1 */
static int g_jit_no_grp = -1; /* v0.22.14, pruebas: CPU_SIN_GRUPOS=1 */
static int g_jit_no_nzmem = -1; /* v0.22.14, pruebas: CPU_SIN_NZ=1 */
static int g_jit_xc = -1; /* v0.18.80: CPU_SIN_XMM=1 deja los xmm siempre en memoria */
static bool is_push32(const Insn *in)
{
    return in->sz == 4 && ((in->fn == x_push_r && in->reg != R_ESP) || in->fn == x_push_i);
}
static bool is_pop32(const Insn *in) { return in->sz == 4 && in->fn == x_pop_r && in->reg != R_ESP; }

static unsigned emit_stack_run(Em *e, const Block *b, unsigned i, const Vm *vm)
{
    if (g_jit_no_runs) {
        return 0;
    }
    bool push = is_push32(&b->in[i]);
    if (!push && !is_pop32(&b->in[i])) {
        return 0;
    }
    unsigned k = 1;
    while (i + k < b->n && k < 8 && (push ? is_push32(&b->in[i + k]) : is_pop32(&b->in[i + k]))) {
        k++;
    }
    if (k < 2) {
        return 0;
    }
    unsigned nz0 = e->nzcv;
    uint32_t *s1, *s2, *s3;
    if (push) {
        subwi(e, W9, k_rmap[R_ESP], 4 * k);
    } else {
        mov_w(e, W9, k_rmap[R_ESP]);
    }
    e->pc_stack = e->flat; /* v0.22.14: como un push o un pop solo, no mira la página */
    emit_page_n(e, push, 4 * k, &s1, &s2, &s3);
    acc1(e);
    E(e, 0x8B0B014Du); /* add x13, x10, x11 */
    for (unsigned j = 0; j < k; j++) {
        const Insn *in = &b->in[i + j];
        if (push) {
            int src = W12;
            if (in->fn == x_push_r) {
                src = k_rmap[in->reg];
            } else {
                movw(e, W12, in->imm);
            }
            strw(e, src, 13, 4 * (k - 1 - j)); /* el primero, más arriba */
        } else {
            ldrw(e, k_rmap[in->reg], 13, 4 * j);
        }
    }
    if (push) {
        mov_w(e, k_rmap[R_ESP], W9);
    } else {
        addwi(e, k_rmap[R_ESP], W9, 4 * k);
    }
    if (!s1 && !s2 && !s3) { /* v0.22.14: sin camino lento */
        e->nzcv = e->nz_lvl ? nz0 : 0;
        e->nzcv_prev = 0;
        return k;
    }
    uint32_t *done = fwd_b(e);
    patch(e, s1);
    patch(e, s2);
    patch(e, s3);
    for (unsigned j = 0; j < k; j++) {
        emit_insn(e, b, i + j, vm); /* el camino de siempre, uno por uno */
    }
    patch(e, done);
    e->nzcv = e->nz_lvl ? nz0 : 0;
    e->nzcv_prev = 0;
    return k;
}

/* v0.20.70: movs y stos sin rep, solas o varias seguidas: así copia o limpia un
 * vector el compilador de Microsoft cuando ahorra espacio (lea esi; lea edi; movsd
 * x3). Cada una salía del JIT a string_op: en GTA San Andreas, unas 6 millones por
 * segundo y un cuarto del tiempo en las partes cargadas. Con la memoria plana: que
 * las páginas se puedan usar directo, y una carga y una escritura por cada una, en
 * orden (las zonas se pueden encimar). Hacia atrás (DF), una página que no está o
 * código donde se escribe: la función de siempre, una por una. */
#define MOVS_MAX 12
static bool is_cad(const Insn *in, bool stos)
{
    return in->fn == x_str && !in->imm && !in->fs && (in->aop & 0xFEu) == (stos ? 0xAAu : 0xA4u);
}
static void cad_copia(Em *e, const Block *b, unsigned i, unsigned k, bool stos, unsigned n)
{
    const int si = k_rmap[R_ESI], di = k_rmap[R_EDI];
    for (unsigned j = 0, o = 0; j < k; o += b->in[i + j++].sz) {
        const unsigned sz = b->in[i + j].sz;
        const uint32_t op = sz == 4 ? 0xB8000000u : sz == 2 ? 0x78000000u : 0x38000000u; /* stur / sturh / sturb */
        if (!stos) {
            E(e, op | 1u << 22 | o << 12 | (uint32_t)W10 << 5 | (uint32_t)W12);
        }
        E(e, op | o << 12 | (uint32_t)W11 << 5 | (uint32_t)(stos ? k_rmap[R_EAX] : W12));
    }
    if (!stos) {
        addwi(e, si, si, n);
    }
    addwi(e, di, di, n);
}
static unsigned emit_cad_run(Em *e, const Block *b, unsigned i, const Vm *vm)
{
    (void)vm;
    if (!e->flat || g_jit_no_runs > 0 || b->in[i].fn != x_str || e->ncad >= sizeof(e->cad) / sizeof(e->cad[0])) {
        return 0;
    }
    const bool stos = (b->in[i].aop & 0xFEu) == 0xAAu;
    unsigned k = 0, n = 0; /* cuántas, y cuántos bytes */
    while (i + k < b->n && k < MOVS_MAX && is_cad(&b->in[i + k], stos)) {
        n += b->in[i + k++].sz;
    }
    if (!k) {
        return 0;
    }
    const int si = k_rmap[R_ESI], di = k_rmap[R_EDI];
    const unsigned c = e->ncad++;
    memset(&e->cad[c], 0, sizeof(e->cad[c]));
    if (g_jit_lento == 1) { /* pruebas: siempre el lento, o la mitad de las veces */
        e->cad[c].mal[1] = fwd_cb(e, J_CBZ, 31);
    } else if (g_jit_lento == 2) {
        e->cad[c].mal[1] = e->p;
        E(e, 0x37000000u | 4u << 19 | (uint32_t)di);
    }
    ldrw(e, W13, XC, OFF(flags));
    e->cad[c].mal[0] = e->p;
    E(e, 0x37000000u | 10u << 19 | (uint32_t)W13); /* tbnz w13, #10: DF */
    if (!stos) {
        lsrw(e, W13, si, 12);
        ldrb_r(e, W13, XFS, W13);
        e->cad[c].duda[0] = e->p;
        E(e, 0x37000000u | 2u << 19 | (uint32_t)W13); /* tbnz w13, #2: leer esta página o la que sigue */
        E(e, 0x8B204000u | (uint32_t)si << 16 | (uint32_t)XFLAT << 5 | (uint32_t)W10); /* add x10, x27, wsi, uxtw */
    }
    lsrw(e, W12, di, 12);
    ldrb_r(e, W12, XFS, W12);
    e->cad[c].duda[1] = e->p;
    E(e, 0x37000000u | 3u << 19 | (uint32_t)W12); /* tbnz w12, #3: escribir */
    E(e, 0x8B204000u | (uint32_t)di << 16 | (uint32_t)XFLAT << 5 | (uint32_t)W11);
    cad_copia(e, b, i, k, stos, n);
    e->cad[c].back = e->p;
    e->cad[c].i = (uint16_t)i;
    e->cad[c].k = (uint8_t)k;
    e->cad[c].xd = e->xd_before;
    e->cad[c].xl = e->xl;
    e->cad[c].nzl = e->nzl;
    e->cad[c].st = e->k; /* no toca el x87 */
    e->nzcv = 0; /* los flags, en memoria: como con cualquiera que llama a C */
    e->nzcv_prev = 0;
    e->lf_kind = 0;
    e->lf_zres = false;
    return k;
}
/* Lo lento de cada grupo, tras el bloque (v0.20.73: antes, en medio del camino rápido) */
static void emit_cads(Em *e, const Block *b, const Vm *vm)
{
    for (unsigned c = 0; c < e->ncad; c++) {
        const unsigned i = e->cad[c].i, k = e->cad[c].k;
        const bool stos = (b->in[i].aop & 0xFEu) == 0xAAu;
        unsigned n = 0, ns = 0;
        uint32_t *sites[4];
        for (unsigned j = 0; j < k; j++) {
            n += b->in[i + j].sz;
        }
        for (unsigned j = 0; j < 2; j++) {
            if (e->cad[c].duda[j]) {
                patch(e, e->cad[c].duda[j]);
            }
        }
        for (unsigned j = stos; j < 2; j++) { /* ¿solo la que sigue, y no se llega a ella? */
            const int r = j ? k_rmap[R_EDI] : k_rmap[R_ESI];
            lsrw(e, W13, r, 12);
            ldrb_r(e, W13, XFS, W13);
            sites[ns++] = e->p;
            E(e, 0x37000000u | j << 19 | (uint32_t)W13); /* tbnz w13, #0 / #1: esta */
            sites[ns] = NULL;
            uint32_t *bien = e->p;
            E(e, 0x36000000u | (2u + j) << 19 | (uint32_t)W13); /* tbz w13, #2 / #3: las dos */
            E(e, 0x12002C00u | (uint32_t)r << 5 | (uint32_t)W13); /* and w13, r, #0xFFF */
            addwi(e, W13, W13, n - 1);
            sites[ns++] = e->p;
            E(e, 0x37000000u | 12u << 19 | (uint32_t)W13); /* tbnz w13, #12: cruza */
            patch(e, bien);
            E(e, 0x8B204000u | (uint32_t)r << 16 | (uint32_t)XFLAT << 5 | (uint32_t)(j ? W11 : W10)); /* add x, x27, wr, uxtw */
        }
        cad_copia(e, b, i, k, stos, n);
        E(e, 0x14000000u | ((uint32_t)(e->cad[c].back - e->p) & 0x3FFFFFFu));
        for (unsigned j = 0; j < ns; j++) {
            patch(e, sites[j]);
        }
        for (unsigned j = 0; j < 2; j++) {
            if (e->cad[c].mal[j]) {
                patch(e, e->cad[c].mal[j]);
            }
        }
        e->xc_cd = e->cad[c].xd;
        e->xc_cl = e->cad[c].xl;
        e->c_nzk = 0;
        e->c_nzl = e->cad[c].nzl;
        e->c_k0 = e->c_k1 = e->cad[c].st;
        e->c_x87 = false;
        for (unsigned j = 0; j < k; j++) {
            e->fallback = true;
            emit_call(e, b, i + j, vm);
            e->fallback = false;
        }
        E(e, 0x14000000u | ((uint32_t)(e->cad[c].back - e->p) & 0x3FFFFFFu));
    }
    e->ncad = 0;
}

/* Un resolvedor común: fn(c, w9, x14) da la entrada (o NULL: al despachador). */
static void emit_resolver(Em *e, uintptr_t fn)
{
    regs_spill(e);
    movx_r(e, X0, XC);
    movw_r(e, X1, W9);
    movx_r(e, 2, 14);
    movx(e, W9, (uint64_t)fn);
    E(e, 0xD63F0000u | 9u << 5); /* blr x9 */
    movx_r(e, W13, X0);
    regs_load(e);
    uint32_t *miss = fwd_cb(e, J_CBZ | 0x80000000u, W13); /* cbz x13 */
    E(e, 0xD61F0000u | 13u << 5);                         /* br x13 */
    patch(e, miss);
    movw(e, X0, 0);
    intptr_t d = ((intptr_t)g_jit.epi_rx - (intptr_t)em_rx(e)) >> 2;
    E(e, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu)); /* b al epílogo */
}

/* Todo lo traducido deja de valer (solo desde el despachador: nada del JIT en la pila) */
static void jit_flush_all(void)
{
    if (!g_jit.rw) {
        return;
    }
    jit_flush();
}

#ifdef CPU_TEST_API
uint32_t g_test_mark[BLK_MAX + 1]; /* pruebas: dónde empieza cada instrucción (palabras) */
#endif
#include "cpu_jit_opt.inc"

static int g_jit_no_opt = -1; /* v0.22.14, pruebas: CPU_SIN_LIMPIAR=1 */
/* Limpia el código de una instrucción y corrige lo que apunta a él. */
static void seg_clean(Em *e, uint32_t *seg, unsigned np0, unsigned nc0, unsigned ne0, unsigned ng0, unsigned nz0)
{
    uint8_t map[OP_MAX + 1];
    uint32_t *end = e->p, *const end0 = end;
    if (g_jit_no_opt || e->full || !op_clean(seg, &end, (e->eip_w9 ? 1u << W9 : 0u) | (e->call_w12 ? 1u << W12 : 0u), map)) {
        return;
    }
    for (unsigned k = np0; k < e->npool; k++) {
        e->pool[k] = seg + map[e->pool[k] - seg];
    }
    for (unsigned k = nc0; k < e->ncold; k++) {
        e->cold[k].back = seg + map[e->cold[k].back - seg];
    }
    for (unsigned k = 0; k < e->ncad; k++) {
        if (e->cad[k].back == end0) { /* el de este trozo */
            uint32_t **q[5] = {&e->cad[k].duda[0], &e->cad[k].duda[1], &e->cad[k].mal[0], &e->cad[k].mal[1], &e->cad[k].back};
            for (unsigned j = 0; j < 5; j++) {
                *q[j] = *q[j] ? seg + map[*q[j] - seg] : NULL;
            }
        }
    }
    for (unsigned k = ne0; k < e->nexits; k++) {
        e->exits[k] = seg + map[e->exits[k] - seg];
    }
    for (unsigned k = ng0; k < e->ngmiss; k++) {
        e->gmiss[k].at = seg + map[e->gmiss[k].at - seg];
    }
    for (unsigned k = nz0; k < e->nzero; k++) {
        e->zero[k].at = seg + map[e->zero[k].at - seg];
        e->zero[k].back = seg + map[e->zero[k].back - seg];
    }
    if (e->jcc_site) {
        e->jcc_site = seg + map[e->jcc_site - seg];
    }
    e->p = end;
}

/* ¿Parece que a eip se llega de otra página? El principio de una función (tras
 * relleno o un ret, o alineada a 16) o lo que sigue a un call. Solo decide dónde
 * va la comprobación: está en los dos casos. */
static bool entra_de_lejos(Cpu *c, uint32_t eip)
{
    if (!(eip & 15u) || (eip & 0xFFFu) < 6) {
        return true;
    }
    const uint8_t *p = vm_host(c->vm, eip);
    if (!p) {
        return true;
    }
    return p[-1] == 0xCC || p[-1] == 0x90 || p[-1] == 0xC3 || p[-3] == 0xC2 || p[-5] == 0xE8 ||
           (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) ||
           (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10);
}

/* La entrada de lejos: vgen[] de su página dice las dos cosas (página física y
 * código, v0.22.14) y qué bloque corre, para el perfil (etapa 5: lo muestrea
 * sampler.c). Los de la misma página que siguen cuentan en este (v0.20.50). */
static void emit_vgen(Em *e, Slow *bx, uint32_t vp, uint32_t vg)
{
    if (vp < 4096) {
        E(e, 0xB9400000u | vp << 10 | 26u << 5 | W10); /* ldr w10, [x26, #vp*4] */
    } else {
        movw(e, W9, vp);
        ldrw_lsl2(e, W10, 26, W9);
    }
    if (!vg) {
        slow_add(e, bx, fwd_cb(e, J_CBNZ, W10));
    } else {
        if (vg < 4096) {
            cmpwi(e, W10, vg);
        } else {
            movw(e, W11, vg);
            cmpw(e, W10, W11);
        }
        slow_bcond(e, bx, COND_NE);
    }
}
static void emit_entrada(Em *e, Slow *bx, uint32_t vp, uint32_t vg, size_t data_off)
{
    emit_vgen(e, bx, vp, vg);
    /* v0.22.14: jit_cur = &hdr.eip (2 instrucciones, no 3) */
    intptr_t d = (intptr_t)((uintptr_t)g_jit.rx + data_off + offsetof(JHdr, eip)) - (intptr_t)em_rx(e);
    E(e, 0x10000000u | ((uint32_t)d & 3u) << 29 | (((uint32_t)(d >> 2)) & 0x7FFFFu) << 5 | W9); /* adr x9 */
    E(e, 0xF9000000u | (OFF(jit_cur) / 8) << 10 | 19u << 5 | W9);                             /* str x9 */
}

static bool jit_compile(Cpu *c, Block *b)
{
    if (!jit_init() || !c->vm->code || !b->n) {
        return false;
    }
    jit_begin_write();
    if (!g_jit.base) {
        /* las rutinas comunes, una vez al principio del búfer */
        Em s0;
        memset(&s0, 0, sizeof(s0));
        s0.p = (uint32_t *)g_jit.rw;
        s0.end = (uint32_t *)(g_jit.rw + 4096);
        g_jit.slow_rx = (uintptr_t)g_jit.rx;
        emit_slow_stub(&s0);
        /* la entrada: x19 = c, x20 = ram, x21 = tabla de páginas, x22 = code[],
         * x23 = presupuesto que queda */
        g_jit.enter_rx = em_rx(&s0);
        E(&s0, 0x6DBC27E8u); /* stp d8, d9, [sp, #-64]! (v0.22.14: los st del x87) */
        E(&s0, 0x6D012FEAu); /* stp d10, d11, [sp, #16] */
        E(&s0, 0x6D0237ECu); /* stp d12, d13, [sp, #32] */
        E(&s0, 0x6D033FEEu); /* stp d14, d15, [sp, #48] */
        E(&s0, 0xA9BA7BFDu); /* stp x29, x30, [sp, #-96]! */
        E(&s0, 0xA90153F3u); /* stp x19, x20, [sp, #16] */
        E(&s0, 0xA9025BF5u); /* stp x21, x22, [sp, #32] */
        E(&s0, 0xA90363F7u); /* stp x23, x24, [sp, #48] */
        E(&s0, 0xA9046BF9u); /* stp x25, x26, [sp, #64] */
        E(&s0, 0xA90573FBu); /* stp x27, x28, [sp, #80] (v0.18.80) */
        E(&s0, 0xAA0203EAu); /* mov x10, x2 (w2 es eax) */
        movx_r(&s0, XC, X0);
        movx_r(&s0, 23, X1);
        E(&s0, 0xF9000001u | (OFF(jit_b0) / 8) << 10 | 19u << 5); /* str x1, [x19, #jit_b0]: el presupuesto */
        ldrx(&s0, 24, XC, OFF(yield)); /* v0.22.14: x24 = &yield */
        regs_load(&s0);
        ldrx(&s0, W9, XC, OFF(vm));
        ldrx(&s0, XRAM, W9, (uint32_t)offsetof(Vm, ram));
        ldrx(&s0, XPT, W9, (uint32_t)offsetof(Vm, pt));
        ldrx(&s0, XCODE, W9, (uint32_t)offsetof(Vm, code));
        ldrx(&s0, 26, W9, (uint32_t)offsetof(Vm, vgen)); /* v0.22.14: x26 = vgen[] */
        ldrx(&s0, XFLAT, W9, (uint32_t)offsetof(Vm, flat)); /* v0.18.88: la memoria plana (o la página guardada) */
        ldrx(&s0, XFS, W9, (uint32_t)offsetof(Vm, fslow));
        /* v0.18.86: x25 y x29 son la segunda página guardada (pc[1]) */
        E(&s0, 0xD1400694u); /* sub x20, x20, #1, lsl #12: la tabla de páginas guarda página + 1 */
        E(&s0, 0xD10006D6u); /* sub x22, x22, #1 */
        E(&s0, 0xD61F0000u | 10u << 5); /* br x10 */
        /* la salida: w0 = las de este bloque que no se hicieron (ya restadas de x23) */
        g_jit.epi_rx = em_rx(&s0);
        regs_spill(&s0);
        E(&s0, 0xF900001Fu | (OFF(jit_cur) / 8) << 10 | 19u << 5); /* str xzr, [x19, #jit_cur]: fuera del JIT */
        ldrx(&s0, W9, XC, OFF(jit_b0));
        E(&s0, 0xCB170129u); /* sub x9, x9, x23 */
        E(&s0, 0x4B000120u); /* sub w0, w9, w0: las hechas */
        E(&s0, 0xA94573FBu); /* ldp x27, x28, [sp, #80] */
        E(&s0, 0xA9446BF9u); /* ldp x25, x26, [sp, #64] */
        E(&s0, 0xA94363F7u); /* ldp x23, x24, [sp, #48] */
        E(&s0, 0xA9425BF5u); /* ldp x21, x22, [sp, #32] */
        E(&s0, 0xA94153F3u); /* ldp x19, x20, [sp, #16] */
        E(&s0, 0xA8C67BFDu); /* ldp x29, x30, [sp], #96 */
        E(&s0, 0x6D433FEEu); /* ldp d14, d15, [sp, #48] */
        E(&s0, 0x6D4237ECu); /* ldp d12, d13, [sp, #32] */
        E(&s0, 0x6D412FEAu); /* ldp d10, d11, [sp, #16] */
        E(&s0, 0x6CC427E8u); /* ldp d8, d9, [sp], #64 */
        E(&s0, 0xD65F03C0u); /* ret */
        /* los resolvedores de una salida fija: w9 = EIP (ya en c->eip), x14 =
         * su "b" (0: ninguno). El de otra página y el de la misma, en C */
        g_jit.resolve_rx = em_rx(&s0);
        emit_resolver(&s0, (uintptr_t)jit_resolve_far);
        g_jit.same_rx = em_rx(&s0);
        emit_resolver(&s0, (uintptr_t)jit_resolve_same);
        /* v0.18.63, el de la caché de un EIP variable: w9 = EIP, x14 = la caché */
        g_jit.ic_rx = em_rx(&s0);
        strw(&s0, W9, XC, OFF(eip)); /* v0.22.14: puede estar solo en w9 */
        ldrx(&s0, W10, XC, OFF(st_busca));
        E(&s0, 0x9100054Au);                          /* add x10, x10, #1 */
        strx(&s0, W10, XC, OFF(st_busca));
        E(&s0, 0x4A49412Au);                          /* eor w10, w9, w9, lsr #16 */
        E(&s0, 0x1200454Au);                          /* and w10, w10, #0x3FFFF */
        movx(&s0, W11, (uint64_t)(uintptr_t)g_jtab);
        E(&s0, 0x8B0A116Bu);                          /* add x11, x11, x10, lsl #4 */
        ldrw(&s0, W12, W11, 0);
        cmpw(&s0, W12, W9);
        uint32_t *imiss1 = fwd_bcond(&s0, COND_NE);
        ldrx(&s0, W13, W11, 8);
        uint32_t *imiss2 = fwd_cb(&s0, J_CBZ | 0x80000000u, W13); /* cbz x13 */
        movx(&s0, W12, (uint64_t)(uintptr_t)&g_link_delta);
        ldrx(&s0, W12, W12, 0);
        E(&s0, 0x8B0C01CEu);                          /* add x14, x14, x12 */
        E(&s0, 0xB90001C9u);                          /* str w9, [x14] */
        E(&s0, 0xF90005CDu);                          /* str x13, [x14, #8] */
        E(&s0, 0xD61F0000u | 13u << 5);               /* br x13 */
        patch(&s0, imiss1);
        patch(&s0, imiss2);
        movw(&s0, X0, 0);
        {
            intptr_t d = ((intptr_t)g_jit.epi_rx - (intptr_t)em_rx(&s0)) >> 2;
            E(&s0, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu)); /* b al epílogo */
        }
        /* v0.20.50: el final de un ret, uno para todos (antes, 24 palabras en cada
         * uno): el "ret" se adivina con la pila del procesador, no por su sitio */
        g_jit.ret_rx = em_rx(&s0);
        subwi(&s0, W12, k_rmap[R_ESP], 4);
        g_jit.retn_rx = em_rx(&s0);
        {
            uint32_t *x1 = s0.p;
            E(&s0, 0xB6F80000u | 23u | 0x01000000u); /* tbnz x23, #63 */
            E(&s0, 0x39400000u | 24u << 5 | W10);    /* ldrb w10, [x24] */
            uint32_t *x2 = fwd_cb(&s0, J_CBNZ, W10);
            pv_slot(&s0, W12);
            ldrw(&s0, W11, W12, OFF(pv) + 8);
            ldrx(&s0, W13, W12, OFF(pv));
            cmpw(&s0, W11, W9);
            uint32_t *no = fwd_bcond(&s0, COND_NE);
            E(&s0, 0xD65F0000u | 13u << 5);          /* ret x13 */
            patch(&s0, no);                          /* otra vuelta: en la tabla */
            ldrx(&s0, W10, XC, OFF(st_busca));
            E(&s0, 0x9100054Au);
            strx(&s0, W10, XC, OFF(st_busca));
            E(&s0, 0x4A49412Au);                     /* eor w10, w9, w9, lsr #16 */
            E(&s0, 0x1200454Au);                     /* and w10, w10, #0x3FFFF */
            movx(&s0, W11, (uint64_t)(uintptr_t)g_jtab);
            E(&s0, 0x8B0A116Bu);                     /* add x11, x11, x10, lsl #4 */
            ldrw(&s0, W12, W11, 0);
            cmpw(&s0, W12, W9);
            uint32_t *x3 = fwd_bcond(&s0, COND_NE);
            ldrx(&s0, W13, W11, 8);
            uint32_t *x4 = fwd_cb(&s0, J_CBZ | 0x80000000u, W13);
            E(&s0, 0xD61F0000u | 13u << 5);          /* br x13 */
            patch(&s0, x1);
            patch(&s0, x2);
            patch(&s0, x3);
            patch(&s0, x4);
        }
        g_jit.nada_rx = em_rx(&s0);
        strw(&s0, W9, XC, OFF(eip));
        movw(&s0, X0, 0);
        {
            intptr_t d = ((intptr_t)g_jit.epi_rx - (intptr_t)em_rx(&s0)) >> 2;
            E(&s0, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu)); /* b al epílogo */
        }
        /* v0.20.66: las rutinas de cpu_rut.inc, tal cual (no dependen de dónde estén) */
        while ((uintptr_t)s0.p & 63u) {
            s0.p++;
        }
        g_jit.rut_rx = em_rx(&s0);
        memcpy(s0.p, k_rut, sizeof(k_rut));
        s0.p += sizeof(k_rut) / 4;
        size_t len = (size_t)((uint8_t *)s0.p - g_jit.rw);
        jit_publish(0, len);
        jit_begin_write();
        g_jit.base = (len + 63) & ~(size_t)63;
        g_jit.used = (g_jit.base + JIT_TROZO - 1) & ~(size_t)(JIT_TROZO - 1);
    }
    bool xc_off = false;
    if (g_jit_lento < 0) {
        const char *l = getenv("CPU_JIT_LENTO");
        g_jit_lento = l ? atoi(l) : 0;
    }
    if (g_pv_on < 0) {
        g_pv_on = getenv("CPU_SIN_VUELTAS") == NULL ? getenv("CPU_RET_LARGO") ? 2 : 1 : 0;
    }
    if (g_jit_no_x87 < 0) {
        g_jit_no_x87 = getenv("CPU_SIN_X87") != NULL;
    }
    if (g_jit_no_opt < 0) {
        g_jit_no_opt = getenv("CPU_SIN_LIMPIAR") != NULL;
    }
    if (g_jit_no_grp < 0) {
        g_jit_no_grp = getenv("CPU_SIN_GRUPOS") != NULL;
    }
    if (g_jit_no_nzmem < 0) {
        g_jit_no_nzmem = getenv("CPU_SIN_NZ") != NULL;
    }
    if (g_jit_xc < 0) {
        g_jit_xc = getenv("CPU_SIN_XMM") == NULL;
    }
    unsigned nz_lvl = g_jit_no_nzmem ? 0 : 2;
    for (int attempt = 0; attempt < 2; attempt++) {
        b->slow = 0;
        b->helper = 0;
        Em e;
        memset(&e, 0, sizeof(e)); /* v0.18.73: nada sin inicializar */
        /* primero las Insn (las funciones de C las reciben) y luego el código */
        size_t ibytes = sizeof(JHdr) + (((size_t)b->n * sizeof(Insn) + 15) & ~(size_t)15);
        if (g_jit.hot + 256 > g_jit.hot_end || g_jit.cold + ibytes + 512 > g_jit.cold_end) {
            jit_trozo();
        }
        const bool nuevo = g_jit.hot + JIT_CORRE == g_jit.hot_end; /* el trozo, sin nada todavía */
        size_t data_off = g_jit.cold;
        JHdr hdr = {.ppage = b->ppage, .gen = b->gen, .eip = b->eip, .n = b->n, .np = b->npag};
        for (unsigned k = 0; k < b->npag; k++) {
            hdr.pp[k] = b->pag[k].pp, hdr.pg[k] = b->pag[k].gen;
        }
        memcpy(g_jit.rw + data_off, &hdr, sizeof(hdr));
        memcpy(g_jit.rw + data_off + sizeof(JHdr), b->in, (size_t)b->n * sizeof(Insn));
        e.insn_rx = (const Insn *)(g_jit.rx + data_off + sizeof(JHdr));
        e.p = (uint32_t *)(g_jit.rw + g_jit.hot);
        e.end = (uint32_t *)(g_jit.rw + g_jit.hot_end);
        e.nexits = 0;
        e.full = false;
        e.fallback = false;
        e.lf_kind = 0;
        e.lf_zres = false; /* v0.18.73: sin esto venía con basura (saltos al revés) */
        e.ncold = e.npool = e.ncad = 0;
        e.nzcv = e.nzcv_prev = 0;
        e.jcc_site = NULL;
        e.jcc_none = false;
        e.exit_eip = 0;
        e.fj = false;
        e.nlink = 0;
        e.ic_ldr_eip = NULL;
        pc_drop_all(&e);
        e.pc_cand = false;
        e.nz_lvl = nz_lvl;
        e.grp = false;
        uint8_t nz_kind = 0;
        e.xc_on = g_jit_xc && !xc_off;
        if (g_jit_flat < 0) {
            g_jit_flat = getenv("CPU_SIN_FASTMEM") == NULL;
        }
        /* v0.18.88: la memoria plana si la hay y no falló ningún tramo (entonces la pila podría no estar) */
        e.flat = g_jit_flat && c->vm->flat && c->vm->fslow && !c->vm->flat_fails;
        e.grp = e.flat && g_link_on && !g_jit_lento && !g_jit_no_grp;
        {
            unsigned nx = 0;
            for (unsigned i = 0; i < b->n; i++) {
                nx += fk_x87(&b->in[i]) ? b->in[i].fn == x_vec ? 2 : 1 : 0;
            }
            e.fk_can = nx >= 2 && g_link_on && b->x87miss < 3 && !g_jit_no_x87;
            e.fk_top = c->fp.top;
            e.fk_emp = c->fp.empty;
            e.fk_cw = c->fpu_cw;
        }
        e.xl = e.xd = 0;
        e.xz = 0;
        e.mm1 = false;
        e.ea_mark = NULL;
        memset(e.pc, 0, sizeof(e.pc));
        e.pc_clock = 0;
        uint32_t *start = e.p;
        Slow bx = {{0}, 0}; /* no se puede entrar: vuelve a run_blocks */
        /* entrada desde otro bloque */
        uint32_t *chain = e.p;
        e.page = b->eip >> 12;
        e.blk_last = b->in[b->n - 1].fn == x_ret_in ? b->in[b->n - 1].next - 1 : b->in[b->n - 1].start;
        e.nxfail = 0;
        /* v0.22.14: vgen[] de su página dice las dos cosas (página física y
         * código): 2 instrucciones en vez de 7 */
        uint32_t vp = b->eip >> 12, vg = c->vm->vgen[vp];
        /* v0.20.50: lo que se comprueba al llegar de otra página (y el perfil) va
         * antes de la entrada rápida; si a este bloque casi seguro se llega desde
         * la suya (no parece el principio de una función ni la vuelta de un call),
         * aparte: era una de cada 8 instrucciones de lo que corre */
        const bool lejos = entra_de_lejos(c, b->eip);
        if (lejos) {
            emit_entrada(&e, &bx, vp, vg, data_off);
        }
        uint32_t *fast = e.p; /* v0.18.62: desde la misma página se entra aquí */
        for (unsigned k = 0; k < b->npag; k++) { /* v0.20.65: las otras se miran siempre */
            emit_vgen(&e, &bx, b->pag[k].vp, c->vm->vgen[b->pag[k].vp]);
        }
        /* v0.18.86: solo se resta; si no alcanza o hay una interrupción, lo
         * ven las salidas hacia atrás (exit_check) */
        E(&e, 0xD1000000u | b->n << 10 | 23u << 5 | 23u); /* sub x23, x23, #n */
        uint32_t cnt = 0;
        bool stale = false;
        /* etapa 5, superbloques: un jcc a mitad del bloque; si salta, sale
         * por aquí con las instrucciones hechas hasta él */
        uint32_t *side_at[BLK_MAX];
        unsigned side_k[BLK_MAX], nside = 0;
        uint32_t side_tgt[BLK_MAX]; /* 0: el EIP ya está puesto */
        uint8_t fl_live_at[BLK_MAX], fl_tgt[BLK_MAX];
        fl_live(c, b, fl_live_at, fl_tgt);
        for (unsigned i = 0; i < b->n; i++) {
            if (g_jit_no_dead < 0) {
                g_jit_no_dead = getenv("CPU_SIN_MUERTOS") != NULL;
            }
            if (g_jit_no_runs < 0) {
                g_jit_no_runs = getenv("CPU_SIN_RACHAS") != NULL;
            }
            unsigned nzu = 0;
            uint32_t *seg = e.p;
            unsigned np0 = e.npool, nc0 = e.ncold, ne0 = e.nexits, ng0 = e.ngmiss;
            e.eip_w9 = false;
            e.call_w12 = false;
            unsigned nz0 = e.nzero;
            e.force_cold = false;
            e.lf_dead = !g_jit_no_dead && lf_dead_src(&b->in[i]) && !fl_live_at[i];
            e.cf_dead = !g_jit_no_dead && !(fl_live_at[i] & FL_C);
            e.nzcv_only = !g_jit_no_dead && !e.lf_dead && nzcv_only_at(b, i, fl_tgt, fl_live_at, &e.nzcv_cc, e.nz_lvl, &nzu);
            e.cur_b = b;
            e.cur_in = &b->in[i];
            e.cur_i = i;
#ifdef CPU_TEST_API
            g_test_mark[i] = g_test_mark[i + 1] = (uint32_t)(e.p - start);
#endif
            e.ea_mark = NULL;
            e.pc_cand = false;
            /* v0.18.80: los xmm en registros */
            if (e.xc_on) {
                const Insn *xi = &b->in[i];
                if (xi->fn == x_kcall) {
                    xc_drop(&e);
                } else if (xi->fn == x_jcc || i + 1 == b->n) {
                    xc_flush(&e); /* puede salir del bloque */
                }
                e.xc_locked = false;
                xc_pre(&e, xi);
                e.xc_locked = true;
            }
            if (b->in[i].fn == x_jcc || (i + 1 == b->n && !fk_x87(&b->in[i])) || b->in[i].fn == x_kcall) {
                fk_flush(&e); /* v0.22.14: puede salir del bloque */
            }
            e.k0 = e.k;
            e.xd_before = e.xd;
            e.xc_cd = e.xd;
            e.xc_cl = e.xl;
            e.xw_first = NULL;
            e.fold = false;
            e.fx_at = NULL;
            e.nzk = 0;
            e.nzl = nz_kind && i <= e.nz_until ? nz_kind : 0;
            e.jcc_site = NULL;
            e.jcc_none = false;
            e.exit_eip = 0;
            e.fj = false;
            unsigned run = emit_stack_run(&e, b, i, c->vm);
            if (!run) {
                run = emit_cad_run(&e, b, i, c->vm); /* v0.20.70 */
            }
            if (run) {
                for (unsigned j = 0; j < run; j++) {
                    hp_after(&e, &b->in[i + j], seg);
                }
                seg_clean(&e, seg, np0, nc0, ne0, ng0, nz0);
                i += run - 1;
                stale = true;
                e.lf_dead = false;
                e.cf_dead = false;
                e.nzcv_only = false;
                pc_drop_all(&e);
                e.nz_bad = e.nz_bad || (e.nzl && nz_clobber(seg, e.p));
                continue;
            }
            if (g_jit_pc < 0) {
                g_jit_pc = getenv("CPU_SIN_PAGINA") == NULL;
            }
            e.pc_cand = g_jit_pc && (pc_cand_insn(&b->in[i]) || pc_stack_op(&b->in[i]));
            stale = emit_insn(&e, b, i, c->vm);
            hp_after(&e, &b->in[i], seg);
            e.pc_cand = false;
            if (e.nzcv_only) {
                nz_kind = nz_lvl && nzcv_tp(b, i) ? (uint8_t)LFK_TP : (uint8_t)nzcv_kind(&b->in[i]);
                e.nz_until = nzu;
                e.nz_bad = e.nz_bad || e.nzcv != nz_kind;
            } else if (e.nzl) {
                InsnFn nf = b->in[i].fn;
                bool rd = nf == x_jcc || nf == x_setcc || nf == x_cmov || is_lahf(&b->in[i]);
                e.nz_bad = e.nz_bad || nz_clobber(seg, e.p) || (rd && e.nzcv_prev != nz_kind);
            } else if (e.nzcv && nz_clobber(seg, e.p) && nz_keep(&b->in[i], 2)) {
                e.nzcv = 0; /* los guardó también en lf_*: de ahí */
            }
            e.lf_dead = false;
            e.cf_dead = false;
            e.nzcv_only = false;
            int32_t esp_d;
            bool esp_k = esp_adjust(&b->in[i], &esp_d);
            for (int k = 0; k < 2; k++) {
                if (stale && esp_k && e.pc[k].live && e.pc[k].base == R_ESP && e.pc[k].index == NOREG) {
                    e.pc[k].d0 -= esp_d; /* v0.18.86: ESP corrido una cantidad fija: la misma página */
                    if (e.pc[k].d0 > 0x40000 || e.pc[k].d0 < -0x40000) {
                        e.pc[k].live = false;
                    }
                    continue;
                }
                if (e.pc[k].live && (!stale ||
                                     (e.pc[k].base != NOREG && pc_writes(&b->in[i], e.pc[k].base)) ||
                                     (e.pc[k].index != NOREG && pc_writes(&b->in[i], e.pc[k].index)))) {
                    e.pc[k].live = false;
                }
            }
            seg_clean(&e, seg, np0, nc0, ne0, ng0, nz0);
            if (b->in[i].fn == x_jcc && i + 1 < b->n && !e.jcc_none) {
                if (e.jcc_site) { /* b.cond directo: la salida pone el EIP del destino */
                    side_at[nside] = e.jcc_site;
                    side_tgt[nside] = b->in[i].imm;
                } else {
                    ldrw(&e, W9, XC, OFF(eip));
                    movw(&e, W10, b->in[i].next);
                    cmpw(&e, W9, W10);
                    side_at[nside] = fwd_bcond(&e, COND_NE);
                    side_tgt[nside] = 0;
                }
                side_k[nside++] = i + 1;
            }
        }
#ifdef CPU_TEST_API
        g_test_mark[b->n] = (uint32_t)(e.p - start);
#endif
        e.xc_locked = false;
        xc_flush(&e); /* v0.18.80: los xmm cambiados, a memoria antes de salir */
        fk_flush(&e);
        if (e.xc_bad) { /* no se pudo con los xmm en registros: otra vez sin eso */
            xc_off = true;
            attempt--;
            continue;
        }
        if (e.nz_bad && nz_lvl) { /* algo de en medio usó NZCV: con menos */
            nz_lvl--;
            attempt--;
            continue;
        }
        /* terminó: el siguiente (v0.18.61: si es fijo, por su casilla) */
        uint32_t fixed = stale ? b->in[b->n - 1].next : e.exit_eip;
        if (stale && !g_link_on) {
            movw(&e, W9, b->in[b->n - 1].next);
            strw(&e, W9, XC, OFF(eip));
        }
        if (g_link_on && e.fj) {
            uint32_t *tk = fwd_bcond(&e, e.fj_cc);
            emit_link(&e, e.fj_next);
            patch(&e, tk);
            emit_link(&e, e.fj_taken);
        } else if (g_link_on && fixed) {
            const Insn *li = &b->in[b->n - 1];
            if (g_pv_on && li->fn == x_call && fixed == li->imm && fixed != li->next) {
                uint32_t *adr = emit_pv_push(&e, li->next, e.call_w12); /* v0.20.50 */
                emit_link_op(&e, fixed, 0x94000000u, false);
                emit_pv_back(&e, adr, li->next);
            } else {
                emit_link(&e, fixed);
            }
        }
        /* un EIP variable (ret...): lo busca; w9 = ese EIP */
        bool look_on = !g_link_on || !(e.fj || fixed), side_mem = false;
        for (unsigned k = 0; k < nside; k++) {
            look_on = look_on || !side_tgt[k];
            side_mem = side_mem || !side_tgt[k]; /* una salida que también usa este final */
        }
        if (!e.eip_w9) {
            ldrw(&e, W9, XC, OFF(eip));
        }
        uint32_t *look = e.p;
        uint32_t *miss1 = NULL, *miss2 = NULL;
        if (!look_on) {
            e.p = look - (e.eip_w9 ? 0 : 1);
        } else if (g_link_on && g_pv_on == 1 && e.eip_w9 && b->in[b->n - 1].fn == x_ret && b->in[b->n - 1].imm < 4092 && !side_mem) {
            uint32_t im = b->in[b->n - 1].imm; /* v0.20.50 */
            if (im) {
                subwi(&e, W12, k_rmap[R_ESP], 4 + im);
            }
            intptr_t d = ((intptr_t)(im ? g_jit.retn_rx : g_jit.ret_rx) - (intptr_t)em_rx(&e)) >> 2;
            E(&e, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu));
        } else {
        const Insn *vi = &b->in[b->n - 1];
        uint32_t *pv_adr = NULL;
        if (g_link_on && g_pv_on && vi->fn == x_call_e) {
            pv_adr = emit_pv_push(&e, vi->next, false); /* v0.20.50: antes de salir por el presupuesto: el ret la usará igual */
        }
        exit_check(&e, 1); /* v0.18.86: un EIP variable (ret...) puede cerrar un ciclo */
        if (g_link_on && g_pv_on && vi->fn == x_ret && vi->imm < 4092) {
            /* v0.20.50: ¿es la vuelta del call que dejó esta casilla? */
            subwi(&e, W12, k_rmap[R_ESP], 4 + vi->imm);
            pv_slot(&e, W12);
            ldrw(&e, W11, W12, OFF(pv) + 8);
            ldrx(&e, W13, W12, OFF(pv));
            cmpw(&e, W11, W9);
            uint32_t *no = fwd_bcond(&e, COND_NE);
            E(&e, 0xD65F0000u | 13u << 5);           /* ret x13 */
            patch(&e, no);
        }
        if (pv_adr) { /* call [..]: como abajo, pero el salto es uno solo, "blr" */
            e.ic_ldr_eip = e.p;
            E(&e, 0x18000000u | W12);                /* ldr w12, caché.eip (se parchea) */
            e.ic_ldr_entry = e.p;
            E(&e, 0x58000000u | 13u);                /* ldr x13, caché.entrada */
            cmpw(&e, W12, W9);
            uint32_t *si = fwd_bcond(&e, COND_EQ);
            e.ic_adr = e.p;
            E(&e, 0x10000000u | 14u);                /* adr x14, caché */
            intptr_t pg = (intptr_t)(g_jit.ic_rx >> 12) - (intptr_t)(em_rx(&e) >> 12);
            E(&e, 0x90000000u | ((uint32_t)pg & 3u) << 29 | ((uint32_t)(pg >> 2) & 0x7FFFFu) << 5 | 13u); /* adrp x13, ic_rx */
            E(&e, 0x91000000u | (uint32_t)(g_jit.ic_rx & 0xFFFu) << 10 | 13u << 5 | 13u); /* add x13, x13, #:lo12: */
            patch(&e, si);
            E(&e, 0xD63F0000u | 13u << 5);           /* blr x13 */
            emit_pv_back(&e, pv_adr, vi->next);
        } else if (g_link_on) {
            /* v0.18.63: primero la caché del último EIP de aquí (ret a quien
             * llamó, el mismo salto indirecto); si no, el resolvedor común */
            e.ic_ldr_eip = e.p;
            E(&e, 0x18000000u | W12);                /* ldr w12, caché.eip (se parchea) */
            cmpw(&e, W12, W9);
            uint32_t *icm = fwd_bcond(&e, COND_NE);
            e.ic_ldr_entry = e.p;
            E(&e, 0x58000000u | 13u);                /* ldr x13, caché.entrada */
            E(&e, 0xD61F0000u | 13u << 5);           /* br x13 */
            patch(&e, icm);
            e.ic_adr = e.p;
            E(&e, 0x10000000u | 14u);                /* adr x14, caché */
            intptr_t d = ((intptr_t)g_jit.ic_rx - (intptr_t)em_rx(&e)) >> 2;
            E(&e, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu));
        } else {
            E(&e, 0x4A49412Au);                          /* eor w10, w9, w9, lsr #16 */
            E(&e, 0x1200454Au);                          /* and w10, w10, #0x3FFFF (JTAB - 1) */
            movx(&e, W11, (uint64_t)(uintptr_t)g_jtab);
            E(&e, 0x8B0A116Bu);                          /* add x11, x11, x10, lsl #4 */
            ldrw(&e, W12, W11, 0);
            cmpw(&e, W12, W9);
            miss1 = fwd_bcond(&e, COND_NE);
            ldrx(&e, W13, W11, 8);
            miss2 = fwd_cb(&e, J_CBZ | 0x80000000u, W13); /* cbz x13 */
            E(&e, 0xD61F0000u | 13u << 5);               /* br x13 */
        }
        }
        /* las salidas de los jcc de en medio: devuelve al presupuesto las que
         * no se hicieron, cuenta las hechas y busca el siguiente */
        for (unsigned k = 0; k < nside; k++) {
            patch(&e, side_at[k]);
            if (side_tgt[k] && !g_link_on) {
                movw(&e, W9, side_tgt[k]);
                strw(&e, W9, XC, OFF(eip));
            }
            E(&e, 0x91000000u | (b->n - side_k[k]) << 10 | 23u << 5 | 23u); /* add x23, x23, #(n - k) */
            if (side_tgt[k] && g_link_on) {
                emit_link(&e, side_tgt[k]);
            } else {
                ldrw(&e, W9, XC, OFF(eip));
                E(&e, 0x14000000u | ((uint32_t)(look - e.p) & 0x3FFFFFFu)); /* b look */
            }
        }
        emit_ic(&e);
        /* v0.20.40: hasta aquí lo que corre; lo demás, a la otra parte del trozo */
        uint32_t *hot_stop = e.p;
        e.p = (uint32_t *)(g_jit.rw + data_off + ibytes);
        e.end = (uint32_t *)(g_jit.rw + g_jit.cold_end);
        /* v0.18.86: sin presupuesto o con una interrupción al salir: el
         * bloque está hecho, al despachador con su EIP */
        uint32_t *xf_done[BLK_MAX + 4];
        unsigned nxf = 0;
        for (unsigned k = 0; k < e.nxfail; k++) {
            patch(&e, e.xfail[k].at[0]);
            patch(&e, e.xfail[k].at[1]);
            if (e.xfail[k].eip != 1) { /* 1: el de w9 */
                movw(&e, W9, e.xfail[k].eip);
            }
            strw(&e, W9, XC, OFF(eip));
            xf_done[nxf++] = fwd_b(&e);
        }
        for (unsigned k = 0; k < nxf; k++) {
            patch(&e, xf_done[k]);
        }
        if (nxf) {
            movw(&e, X0, 0);
            intptr_t d = ((intptr_t)g_jit.epi_rx - (intptr_t)em_rx(&e)) >> 2;
            E(&e, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu)); /* b al epílogo común */
        }
        if (!lejos) { /* v0.20.50: la entrada de lejos, aquí */
            chain = e.p;
            emit_entrada(&e, &bx, vp, vg, data_off);
            E(&e, 0x14000000u | ((uint32_t)(fast - e.p) & 0x3FFFFFFu));
        }
        /* no se pudo entrar: el EIP es el de este bloque y nada hecho */
        uint32_t *out = e.p;
        for (unsigned k = 0; k < bx.n; k++) {
            patch(&e, bx.at[k]);
        }
        movw(&e, W9, b->eip);
        strw(&e, W9, XC, OFF(eip));
        patch(&e, miss1);
        patch(&e, miss2);
        movw(&e, X0, 0);
        {
            intptr_t d = ((intptr_t)g_jit.epi_rx - (intptr_t)em_rx(&e)) >> 2;
            E(&e, 0x14000000u | ((uint32_t)d & 0x3FFFFFFu)); /* b al epílogo común */
        }
        emit_colds(&e, b, c->vm); /* los caminos lentos, fuera de la línea */
        emit_cads(&e, b, c->vm);
        emit_links(&e);           /* los trocitos de las salidas fijas */
        if (e.full) {
            /* no cupo en lo que queda del trozo: en otro. En uno entero ya no
             * cabe nunca (o no alcanzó una de las tablas): sin traducir */
            if (nuevo) {
                break;
            }
            jit_trozo();
            continue;
        }
        for (unsigned k = 0; k < e.nexits; k++) {
            uintptr_t at = (uintptr_t)g_jit.rx + (uintptr_t)((uint8_t *)e.exits[k] - g_jit.rw);
            *e.exits[k] |= (uint32_t)(((intptr_t)g_jit.epi_rx - (intptr_t)at) >> 2) & 0x3FFFFFFu;
        }
        size_t off = (size_t)((uint8_t *)start - g_jit.rw), len = (size_t)((uint8_t *)hot_stop - (uint8_t *)start);
        size_t clen = (size_t)((uint8_t *)e.p - (g_jit.rw + data_off));
#ifdef __SWITCH__
        if (g_jit.j.type == JitType_CodeMemory) { /* con la otra, todo el búfer de una vez */
            jit_publish(data_off, clen);
        }
#else
        jit_publish(data_off, clen);
#endif
        jit_publish(off, len);
        g_jit.hot = (off + len + 15) & ~(size_t)15;
        g_jit.cold = (data_off + clen + 15) & ~(size_t)15;
        g_jit.nhot += len;
        g_jit.ncold += clen;
        b->jit = (void *)(g_jit.rx + off);
        b->jit_chain = (void *)(g_jit.rx + (size_t)((uint8_t *)chain - g_jit.rw));
        b->jit_fast = (void *)(g_jit.rx + off + (size_t)((uint8_t *)fast - (uint8_t *)start));
        b->jit_out = (void *)(g_jit.rx + off + (size_t)((uint8_t *)out - (uint8_t *)start));
        if (b->old_chain && b->old_epoch == g_jit.epoch && g_link_on) { /* quien iba al de antes, a este */
            jit_patch_b((uintptr_t)b->old_chain, (uintptr_t)b->jit_chain);
            jit_patch_b((uintptr_t)b->old_fast, (uintptr_t)b->jit_fast);
        }
        b->old_chain = NULL;
        b->jcnt = cnt;
        b->jit_epoch = g_jit.epoch;
        g_jit.compiled++;
        return true;
    }
    jit_publish(0, 0);
    return false;
}
