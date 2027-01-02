/*
 * XboxNX — área del kernel de Xbox (etapa 2a).
 *
 * Igual que hakuX (native/kernel/kernel.c, GPL-3.0-or-later): el kernel vive
 * en 0x80010000 (física 0x10000). Cada función exportada tiene un trampolín
 * de 8 bytes "int 0x3F; ordinal; hlt" que entra al kernel nativo (etapa 3), y
 * cada dato exportado una casilla de 0x40 bytes. Una cabecera PE con
 * directorio de exportaciones deja que el juego las busque por ordinal.
 */
#ifndef XBOXNX_KERNEL_H
#define XBOXNX_KERNEL_H

#include <stdbool.h>
#include <stdint.h>

#include "cpu.h"
#include "vm.h"

#define K_VA          0x80010000u
#define K_PA          0x00010000u
#define K_SIZE        0x00040000u
#define K_CALL_VECTOR 0x3Fu
#define K_ORDINAL_MAX 512u

typedef enum { KX_DATA, KX_IMPL, KX_TODO, KX_PARTIAL /* v0.18.89: solo en informes */ } KxKind;
typedef enum { KC_STD, KC_FAST, KC_CDECL, KC_DATA } KcConv;

typedef struct KExport {
    unsigned ordinal;
    const char *name;
    KxKind kind;
    KcConv conv;
    unsigned arg_bytes;   /* bytes de argumentos (fastcall: incluye ECX/EDX) */
} KExport;

/* Dónde está cada cosa del kernel (área en K_VA). */
#define K_TRAMPS    0x1000u  /* 8 bytes por ordinal */
#define K_STUB_HLT     (K_VA + 0x0F00u)  /* hlt */
#define K_STUB_RETURN  (K_VA + 0x0F08u)  /* el hilo volvió de su rutina: int 0x3F, 0x3FF */
#define K_ORD_THREAD_RETURN 0x3FFu
#define K_STUB_DPC_RETURN  (K_VA + 0x0F10u)  /* un DPC volvió: int 0x3F, 0x3FE */
#define K_ORD_DPC_RETURN    0x3FEu
#define K_STUB_ISR_RETURN  (K_VA + 0x0F18u)  /* un ISR volvió: int 0x3F, 0x3FD */
#define K_ORD_ISR_RETURN    0x3FDu
#define K_STUB_APC_RETURN  (K_VA + 0x0F20u)  /* un APC de usuario volvió: int 0x3F, 0x3FC */
#define K_ORD_APC_RETURN    0x3FCu
#define K_ORD_SIN_ATENDER   0x3FBu /* v0.20.37: nadie atrapó una excepción (tools/excepciones.s) */
#define K_EXCEPCIONES (K_VA + 0xC000u) /* su código, en una página para él solo */
/* v0.20.49: RtlEnterCriticalSection y RtlLeaveCriticalSection en x86, como en el
 * kernel de verdad (kernel.c, k_candados). Solo llaman a C si otro hilo la tiene
 * o la espera. Prince of Persia: T2T las llama 890 000 veces por segundo, y
 * salir del código traducido en cada una era la mitad de su tiempo. */
#define K_CANDADOS (K_VA + 0xD000u)
#define K_ORD_CS_ESPERA     0x3FAu /* la tiene otro (ya contado en LockCount) */
#define K_ORD_CS_DESPIERTA  0x3F9u /* se soltó, y otro la espera */
#define K_MAX_APC 32
#define K_KPCR_VA      (K_VA + 0x10000u)
#define K_ETHREAD_VA   (K_VA + 0x14000u)

/* Bytes que la llamada saca de la pila al volver (stdcall/fastcall). */
unsigned kernel_pop_bytes(const KExport *e);


#define K_MAX_REGIONS 1024
#define K_MAX_CONTIG  8192 /* v0.20.56: 2048 los llena un juego con muchas texturas */
#define K_POOL_RANGES 1024
#define K_MAX_HANDLES 4096

