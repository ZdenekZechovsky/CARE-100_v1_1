/*
 * ftp_virtual_fs.h
 * Emulovaný souborový systém s podporou adresářů pro FTP server
 */

#ifndef FTP_VIRTUAL_FS_H_
#define FTP_VIRTUAL_FS_H_

#include <stdint.h>
#include <stddef.h>
#include "integer.h"

#ifdef __cplusplus
extern "C" {
#endif

// Emulované příznaky pro otevírání souborů (odpovídají FatFS)
#define FA_READ               0x01
#define FA_WRITE              0x02
#define FA_OPEN_EXISTING      0x00
#define FA_CREATE_NEW         0x04
#define FA_CREATE_ALWAYS      0x08
#define FA_OPEN_ALWAYS        0x10
#define FA_WRITE_BIT          0x20

// Náhrady FRESULT kódů z FatFS
typedef enum {
    FR_OK = 0,
    FR_DISK_ERR,
    FR_INT_ERR,
    FR_NOT_READY,
    FR_NO_FILE,
    FR_NO_PATH,
    FR_INVALID_NAME,
    FR_DENIED,
    FR_EXIST,
    FR_INVALID_OBJECT,
    FR_WRITE_PROTECTED,
    FR_INVALID_DRIVE,
    FR_NOT_ENABLED,
    FR_NO_FS,
    FR_MKFS_ABORTED,
    FR_TIMEOUT,
    FR_LOCKED,
    FR_NOT_ENOUGH_CORE,
    FR_TOO_MANY_OPEN_FILES,
    FR_INVALID_PARAMETER
} FRESULT;

// Atributy souborů
#define AM_RDO   0x01
#define AM_HID   0x02
#define AM_SYS   0x04
#define AM_DIR   0x10
#define AM_ARCH  0x20

#ifndef _MAX_LFN
#define _MAX_LFN 255
#endif

typedef struct {
    uint32_t fsize;
    uint16_t fdate;
    uint16_t ftime;
    uint8_t  fattrib;
    char     fname[_MAX_LFN + 1];
} FILINFO;

typedef struct {
    int dir_index;   // Index aktuálně procházeného adresáře (-1 = kořen)
    int item_index;  // Index položky v rámci adresáře
} DIR;

typedef struct {
    uint32_t fsize;
    uint32_t file_index; // Index souboru v globální tabulce souborů
    uint32_t fp;         // Aktuální pozice čtení (file pointer)
} FIL;

typedef struct {
    uint32_t csize;
    uint32_t n_fatent;
} FATFS;

// Veřejné API virtuálního souborového systému
FRESULT FTP_VFS_Stat(const char *path, FILINFO *fno);
FRESULT FTP_VFS_Opendir(DIR *dp, const char *path);
FRESULT FTP_VFS_Closedir(DIR *dp);
FRESULT FTP_VFS_Readdir(DIR *dp, FILINFO *fno);
FRESULT FTP_VFS_Open(FIL *fp, const char *path, uint8_t mode);
FRESULT FTP_VFS_Close(FIL *fp);
FRESULT FTP_VFS_Read(FIL *fp, void *buff, UINT btr, UINT *br);
uint32_t FTP_VFS_Size(FIL *fp);

// Mapování maker pro ftp_config.h
#define FTP_CUSTOM_FATFS

#define FTP_F_STAT(path, fno)               FTP_VFS_Stat(path, fno)
#define FTP_F_OPENDIR(dp, path)             FTP_VFS_Opendir(dp, path)
#define FTP_F_CLOSEDIR(dp)                  FTP_VFS_Closedir(dp)
#define FTP_F_READDIR(dp, fno)              FTP_VFS_Readdir(dp, fno)
#define FTP_F_UNLINK(path)                  (FR_DENIED)
#define FTP_F_OPEN(fp, path, mode)          FTP_VFS_Open(fp, path, mode)
#define FTP_F_SIZE(fp)                      FTP_VFS_Size(fp)
#define FTP_F_CLOSE(fp)                     FTP_VFS_Close(fp)
#define FTP_F_WRITE(fp, buff, btw, bw)      (FR_DENIED)
#define FTP_F_READ(fp, buff, btr, br)       FTP_VFS_Read(fp, buff, btr, br)
#define FTP_F_MKDIR(path)                   (FR_DENIED)
#define FTP_F_RENAME(path_old, path_new)    (FR_DENIED)
#define FTP_F_UTIME(path, fno)              (FR_DENIED)
#define FTP_F_GETFREE(path, nclst, fatfs)   ({ \
    /* ... původní tělo makra, které plní *(nclst) a *(fatfs) ... */ \
    FR_OK; \
})

int init_file_system(void);

#ifndef UINT
typedef unsigned int UINT;
#endif

#ifdef __cplusplus
}
#endif

#endif /* FTP_VIRTUAL_FS_H_ */
