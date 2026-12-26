/*
 * XboxNX — v0.18.88: la memoria plana (fastmem). Va incluido en vm.c.
 *
 * La RAM del Xbox se ve una segunda vez en una ventana de 4 GB de
 * direcciones (vm->flat): flat + va es la RAM de la página va, así el JIT
 * lee o escribe con una sola instrucción en vez de buscar en la tabla de
 * páginas. El espejo de 0x80000000 es un tramo; la memoria virtual del juego
 * se mapea en tramos de páginas físicas seguidas (vm_alloc_at las pide así).
 * fslow[] dice al JIT qué páginas no puede usar directo: sin RAM, sin
 * mapear en la ventana, o con código traducido (al escribirlas).
 *
 * En la Switch es la técnica de melonDS (y de h2nx): la RAM se vuelve memoria
 * de código (svcMapProcessCodeMemory, con permiso de lectura y escritura) y
 * eso se puede ver otra vez donde uno quiera (svcMapProcessMemory). En la PC
 * (las pruebas, también con qemu), un memfd mapeado dos veces.
 *
 * plat_init: la RAM (que se pueda ver dos veces) y 4 GB de direcciones sin
 * nada; plat_map / plat_unmap: los len bytes de la RAM en pa también en
 * flat + va; plat_fini: deshacer todo. Si algo falla, flat = NULL y el JIT
 * usa la tabla de páginas, como antes.
 */

#define FLAT_SPAN (1ull << 32)

typedef struct VmRun {
    uint32_t va, pa, len;
} VmRun;

#if defined(__SWITCH__)
typedef struct {
    Handle self;
    uint8_t *heap; /* la RAM como la dio memalign (mientras es código, esta dirección no vale) */
    uint8_t *code; /* la RAM como memoria de código (vm->ram) */
    VirtmemReservation *rv;
} Plat;

static void plat_fini(Vm *vm)
{
    Plat *pl = vm->plat;
    if (!pl) {
        free(vm->ram);
        return;
    }
    if (vm->flat) {
        svcUnmapProcessMemory(vm->flat + VM_MIRROR_BASE, pl->self, (u64)pl->code, VM_RAM_SIZE);
        virtmemLock();
        virtmemRemoveReservation(pl->rv);
        virtmemUnlock();
    }
    if (pl->code && R_FAILED(svcUnmapProcessCodeMemory(pl->self, (u64)pl->code, (u64)pl->heap, VM_RAM_SIZE))) {
        pl->heap = NULL; /* sigue prestada: mejor perderla que liberarla */
    }
    free(pl->heap);
    free(pl);
    vm->plat = NULL;
}