#define ST_SUCCESS                0x00000000u
#define ST_USER_APC               0x000000C0u
#define ST_INVALID_HANDLE         0xC0000008u
#define ST_INVALID_PARAMETER      0xC000000Du
#define ST_NO_MEMORY              0xC0000017u
#define ST_CONFLICTING_ADDRESSES  0xC0000018u
#define ST_OBJECT_TYPE_MISMATCH   0xC0000024u
#define ST_INSUFFICIENT_RESOURCES 0xC000009Au
#define ST_MEMORY_NOT_ALLOCATED   0xC00000A0u
#define ST_FREE_VM_NOT_AT_BASE    0xC000009Fu
#define ST_UNABLE_TO_FREE_VM      0xC000001Au
#define ST_NOT_COMMITTED          0xC000002Du

#define ST_TIMEOUT                0x00000102u
#define ST_INVALID_DEVICE_STATE   0xC0000184u

#define K_MAX_THREADS 64
#define K_MAX_WAIT    64
#define K_MAX_TIMERS  128
#define K_MAX_DPCS    64

/* Tiempo virtual: 1 ns por instrucción (el Pentium III de 733 MHz del Xbox
 * hace ~1 por ciclo). Cuando todos esperan, salta al siguiente plazo. */
#define K_NS_PER_INSTR 1u

/* Tipos de objeto (su "Type" es el dato exportado del kernel con ese nombre). */
typedef enum {
    OB_THREAD, OB_EVENT, OB_SEMAPHORE, OB_MUTANT, OB_TIMER, OB_FILE, OB_DEVICE, OB_SYMLINK, OB_DIRECTORY,
    OB_TYPES
} ObType;

struct Kernel;
struct Cpu;

/* Una llamada al kernel en curso: argumentos ya leídos (stdcall: de la pila;
 * fastcall: ECX, EDX y luego la pila). */
typedef struct KCall {
    struct Kernel *k;
    Vm *vm;
    struct Cpu *cpu;
    uint32_t a[12];
    bool block;      /* la llamada dejó al hilo esperando: EAX llega al despertar */
    bool resched;    /* replanificar al volver (ceder, hilo nuevo, terminar) */
    bool ended;      /* el hilo actual terminó */
    uint32_t tail_eip; /* no volver: saltar a tail_eip(tail_arg) con la vuelta del que llamó */
    uint32_t tail_arg;
    uint32_t tail_args[3]; /* con tail_n = 3: los 3 argumentos (en el sitio de los suyos) */
    uint8_t tail_n;
    uint32_t sigue_en; /* v0.20.37: seguir en ese código, con la pila y los argumentos como están */
    bool apc;          /* una espera alertable con APC pendientes: correrlos y devolver STATUS_USER_APC */
    char note[64];   /* detalle para el registro (el archivo que abre...) */
} KCall;
typedef uint64_t (*KFn)(KCall *c);

typedef struct KRegion {
    uint32_t base, size, protect;
    bool image;
} KRegion;

typedef struct KContig {
    uint32_t va, size, protect;
} KContig;

typedef struct KRange {
    uint32_t va, len;
} KRange;

typedef struct KHandle {
    uint32_t object;
    uint8_t type;
} KHandle;

typedef enum { KT_FREE, KT_READY, KT_RUNNING, KT_WAITING, KT_DEAD } KtState;

typedef struct KCtx {
    uint32_t r[8], eip, flags;
    uint16_t fpu_cw, fpu_sw;
    uint32_t mxcsr;
    CpuFp fp;        /* x87, MMX y SSE */
    uint8_t irql;    /* su IRQL (KPCR+0x24) */
} KCtx;

