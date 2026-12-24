/* Solo en las pruebas de PC (kio.c con XBOXNX_NO_GL): los archivos con las
 * reglas de la SD de la Switch. Un archivo abierto para escribir no se puede
 * abrir otra vez, ni consultar con stat(); y uno abierto no se puede
 * renombrar ni borrar (tampoco la carpeta que lo tiene). En la PC todo eso
 * se puede, y los fallos solo salían en la consola. */
static struct { FILE *f; char *p; bool w; } sfs_t[256];

static int sfs_busy(const char *p, bool only_w, bool under)
{
    size_t n = strlen(p);
    int r = 0;
    for (int i = 0; i < 256; i++) {
        const char *q = __atomic_load_n(&sfs_t[i].f, __ATOMIC_ACQUIRE) ? sfs_t[i].p : NULL;
        r += q && (!only_w || sfs_t[i].w) && (!strcasecmp(q, p) || (under && !strncasecmp(q, p, n) && q[n] == '/'));
    }
    return r;
}

static FILE *sfs_fopen(const char *p, const char *m)
{
    bool w = strpbrk(m, "wa+") != NULL;
    if (sfs_busy(p, !w, false)) {
        errno = EBUSY;
        return NULL;
    }
    FILE *f = fopen(p, m);
    for (int i = 0; f && i < 256; i++) {
        if (!sfs_t[i].f) {
            sfs_t[i].p = strdup(p);
            sfs_t[i].w = w;
            __atomic_store_n(&sfs_t[i].f, f, __ATOMIC_RELEASE);
            break;
        }
    }
    return f;
}

static int sfs_fclose(FILE *f)
{
    for (int i = 0; i < 256; i++) {
        if (sfs_t[i].f == f) {
            __atomic_store_n(&sfs_t[i].f, NULL, __ATOMIC_RELEASE);
            free(sfs_t[i].p);
            sfs_t[i].p = NULL;
        }
    }
    return fclose(f);
}

static int sfs_rename(const char *a, const char *b)
{
    struct stat st;
    return sfs_busy(a, false, true) || sfs_busy(b, false, true) || stat(b, &st) == 0 ? -1 : rename(a, b);
}
static int sfs_remove(const char *p) { return sfs_busy(p, false, true) ? -1 : remove(p); }
static int sfs_stat(const char *p, struct stat *st) { return sfs_busy(p, true, false) ? -1 : stat(p, st); }

#define fopen sfs_fopen
#define fclose sfs_fclose
#define rename sfs_rename
#define remove sfs_remove
#define stat(p, s) sfs_stat(p, s)