static bool plat_init(Vm *vm, bool want_flat)
{
    const size_t two = 2u << 20;
    Plat *pl = calloc(1, sizeof(Plat));
    if (!pl) {
        return false;
    }
    vm->plat = pl;
    pl->heap = memalign(two, VM_RAM_SIZE);
    if (!pl->heap) {
        return false;
    }
    vm->ram = pl->heap;
    if (!want_flat) {
        return true;
    }
    pl->self = envGetOwnProcessHandle();
    if (pl->self == INVALID_HANDLE || !envIsSyscallHinted(0x73) || !envIsSyscallHinted(0x74) ||
        !envIsSyscallHinted(0x75) || !envIsSyscallHinted(0x77) || !envIsSyscallHinted(0x78)) {
        snprintf(vm->flat_why, sizeof(vm->flat_why), "el lanzador no da las llamadas (%d%d%d%d%d)",
                 envIsSyscallHinted(0x73), envIsSyscallHinted(0x74), envIsSyscallHinted(0x75),
                 envIsSyscallHinted(0x77), envIsSyscallHinted(0x78));
        return true;
    }
    /* la RAM como memoria de código, lectura y escritura (solo esa se puede
     * ver dos veces); para el sistema sigue siendo memoria de datos */
    virtmemLock();
    uint8_t *at = virtmemFindCodeMemory(VM_RAM_SIZE + two, 0x1000);
    at = at ? (uint8_t *)(((uintptr_t)at + two - 1) & ~(uintptr_t)(two - 1)) : NULL;
    Result rc = at ? svcMapProcessCodeMemory(pl->self, (u64)at, (u64)pl->heap, VM_RAM_SIZE)
                   : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    virtmemUnlock();
    if (R_FAILED(rc)) {
        snprintf(vm->flat_why, sizeof(vm->flat_why), "la RAM como código: error 0x%X", rc);
        return true;
    }
    rc = svcSetProcessMemoryPermission(pl->self, (u64)at, VM_RAM_SIZE, Perm_Rw);
    if (R_FAILED(rc)) {
        svcUnmapProcessCodeMemory(pl->self, (u64)at, (u64)pl->heap, VM_RAM_SIZE);
        snprintf(vm->flat_why, sizeof(vm->flat_why), "permisos de la RAM: error 0x%X", rc);
        return true;
    }
    pl->code = at;
    vm->ram = at;
    /* 4 GB de direcciones libres, alineadas a 2 MB */
    virtmemLock();
    uint8_t *base = virtmemFindAslr(FLAT_SPAN + two, 0x1000);
    base = base ? (uint8_t *)(((uintptr_t)base + two - 1) & ~(uintptr_t)(two - 1)) : NULL;
    pl->rv = base ? virtmemAddReservation(base, FLAT_SPAN) : NULL;
    virtmemUnlock();
    if (!pl->rv) {
        snprintf(vm->flat_why, sizeof(vm->flat_why), "no hay 4 GB de direcciones libres");
        return true;
    }
    rc = svcMapProcessMemory(base + VM_MIRROR_BASE, pl->self, (u64)at, VM_RAM_SIZE); /* el espejo */
    if (R_FAILED(rc)) {
        virtmemLock();
        virtmemRemoveReservation(pl->rv);
        virtmemUnlock();
        snprintf(vm->flat_why, sizeof(vm->flat_why), "ver la RAM otra vez: error 0x%X", rc);
        return true;
    }
    vm->flat = base;
    return true;
}

static bool plat_map(Vm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    Plat *pl = vm->plat;
    return R_SUCCEEDED(svcMapProcessMemory(vm->flat + va, pl->self, (u64)(pl->code + pa), len));
}

static void plat_unmap(Vm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    Plat *pl = vm->plat;
    svcUnmapProcessMemory(vm->flat + va, pl->self, (u64)(pl->code + pa), len);
}

/* v0.20.40: como jitCreate, pero con las tres direcciones en múltiplos de 2 MB:
 * así el sistema mapea todo en páginas de 2 MB. jitCreate las pone en cualquier
 * parte, de a 4 KB, y el procesador recuerda pocas páginas: el código de un
 * cuadro de Halo 2 está en miles. Con cualquier problema, jitCreate. */
bool vm_jit_crear(Jit *j, size_t size);
bool vm_jit_crear(Jit *j, size_t size)
{
    const size_t two = 2u << 20;
    if (envIsSyscallHinted(0x4B) && envIsSyscallHinted(0x4C) && !(size & (two - 1))) {
        void *src = memalign(two, size);
        Handle h = INVALID_HANDLE;
        if (src && R_SUCCEEDED(svcCreateCodeMemory(&h, src, size))) {
            void *v[2] = {NULL, NULL};
            int k = 0;
            for (; k < 2; k++) { /* 0: la de escribir; 1: la de correr */
                virtmemLock();
                uint8_t *at = virtmemFindCodeMemory(size + two, 0x1000);
                at = at ? (uint8_t *)(((uintptr_t)at + two - 1) & ~(uintptr_t)(two - 1)) : NULL;
                Result rc = at ? svcControlCodeMemory(h, k ? CodeMapOperation_MapSlave : CodeMapOperation_MapOwner, at, size,
                                                      k ? Perm_Rx : Perm_Rw)
                               : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                virtmemUnlock();
                if (R_FAILED(rc)) {
                    break;
                }
                v[k] = at;
            }
            if (k == 2) {
                memset(j, 0, sizeof(*j));
                j->type = JitType_CodeMemory;
                j->size = size;
                j->src_addr = src;
                j->rw_addr = v[0];
                j->rx_addr = v[1];
                j->handle = h;
                return true;
            }
            if (v[0]) {
                svcControlCodeMemory(h, CodeMapOperation_UnmapOwner, v[0], size, 0);
            }
            svcCloseHandle(h);
        }
        free(src);
    }
    return R_SUCCEEDED(jitCreate(j, size));
}
#elif defined(__linux__)
typedef struct {
    int fd;
    bool fail_some; /* VM_FALLA_MAPEO (pruebas): uno de cada tres tramos no se mapea */
} Plat;