typedef struct KThread {
    KtState state;
    bool system;               /* del kernel (el de las interrupciones) */
    uint32_t id;
    uint32_t ethread, stack_base, stack_limit, tib, exception_list;
    uint32_t start;            /* rutina de inicio (para mostrar) */
    KCtx ctx;
    int priority;
    unsigned suspend;
    uint32_t exit_status;
    uint64_t instructions;     /* cuántas ejecutó */
    /* espera */
    uint32_t wait_obj[K_MAX_WAIT];
    unsigned nwait;
    bool wait_all;
    bool has_deadline;
    uint64_t deadline_ns;
    uint32_t wait_cs;          /* sección crítica que tomará al despertar */
    const char *wait_what;     /* qué llamada espera */
    /* APC de usuario pendientes: rutina y 3 argumentos (stdcall); corren
     * cuando el hilo hace una espera alertable (ReadFileEx, SleepEx...) */
    uint32_t apc[K_MAX_APC][4];
    unsigned napc;
    bool in_apc;
    uint32_t apc_ret_eip, apc_ret_esp; /* a dónde vuelve la espera tras los APC */
    /* v0.20.35, para que ningún hilo se quede sin turno (kps.c) */
    uint64_t listo_ns;         /* desde cuándo está listo sin correr (0: no lo está) */
    uint64_t hambre_ns;        /* hasta cuándo se le da el tiempo que otro pasa esperando */
    uint32_t impulso;          /* instrucciones que le quedan yendo antes que los demás */
} KThread;

typedef struct KTimerRec {
    uint32_t timer, dpc;
    uint64_t due_ns, period_ns;
} KTimerRec;

