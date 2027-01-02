/*-----------------------------------------------------------------------*/
/* Low level disk I/O module skeleton for FatFs     (C)ChaN, 2025        */
/*-----------------------------------------------------------------------*/
/* If a working storage control module is available, it should be        */
/* attached to the FatFs via a glue function rather than modifying it.   */
/* This is an example of glue functions to attach various exsisting      */
/* storage control modules to the FatFs module with a defined API.       */
/*-----------------------------------------------------------------------*/

#include "ff.h"			/* Basic definitions of FatFs */
#include "diskio.h"		/* Declarations FatFs MAI */

#include "../usbhsfs_scsi.h"

/* Reference for needed FATFS impl functions: http://irtos.sourceforge.net/FAT32_ChaN/doc/en/appnote.html#port */

/*-----------------------------------------------------------------------*/
/* XboxNX: sectores sueltos de 32 KB en 32 KB                             */
/*-----------------------------------------------------------------------*/
/* FatFs lee la FAT y las carpetas de sector en sector, y por USB un sector
 * tarda casi lo mismo que 32 KB: recorrer la cadena de una ISO de 4 GB eran
 * 1024 órdenes. Las memorias se montan solo para leer, así que lo guardado no
 * se queda viejo; al montar (o si se escribiera) se olvida. */
#define GUARDA_BYTES    0x8000
#define GUARDA_N        4

static struct {
    void *pdrv;
    LBA_t base;
    UINT n;
    unsigned uso;
    BYTE *buf;
} g_guarda[GUARDA_N];
static unsigned g_guardaUso = 0;
static Mutex g_guardaMutex = 0;

static void guardado_olvida(void *pdrv)
{
    mutexLock(&g_guardaMutex);
    for(int i = 0; i < GUARDA_N; i++)
    {
        if (g_guarda[i].pdrv == pdrv) g_guarda[i].pdrv = NULL;
    }
    mutexUnlock(&g_guardaMutex);
}

static bool guardado_lee(UsbHsFsDriveLogicalUnitContext *lun_ctx, BYTE *buff, LBA_t sector)
{
    const UINT tam = lun_ctx->block_length, caben = (tam ? GUARDA_BYTES / tam : 0);
    bool ok = false;
    int v = 0;

    if (caben < 2) return false;

    mutexLock(&g_guardaMutex);

    for(int i = 0; i < GUARDA_N && !ok; i++)
    {
        if (g_guarda[i].pdrv == (void*)lun_ctx && sector >= g_guarda[i].base && sector - g_guarda[i].base < g_guarda[i].n)
        {
            v = i;
            ok = true;
        } else
        if (!g_guarda[i].pdrv || (g_guarda[v].pdrv && g_guarda[i].uso < g_guarda[v].uso))
        {
            v = i;
        }
    }

    if (!ok)
    {
        LBA_t base = sector - sector % caben;
        UINT n = caben;

        if (base + n > lun_ctx->block_count) n = (UINT)(lun_ctx->block_count - base);

        g_guarda[v].pdrv = NULL;
        if (!g_guarda[v].buf) g_guarda[v].buf = malloc(GUARDA_BYTES);

        if (g_guarda[v].buf && base + n > sector && usbHsFsScsiReadLogicalUnitBlocks(lun_ctx, g_guarda[v].buf, base, n))
        {
            g_guarda[v].pdrv = lun_ctx;
            g_guarda[v].base = base;
            g_guarda[v].n = n;
            ok = true;
        }
    }

    if (ok)
    {
        g_guarda[v].uso = ++g_guardaUso;
        memcpy(buff, g_guarda[v].buf + (size_t)(sector - g_guarda[v].base) * tam, tam);
    }

    mutexUnlock(&g_guardaMutex);

    return ok;
}

/*-----------------------------------------------------------------------*/
/* Get Drive Status                                                      */
/*-----------------------------------------------------------------------*/

DSTATUS ff_disk_status (
	void* pdrv	/* Physical drive object */
)
{
    NX_IGNORE_ARG(pdrv);

    /* We take care of this. */
    return RES_OK;
}



/*-----------------------------------------------------------------------*/
/* Inidialize a Drive                                                    */
/*-----------------------------------------------------------------------*/

DSTATUS ff_disk_initialize (
	void* pdrv	/* Physical drive object */
)
{
    /* XboxNX: se monta otra vez: lo guardado de antes ya no vale. */
    guardado_olvida(pdrv);

    /* We take care of this. */
    return RES_OK;
}

/*-----------------------------------------------------------------------*/
/* Read Sector(s)                                                        */
/*-----------------------------------------------------------------------*/

DRESULT ff_disk_read (
	void* pdrv,		/* Physical drive object */
	BYTE *buff,		/* Data buffer to store read data */
	LBA_t sector,	/* Start sector in LBA */
	UINT count		/* Number of sectors to read */
)
{
    /* Read logical blocks using LUN context. */
    UsbHsFsDriveLogicalUnitContext *lun_ctx = (UsbHsFsDriveLogicalUnitContext*)pdrv;
    if (lun_ctx && count == 1 && guardado_lee(lun_ctx, buff, sector)) return RES_OK;
    return ((lun_ctx && usbHsFsScsiReadLogicalUnitBlocks(lun_ctx, buff, sector, count)) ? RES_OK : RES_PARERR);
}


/*-----------------------------------------------------------------------*/
/* Write Sector(s)                                                       */
/*-----------------------------------------------------------------------*/

DRESULT ff_disk_write (
	void* pdrv,			/* Physical drive object */
	const BYTE *buff,	/* Data to be written */
	LBA_t sector,		/* Start sector in LBA */
	UINT count			/* Number of sectors to write */
)
{
    /* Write logical blocks using LUN context. */
    UsbHsFsDriveLogicalUnitContext *lun_ctx = (UsbHsFsDriveLogicalUnitContext*)pdrv;
    guardado_olvida(pdrv);
    return ((lun_ctx && usbHsFsScsiWriteLogicalUnitBlocks(lun_ctx, buff, sector, count)) ? RES_OK : RES_PARERR);
}


/*-----------------------------------------------------------------------*/
/* Miscellaneous Functions                                               */
/*-----------------------------------------------------------------------*/

DRESULT ff_disk_ioctl (
	void* pdrv,		/* Physical drive object */
	BYTE cmd,		/* Control code */
	void *buff		/* Buffer to send/receive control data */
)
{
    UsbHsFsDriveLogicalUnitContext *lun_ctx = (UsbHsFsDriveLogicalUnitContext*)pdrv;
    DRESULT ret = RES_PARERR;

    if (lun_ctx)
    {
        /* Process control code. */
        switch(cmd)
        {
            case CTRL_SYNC:
                ret = RES_OK;
                break;
            case GET_SECTOR_COUNT:
                *((LBA_t*)buff) = lun_ctx->block_count;
                ret = RES_OK;
                break;
            case GET_SECTOR_SIZE:
                *((WORD*)buff) = lun_ctx->block_length;
                ret = RES_OK;
                break;
            default:
                break;
        }
    }

    return ret;
}

#if !FF_FS_NORTC /* Get current time */
DWORD get_fattime(void)
{
    time_t cur_time = time(NULL);

    struct tm timeinfo = {0};
    localtime_r(&cur_time, &timeinfo);

    return FAT_TIMESTAMP(timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday, timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
}
#endif
