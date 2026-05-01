/*-----------------------------------------------------------------------*/
/* Low level disk I/O glue for 3DS ARM9 + FatFs                          */
/*-----------------------------------------------------------------------*/

#include "ff.h"
#include "diskio.h"
#include "fatfs_3ds_sdmmc.h"

#define DEV_MMC 0u

DSTATUS disk_status(BYTE pdrv)
{
    uint8_t present = 0u;
    uint8_t initialized = 0u;
    uint8_t write_protected = 0u;
    DSTATUS stat = 0u;

    if (pdrv != DEV_MMC)
        return STA_NOINIT;

    (void)fatfs_3ds_sdmmc_get_status(&present, &initialized, &write_protected);

    if (!present)
        stat |= STA_NODISK;
    if (!initialized)
        stat |= STA_NOINIT;
    if (write_protected)
        stat |= STA_PROTECT;

    return stat;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    if (pdrv != DEV_MMC)
        return STA_NOINIT;

    if (fatfs_3ds_sdmmc_init() != 0)
        return STA_NOINIT;

    return disk_status(pdrv);
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv != DEV_MMC || buff == 0 || count == 0u)
        return RES_PARERR;

    if (fatfs_3ds_sdmmc_read_sectors(buff, (uint32_t)sector, (uint32_t)count) != 0)
        return RES_ERROR;

    return RES_OK;
}

#if FF_FS_READONLY == 0
DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv != DEV_MMC || buff == 0 || count == 0u)
        return RES_PARERR;

    if (fatfs_3ds_sdmmc_write_sectors(buff, (uint32_t)sector, (uint32_t)count) != 0)
        return RES_ERROR;

    return RES_OK;
}
#endif

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    uint32_t sector_count;
    uint16_t sector_size;
    uint32_t erase_block_size;

    if (pdrv != DEV_MMC)
        return RES_PARERR;

    switch (cmd) {
    case CTRL_SYNC:
        return (fatfs_3ds_sdmmc_sync() == 0) ? RES_OK : RES_ERROR;

    case GET_SECTOR_COUNT:
        if (buff == 0)
            return RES_PARERR;
        if (fatfs_3ds_sdmmc_get_sector_count(&sector_count) != 0)
            return RES_ERROR;
        *(LBA_t*)buff = (LBA_t)sector_count;
        return RES_OK;

    case GET_SECTOR_SIZE:
        if (buff == 0)
            return RES_PARERR;
        if (fatfs_3ds_sdmmc_get_sector_size(&sector_size) != 0)
            return RES_ERROR;
        *(WORD*)buff = sector_size;
        return RES_OK;

    case GET_BLOCK_SIZE:
        if (buff == 0)
            return RES_PARERR;
        if (fatfs_3ds_sdmmc_get_erase_block_size(&erase_block_size) != 0)
            return RES_ERROR;
        *(DWORD*)buff = (DWORD)erase_block_size;
        return RES_OK;

    default:
        return RES_PARERR;
    }
}