typedef struct Kernel {
    uint32_t tramp_va[K_ORDINAL_MAX];
    uint32_t data_va[K_ORDINAL_MAX];
    Vm *vm;
    KFn impl[K_ORDINAL_MAX];
    uint32_t type_va[OB_TYPES];
    uint32_t current_thread;     /* ETHREAD del hilo que corre */
    /* memoria (kmm.c) */
    KRegion regions[K_MAX_REGIONS];
    unsigned nregions;
    KContig contig[K_MAX_CONTIG];
    unsigned ncontig;
    uint32_t gpu_instance_end;
    uint32_t stack_next;         /* siguiente pila en el espacio del sistema */
    /* pool (kmm.c) */
    KRange pool_free[K_POOL_RANGES];
    unsigned pool_nfree;
    uint32_t pool_len, pool_used;
    uint32_t spare_used, contig_fails; /* v0.22.4 */
    uint32_t contig_fallo;       /* v0.20.56: el tamaño del último que no cupo */
    unsigned contig_juntos; /* v0.20.56: los que cupieron moviendo páginas */
    /* objetos (kob.c) */
    KHandle handles[K_MAX_HANDLES];
    unsigned nobjects;
    /* v0.20.56: los archivos cerrados, un rato apartados antes de devolver su memoria */
    uint32_t cerrados[256];
    unsigned ncerrados;
    unsigned muertos;            /* hilos que terminaron y aún tienen su pila */
    unsigned enterrados;         /* pilas devueltas */
    /* hilos y tiempo (kps.c) */
    KThread threads[K_MAX_THREADS];
    int cur;                     /* hilo que corre (índice), -1 ninguno */
    unsigned next_id;
    uint64_t now_ns;             /* tiempo virtual desde el arranque */
    unsigned ns_per_instr;       /* cuánto tiempo virtual vale una instrucción */
    unsigned quantum_count;
    KTimerRec timers[K_MAX_TIMERS];
    unsigned ntimers;
    uint32_t dpc_queue[K_MAX_DPCS];
    unsigned ndpc;
    bool in_dpc;
    volatile uint8_t irq_kick;   /* el hardware levantó una interrupción: que la CPU vuelva pronto */
    bool sondea;                 /* v0.20.40: el juego solo pregunta si la GPU terminó, una y otra vez (hw.c) */
    unsigned sondeos;            /* cuántas esperas de esas se acortaron */
    /* v0.20.7: held: el turno venció con el IRQL alto (no se podía cambiar de
     * hilo); lower_now: ya bajó y hay algo pendiente (un DPC o ese turno) */
    bool held, lower_now;
    uint64_t reads_wait;         /* v0.20.10: lecturas en las que solo esperó el hilo que las pidió */
    char sigs[900];              /* v0.20.8: las firmas que se comprobaron (sin las claves), para el informe */
    bool cpu_not_thread; /* la CPU tiene lo de un DPC que ya volvió: no guardarlo en el hilo */
    /* v0.20.24: una interrupción en medio de un DPC (en el Xbox entran: tienen
     * más IRQL): el DPC a medias, hasta que el ISR vuelva */
    KCtx dpc_ctx;
    uint32_t dpc_pcr[4];         /* sus campos del KPCR */
    int dpc_cur;
    bool dpc_int;
    unsigned isrs_dpc;           /* cuántas hubo */
    unsigned spin_dpc;           /* esperas por la hora dentro de un DPC que se acortaron */
    uint32_t dpc_stack_top;
    unsigned dpcs_run, switches;
    /* archivos (kio.c) */
    const struct XDisc *disc;    /* el disco del juego (D:) */
    char hdd_root[192];          /* carpeta del disco duro virtual */
    char hdd_partidas[192];      /* v0.20.53: la de las partidas (UDATA y TDATA), si es otra */
    unsigned files_open, reads, writes;
    char last_io[72];            /* la última lectura o escritura (para la pantalla) */
    unsigned apcs_queued, apcs_run, apc_lost;
    unsigned waits_zero; /* v0.18.94: esperas con plazo 0 que no se cumplieron (y cedieron el turno) */
    unsigned open_fails;         /* aperturas de archivos que fallaron */
    char last_fail[72];          /* la última que falló, con su código */
    uint64_t bytes_read;
    /* sistema (ksys.c) */
    /* v0.20.4: la página de XLaunchNewImage que dejó el ejecutable anterior y
     * su ruta ("\\Device\\CdRom0;update.xbe"); boot_path vacía: el disco */
    const uint8_t *boot_page;
    char boot_path[200];
    const struct XDisc *xbe_src;                   /* v0.20.3: de dónde se lee (NULL: disc) */
    uint32_t xbe_base, xbe_sector, xbe_size;  /* el XBE en memoria y en el disco */
    uint64_t boot_filetime;      /* hora real al arrancar (100 ns desde 1601) */
    int64_t time_offset;         /* lo que NtSetSystemTime movió el reloj */
    uint32_t av_saved;
    /* interrupciones (kps.c + hw.c) */
    uint32_t irq_obj[32];        /* KINTERRUPT conectado por nivel del bus */
    int isr_thread;              /* hilo del kernel que corre los ISR, -1 sin crear */
    int isr_from;                /* hilo interrumpido a DISPATCH_LEVEL o más (+1; 0 ninguno) */
    bool in_isr;
    unsigned voces_nulas; /* v0.20.55: avisos de una voz que el juego no tiene (runner.c) */
    unsigned isrs_run;
    uint64_t idle_ns_skipped;    /* tiempo virtual saltado en bucles de espera */
    uint64_t skip_busy_ns, skip_busy_total; /* v0.22.10: de él, con el push buffer en marcha (en este cuadro; en total) */
    uint32_t skip_flips;         /* los cuadros mostrados cuando empezó skip_busy_ns */
    /* v0.20.26: turnos para los hilos de menos prioridad (kps.c) */
    bool cede;                   /* el hilo actual solo espera a la GPU: el turno, para otro */
    bool turno_corto;            /* y ese turno es corto (runner.c) */
    bool carga_prueba;           /* pruebas: como si estuviera cargando */
    bool video_visto;            /* v0.20.43: el juego convirtió un pedazo de un video (runner.c) */
    uint64_t video_t;            /* y cuándo, en tiempo real */
    bool video_color;            /* el color de los videos, hecho por XboxNX */
    void (*seccion_lista)(struct Kernel *k, uint32_t va, uint32_t n); /* código del juego recién cargado (runner.c) */
    /* v0.20.27: cargando, el reloj del juego sigue al de verdad (kps_carga_reloj) */
    uint64_t carga_real, carga_juego; /* la última vez que se miró: el de verdad y el del juego */
    /* v0.20.49: veces que el juego pidió la hora; las que iban al empezar este
     * cuadro, las del anterior, y qué cuadro es (kps.c, mirando_la_hora) */
    bool cs_ya; /* v0.20.49: el código x86 ya hizo la primera parte de la sección crítica */
    uint32_t horas, hora_base, hora_antes, hora_cuadro;
    /* v0.20.76: cuántas veces bajó el nivel de interrupción (KfLowerIrql), y si son tantas
     * que el juego solo está dando vueltas (kps.c, dando_vueltas) */
    uint32_t bajadas, baja_n;
    uint64_t baja_t;
    bool baja_gira;
    /* v0.20.77: el tiempo de verdad que el juego pasa preguntando si ya toca (kps_idle_skip),
     * para el reloj automático, y cómo terminan esas preguntas (resumen.txt) */
    uint64_t pregunta_t, pregunta_ns, salto_ns;
    uint32_t preg_otro, preg_sd, preg_pb, preg_salto;
    uint64_t carga_ns;           /* lo que se le sumó en total */
    /* v0.20.52: el vblank que solo la gráfica espera, antes (kps_adelanta_flip) */
    uint64_t cpu_ns;             /* tiempo del juego en instrucciones (sin esperas) */
    uint64_t flip_cpu, cuadro_cpu; /* el que llevaba en el último flip hecho; y el de un cuadro (media) */
    uint32_t flip_vb, cuadro_vb; /* en qué vblank fue; y vblanks por cuadro (media, en dieciseisavos) */
    bool sin_adelanto;           /* pruebas */
    unsigned adelantos;          /* cuántas veces, y cuánto */
    uint64_t adelanto_ns;
    unsigned cedidos;            /* cuántas veces */
    int cede_a;                  /* v0.20.35: para este, que llevaba mucho sin correr (índice + 1; 0: para cualquiera) */
    unsigned hambrientos, impulsos; /* turnos dados así */
    unsigned excepciones;        /* v0.20.37: las que lanzó el juego */
    char excepcion[96];          /* la última */
    unsigned dsp_esperas;        /* v0.20.48: esperas al DSP de los efectos (kps_espera_dsp), y cuánto tiempo del juego */
    uint64_t dsp_ns;
    unsigned pasadas;            /* v0.20.36: esperas a la GPU que ya habían pasado (kps_espera_pasada) */
} Kernel;