static void plat_fini(Vm *vm)
{
    Plat *pl = vm->plat;
    if (!pl) {
        free(vm->ram);
        return;
    }
    if (vm->flat) {
        munmap(vm->flat, FLAT_SPAN);
    }
    if (vm->ram) {
        munmap(vm->ram, VM_RAM_SIZE);
    }
    close(pl->fd);
    free(pl);
    vm->plat = NULL;
}

static bool plat_init(Vm *vm, bool want_flat)
{
    if (!want_flat) {
        vm->ram = alloc_aligned(VM_PAGE, VM_RAM_SIZE);
        return vm->ram != NULL;
    }
    int fd = memfd_create("xboxnx-ram", 0);
    if (fd < 0 || ftruncate(fd, VM_RAM_SIZE) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        snprintf(vm->flat_why, sizeof(vm->flat_why), "sin memfd");
        vm->ram = alloc_aligned(VM_PAGE, VM_RAM_SIZE);
        return vm->ram != NULL;
    }
    Plat *pl = calloc(1, sizeof(Plat));
    if (!pl) {
        close(fd);
        return false;
    }
    pl->fd = fd;
    pl->fail_some = getenv("VM_FALLA_MAPEO") != NULL;
    vm->plat = pl;
    void *r = mmap(NULL, VM_RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (r == MAP_FAILED) {
        return false;
    }
    vm->ram = r;
    void *f = mmap(NULL, FLAT_SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (f == MAP_FAILED) {
        snprintf(vm->flat_why, sizeof(vm->flat_why), "no hay 4 GB de direcciones libres");
        return true;
    }
    if (mmap((uint8_t *)f + VM_MIRROR_BASE, VM_RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) ==
        MAP_FAILED) {
        munmap(f, FLAT_SPAN);
        snprintf(vm->flat_why, sizeof(vm->flat_why), "ver la RAM otra vez");
        return true;
    }
    vm->flat = f;
    return true;
}

static bool plat_map(Vm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    Plat *pl = vm->plat;
    if (pl->fail_some && (va >> 12) % 3 == 1) {
        return false;
    }
    return mmap(vm->flat + va, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, pl->fd, (off_t)pa) != MAP_FAILED;
}

static void plat_unmap(Vm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    (void)pa;
    mmap(vm->flat + va, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
}

#else
static void plat_fini(Vm *vm) { free(vm->ram); }
static bool plat_init(Vm *vm, bool want_flat)
{
    (void)want_flat;
    snprintf(vm->flat_why, sizeof(vm->flat_why), "este sistema no la tiene");
    vm->ram = alloc_aligned(VM_PAGE, VM_RAM_SIZE);
    return vm->ram != NULL;
}
static bool plat_map(Vm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    (void)vm, (void)va, (void)pa, (void)len;
    return false;
}
static void plat_unmap(Vm *vm, uint32_t va, uint32_t pa, uint32_t len) { (void)vm, (void)va, (void)pa, (void)len; }
#endif

/* ---- qué páginas puede usar el JIT directo ---- */

/* v0.22.14: con los bits de dos páginas (esta y la que sigue) al día. */
static void fs_set(Vm *vm, uint32_t v, uint32_t own)
{
    uint8_t *fs = vm->fslow;
    uint32_t next = v + 1 < VPAGES ? fs[v + 1] & 3u : 3u;
    fs[v] = (uint8_t)(own | (own | next) << 2);
    if (v) {
        fs[v - 1] = (uint8_t)((fs[v - 1] & 3u) | ((fs[v - 1] & 3u) | own) << 2);
    }
}

static void fs_page(Vm *vm, uint32_t v)
{
    uint32_t e = vm->pt[v];
    fs_set(vm, v, !e || !vm->inflat[v] ? VM_FS_RD | VM_FS_WR : vm->code[e - 1] ? VM_FS_WR : 0);
}

void vm_flat_code_changed(Vm *vm, uint32_t p)
{
    fs_page(vm, (VM_MIRROR_BASE / VM_PAGE) + p);
    fs_page(vm, (VM_WC_BASE / VM_PAGE) + p);
    if (vm->rev[p]) {
        fs_page(vm, vm->rev[p] - 1);
    }
}

static bool add_run(Vm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    if (vm->nruns == vm->cap_runs) {
        unsigned nc = vm->cap_runs ? vm->cap_runs * 2 : 256;
        VmRun *r = realloc(vm->runs, nc * sizeof(VmRun));
        if (!r) {
            return false;
        }
        vm->runs = r;
        vm->cap_runs = nc;
    }
    vm->runs[vm->nruns++] = (VmRun){va, pa, len};
    return true;
}

/* Mapea en la ventana las páginas de [v0, v1) con RAM que aún no están, en
 * tramos de páginas físicas seguidas. */
static void flat_map_range(Vm *vm, uint32_t v0, uint32_t v1)
{
    uint32_t v = v0;
    while (v < v1) {
        if (!vm->pt[v] || vm->inflat[v]) {
            v++;
            continue;
        }
        uint32_t s = v, p0 = vm->pt[v] - 1;
        while (v < v1 && vm->pt[v] && !vm->inflat[v] && vm->pt[v] - 1 == p0 + (v - s)) {
            v++;
        }
        uint32_t len = (v - s) * VM_PAGE;
        if (!plat_map(vm, s * VM_PAGE, p0 * VM_PAGE, len)) {
            vm->flat_fails++; /* quedan por la tabla de páginas (fslow) */
            continue;
        }
        if (!add_run(vm, s * VM_PAGE, p0 * VM_PAGE, len)) {
            plat_unmap(vm, s * VM_PAGE, p0 * VM_PAGE, len);
            vm->flat_fails++;
            continue;
        }
        for (uint32_t k = s; k < v; k++) {
            vm->inflat[k] = 1;
            fs_page(vm, k);
        }
    }
}

/* Saca de la ventana los tramos que tocan [v0, v1) (antes de cambiar pt);
 * devuelve en *lo / *hi todo lo que sacó, para volver a mapear lo que siga
 * teniendo RAM. */
static void flat_unmap_range(Vm *vm, uint32_t v0, uint32_t v1, uint32_t *lo, uint32_t *hi)
{
    *lo = v0;
    *hi = v1;
    for (unsigned i = 0; i < vm->nruns;) {
        VmRun r = vm->runs[i];
        uint32_t rs = r.va / VM_PAGE, re = rs + r.len / VM_PAGE;
        if (re <= v0 || rs >= v1) {
            i++;
            continue;
        }
        plat_unmap(vm, r.va, r.pa, r.len);
        for (uint32_t k = rs; k < re; k++) {
            vm->inflat[k] = 0;
            fs_set(vm, k, VM_FS_RD | VM_FS_WR);
        }
        if (rs < *lo) {
            *lo = rs;
        }
        if (re > *hi) {
            *hi = re;
        }
        vm->runs[i] = vm->runs[--vm->nruns];
    }
}