bool kernel_init(Kernel *k, Vm *vm);
/* v0.20.36: el bucle de D3D que espera a la GPU, si ella ya pasó de largo: lo termina (kps.c) */
bool kps_espera_pasada(Kernel *k, Cpu *c);
/* Registra la implementación de una exportación por nombre. */
void kernel_impl(Kernel *k, const char *name, KFn fn);
/* Cuántas funciones tienen implementación real aquí. */
unsigned kernel_real_count(const Kernel *k);
/* v0.18.89 (de la 0.18.86.4): funciones hechas a medias (contestan sin hacer
 * todo lo del Xbox: drivers, SMBus, red, crypto...) */
bool kernel_is_partial(unsigned ordinal);

/* Lo que el kernel deja listo al cargar el juego: XeImageFileName (la ruta
 * del XBE, como hakuX: \Device\CdRom0\default.xbe). */
bool kernel_title_loaded(Kernel *k, const char *image_path);
/* v0.20.4: la ruta de un reinicio, partida: qué es D:, y el archivo: del disco
 * (*disc, out: su nombre) o del disco duro (out: su ruta en la SD). false si no existe. */
bool kio_launch_path(Kernel *k, const char *path, char *dir, size_t dcap, bool *disc, char *out, size_t cap);
/* D: con el que arranca un ejecutable. */
void kio_set_d(const char *dir);
/* v0.20.5: las letras (.xtf) que los programas de Xbox Live buscan en C:, si faltan.
 * v0.20.6: antes, las originales del disco del jugador; devuelve cuántas halló. */
int kio_dash_fonts(Kernel *k);

/* kmm.c: memoria */
void kmm_register(Kernel *k);
bool kmm_pool_init(Kernel *k);
uint32_t kmm_pool_alloc(Kernel *k, uint32_t size);
void kmm_pool_free(Kernel *k, uint32_t va, uint32_t size);
/* La imagen del XBE como una reserva más (NtAllocateVirtualMemory la respeta). */
void kmm_add_image(Kernel *k, uint32_t base, uint32_t size);
/* Una pila en el espacio del sistema (0xD0000000+): devuelve su base (lo más
 * bajo) o 0. */
void kmm_stack_free(Kernel *k, uint32_t base, uint32_t size); /* v0.20.56 */
void kmm_diag(const Kernel *k, char *t, size_t n);
uint32_t kmm_stack_alloc(Kernel *k, uint32_t size);

/* kps.c: hilos, esperas y tiempo */
/* kio.c: archivos, discos, enlaces simbólicos y dispositivos (etapa 3c) */
void kio_register(Kernel *k);
/* El disco del juego y la carpeta del disco duro virtual (se crea si falta). */
#define K_CACHES 7 /* v0.20.44: particiones de caché del disco (en la consola, 3) */
int kio_cache(bool *vacia);
void kio_set_media(Kernel *k, const struct XDisc *disc, const char *hdd_root);
void kio_set_partidas(Kernel *k, const char *root); /* después de kio_set_media */
void kio_cierra(void);
void kio_olvida(void); /* v0.20.66: alguien más cambió archivos del disco: volver a leer sus carpetas */
void kio_nombres(uint64_t *leidas, uint64_t *dadas); /* carpetas leídas, y las veces que no hizo falta */
void kio_abrir_stats(uint64_t *n, uint64_t *ns); /* fopen de archivos del juego */
/* Se cerró el último handle de un objeto archivo. */
void kio_close(Kernel *k, uint32_t object);
/* Esperar a que las escrituras en segundo plano estén en la SD. */
void kio_sync(void);
void kio_exit(void); /* al salir de la app: termina el hilo de escritura */
/* v0.18.69: la caché de lecturas (bytes en la RAM, servidos de ella y de la SD) */
void kio_cache_stats(uint64_t *ram, uint64_t *hit, uint64_t *miss);
/* v0.18.71: las lecturas asíncronas (en un hilo aparte): ¿hay alguna en
 * curso?, terminar las listas (hilo principal), esperar a la SD hasta max_ns
 * cuando nadie puede correr (devuelve lo esperado), y cuántas van. */
bool kio_async_pending(void);
void kio_async_poll(Kernel *k);
bool kio_async_de(int ti); /* v0.20.56: ese hilo tiene lecturas en curso */
uint64_t kio_async_wait(Kernel *k, uint64_t max_ns);
uint64_t kio_async_waited(void); /* v0.20.49: en total, en tiempo real */
uint64_t kio_async_count(void);
int64_t kio_ocupa_error(Kernel *k, int part); /* pruebas */
int kio_nombres_error(void); /* pruebas: nombres guardados que no son los de la carpeta */
void kio_async_frenar(bool si); /* pruebas: las lecturas no terminan hasta soltarlas */
void rc_test_forget_disc(void);
void kio_dump(struct Kernel *k, void *file); /* los archivos abiertos (FILE *) */
/* El evento del objeto archivo (para esperar sobre su handle). */
#define K_FO_EVENT 0x38u

/* ksys.c: Rtl, configuración (EEPROM), cerrojos de lectura/escritura,
 * secciones del XBE, HAL, AV y criptografía Xc (etapa 3d) */
void ksys_register(Kernel *k);
/* Hora del sistema del Xbox (FILETIME). */
uint64_t kps_system_time(const Kernel *k);
uint64_t kps_system_time_at(const Kernel *k, uint64_t now_ns);
/* v0.22.14: KfRaise/LowerIrql, KeRaiseIrqlToDpcLevel y RtlEnter/LeaveCriticalSection
 * sin disputa, sin salir del JIT. false: la normal. */
bool kps_fast_call(Kernel *k, Cpu *c, unsigned ord, uint32_t *ret, uint32_t *pop);
/* Espera un objeto (para las funciones de otros módulos que bloquean). */
bool kps_can_block(const Kernel *k); /* v0.20.10: el hilo que llama puede quedarse esperando */
uint64_t kps_wait_one(KCall *c, uint32_t object, const char *what);

/* Un objeto quedó señalado: despierta a quien lo espera y, si es de más
 * prioridad que el hilo actual, pide replanificar. */
void kps_signaled(KCall *c);
void kps_register(Kernel *k);
/* Crea un hilo listo para correr en eip con la pila preparada por el que
 * llama (kps_thread_push). Devuelve el índice o -1. */
int kps_thread_create(Kernel *k, uint32_t stack_size, uint32_t tls_size, uint32_t ext_size);
/* Pone en la pila del hilo los dwords v[0..n) (v[0] queda arriba) y su eip. */
void kps_thread_start(Kernel *k, int t, uint32_t eip, const uint32_t *v, unsigned n);
/* Guarda/carga el contexto del CPU en/desde el hilo actual. */
void kps_save(Kernel *k, struct Cpu *c);
void kps_load(Kernel *k, struct Cpu *c);
bool kps_interrupt(Kernel *k, struct Cpu *c);
/* APC de usuario: encolar en el hilo ti; empezar a correrlos tras una
 * espera alertable (vuelve a ret_eip con ESP ret_esp); y su stub de vuelta. */
void kps_queue_apc(Kernel *k, int ti, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3);
void kps_apc_start(Kernel *k, struct Cpu *c, uint32_t ret_eip, uint32_t ret_esp);
void kps_apc_return(Kernel *k, struct Cpu *c);
uint32_t kernel_status_to_dos(uint32_t status);
/* El hilo actual espera en un bucle: si nadie más puede correr, el tiempo
 * virtual salta al siguiente evento (como mucho 20 ms). */
bool kps_espera_dsp(Kernel *k, uint32_t va); /* v0.20.48: el bucle mira va: si espera al DSP de los efectos, se atiende aquí */
void kps_idle_skip(Kernel *k, bool own); /* own: el bucle solo mira variables del juego */
/* Avanza el tiempo, dispara temporizadores, despierta esperas y elige el
 * siguiente hilo (o un DPC). Devuelve false si no hay nada que correr. */
bool kps_schedule(Kernel *k, struct Cpu *c, bool preempt);
/* v0.20.27: en cada vuelta de runner_slice, con la hora de verdad */
#define HORA_VECES 500u /* v0.20.49: por cuadro; con más, el juego solo está mirando la hora */
bool kps_carga_reloj(Kernel *k, uint64_t (*ahora)(void));
bool kps_adelanta_flip(Kernel *k);               /* v0.20.52: true: ya es el vblank */
void kps_flip_hecho(Kernel *k, uint32_t vblank); /* el ISR del vblank cambió de cuadro (hw.c) */
/* El hilo actual terminó con este estado. */
void kps_exit(Kernel *k, uint32_t status);
/* Vuelve de un DPC (stub 0x3FE). */
void kps_dpc_return(Kernel *k, struct Cpu *c);
/* Un ISR volvió (stub 0x3FD). */
bool kps_isr_return(Kernel *k, struct Cpu *c); /* true: se sigue con lo interrumpido (un DPC) */
unsigned kps_alive(const Kernel *k);
/* Siguiente plazo (de espera o temporizador); false si no hay. */
bool kps_next_deadline(const Kernel *k, uint64_t *ns);
void kps_update_tick(Kernel *k);

/* kob.c: objetos y handles */
void kob_register(Kernel *k);
uint32_t kob_create(Kernel *k, ObType type, uint32_t body_size);
#define K_FILE_OBJECT 0x70u /* el cuerpo de un objeto archivo */
uint32_t kob_handle(Kernel *k, uint32_t object, ObType type);
uint32_t kob_lookup(Kernel *k, uint32_t handle, ObType *type);
bool kob_close(Kernel *k, uint32_t handle);
unsigned kob_handles_open(const Kernel *k);
const KExport *kernel_export(unsigned ordinal);
/* Dirección del trampolín o del dato; 0 si el ordinal no existe. */
uint32_t kernel_resolve(const Kernel *k, unsigned ordinal);
/* Cuántas exportaciones hay de cada tipo. */
void kernel_counts(unsigned *data, unsigned *impl, unsigned *todo);
/* Dirección de un dato exportado por nombre (0 si no existe). */
uint32_t kernel_data_va(const Kernel *k, const char *name);

/* v0.18.84: el idioma (1 inglés, 2 japonés, 3 alemán, 4 francés, 5 español,
 * 6 italiano, 7 coreano, 8 chino, 9 portugués) y la región (0 la del juego,
 * 1 Norteamérica, 2 Japón, 4 Europa) de la consola: la EEPROM que lee el
 * juego al arrancar (ExQueryNonVolatileSetting). wide: la EEPROM dice
 * pantalla ancha (16:9): los juegos que lo admiten, como Halo 2, dibujan
 * anamórfico. */
void kernel_set_console(unsigned language, unsigned region, bool wide); /* wide: el juego en 16:9 */
/* v0.20.0: de dónde salió la EEPROM (sin datos de la consola), y descifrar una real (256 bytes). */
const char *kernel_eeprom_info(void);
void kernel_tapa_anota(Kernel *k);       /* v0.20.52: con el juego ya cargado: qué no puede salir en una captura */
void kernel_tapa(uint8_t *p, size_t n);  /* y lo borra de p (env_tapa) */
const char *kernel_eeprom_decrypt(uint8_t *e);
/* v0.23.0: la identidad para la red (ksys.c) */
bool kernel_net_identity(Kernel *k, bool live, uint8_t mac[6]);
bool kernel_live_ready(const char *hdd_root);
const char *kernel_live_info(void);
/* v0.20.33: lo que hay en la carpeta de XboxNX, sin arrancar un juego:
 * 1 está y sirve, 0 falta, -1 está pero no sirve. */
typedef struct LiveHay {
    int eeprom, cuenta, claves;
    bool halo2;  /* las claves son (también) las de Halo 2 */
} LiveHay;
LiveHay kernel_live_hay(const char *hdd_root);

/* v0.20.53: las partidas son las mismas con Insignia encendido o apagado.
 * La firma: después de cargar el juego y armar la red. */
void kernel_firma_prepara(Kernel *k);
bool kernel_firma_on(void);
void kernel_firma_leyo(const uint8_t *p, size_t n); /* bytes leídos de una partida */
/* Lo que haya de este juego en el disco de Insignia (live), al de siempre (base).
 * Si la misma partida está en los dos y es distinta, la de Insignia queda en
 * <base>_otras y se pregunta cuál usar. No se borra ninguna. */
typedef struct Partidas {
    int movidas, choques;
    bool preguntar;      /* falta que el jugador elija */
    bool con;            /* la que se usa ahora es la de Insignia */
    int64_t de_ahora, de_otra; /* cuándo se guardó cada una (0: no se sabe) */
} Partidas;
void kernel_partidas_junta(const char *base, const char *live, uint32_t title, Partidas *p);
bool kernel_partidas_otra(const char *base, uint32_t title, Partidas *p); /* ¿hay otra guardada? */
bool kernel_partidas_cambia(const char *base, uint32_t title);
void kernel_partidas_elegida(const char *base, uint32_t title);           /* ya no preguntar */
const char *kernel_live_hint(void); /* si faltan las claves: qué archivos hay (solo nombres) */
const char *kernel_language_name(unsigned language);
const char *kernel_region_name(unsigned region);

#endif
