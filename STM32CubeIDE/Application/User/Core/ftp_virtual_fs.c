/*
 * ftp_virtual_fs.c
 * Emulovaný souborový systém s podporou víceúrovňových adresářů a souborů
 */

#include "ftp_virtual_fs.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define VFS_DIR_ROOT      (-1)
#define VFS_DIR_NOT_FOUND (-2)
#define VFS_MAX_FILES     (4 * 100)

// Definice struktury pro virtuální adresář ve stromové hierarchii
typedef struct {
    const char *name;       // Název samotné složky (např. "Calibration")
    const char *full_path;  // Celá cesta bez úvodního lomítka (např. "nf0/Amos/Calibration")
    int parent_index;       // Index nadřazeného adresáře (-1 = kořenový adresář "/")
} vfs_dir_t;

// Definice struktury pro virtuální soubor
typedef struct {
    char name[48];
    int dir_index;          // Index v poli vfs_dirs (-1 = kořenový adresář)
    uint32_t size;          // Velikost souboru v bajtech
    uint16_t ftime;
    uint16_t fdate;
} vfs_file_t;

// Indexy všech adresářů ve stromu
enum {
    DIR_NF0 = 0,
    DIR_NF0_AMOS,
    DIR_NF0_AMOS_CALIBRATION,
    DIR_NF0_AMOS_FLIGHTDATA,
    DIR_NF0_AUDIO,
    DIR_NF0_VIDEO,
    DIR_NF0_CARE,
    DIR_NF0_CARE_BITE,
    DIR_NF0_CARE_DEBUG,

    DIR_NF1,
    DIR_NF1_AMOS,
    DIR_NF1_AMOS_CALIBRATION,
    DIR_NF1_AMOS_FLIGHTDATA,
    DIR_NF1_AUDIO,
    DIR_NF1_VIDEO,
    DIR_NF1_CARE,
    DIR_NF1_CARE_BITE,
    DIR_NF1_CARE_DEBUG,

    VFS_NUM_DIRS
};

// 1. Definice stromové struktury virtuálních adresářů
static const vfs_dir_t vfs_dirs[VFS_NUM_DIRS] = {
    // Hlavní oddíl nf0
    [DIR_NF0]                  = { "nf0",         "nf0",                  VFS_DIR_ROOT },
    [DIR_NF0_AMOS]             = { "Amos",        "nf0/Amos",             DIR_NF0 },
    [DIR_NF0_AMOS_CALIBRATION] = { "Calibration", "nf0/Amos/Calibration", DIR_NF0_AMOS },
    [DIR_NF0_AMOS_FLIGHTDATA]  = { "FlightData",  "nf0/Amos/FlightData",  DIR_NF0_AMOS },
    [DIR_NF0_AUDIO]            = { "Audio",       "nf0/Audio",            DIR_NF0 },
    [DIR_NF0_VIDEO]            = { "Video",       "nf0/Video",            DIR_NF0 },
    [DIR_NF0_CARE]             = { "Care",        "nf0/Care",             DIR_NF0 },
    [DIR_NF0_CARE_BITE]        = { "Bite",        "nf0/Care/Bite",        DIR_NF0_CARE },
    [DIR_NF0_CARE_DEBUG]       = { "Debug",       "nf0/Care/Debug",       DIR_NF0_CARE },

    // Záložní oddíl nf1
    [DIR_NF1]                  = { "nf1",         "nf1",                  VFS_DIR_ROOT },
    [DIR_NF1_AMOS]             = { "Amos",        "nf1/Amos",             DIR_NF1 },
    [DIR_NF1_AMOS_CALIBRATION] = { "Calibration", "nf1/Amos/Calibration", DIR_NF1_AMOS },
    [DIR_NF1_AMOS_FLIGHTDATA]  = { "FlightData",  "nf1/Amos/FlightData",  DIR_NF1_AMOS },
    [DIR_NF1_AUDIO]            = { "Audio",       "nf1/Audio",            DIR_NF1 },
    [DIR_NF1_VIDEO]            = { "Video",       "nf1/Video",            DIR_NF1 },
    [DIR_NF1_CARE]             = { "Care",        "nf1/Care",             DIR_NF1 },
    [DIR_NF1_CARE_BITE]        = { "Bite",        "nf1/Care/Bite",        DIR_NF1_CARE },
    [DIR_NF1_CARE_DEBUG]       = { "Debug",       "nf1/Care/Debug",       DIR_NF1_CARE }
};

// 2. Seznam virtuálních souborů
__attribute__((section(".RAM_D1"), aligned(32))) static vfs_file_t vfs_files[VFS_MAX_FILES];
static uint32_t vfs_file_count = 0;

// Pomocná funkce pro přidání jednoho virtuálního souboru
static int add_virtual_file(int dir_index, const char *name, uint32_t size, uint16_t fdate, uint16_t ftime) {
    if (vfs_file_count >= VFS_MAX_FILES || !name) {
        return -1;
    }

    vfs_file_t *f = &vfs_files[vfs_file_count++];
    f->dir_index = dir_index;
    strncpy(f->name, name, sizeof(f->name) - 1);
    f->name[sizeof(f->name) - 1] = '\0';
    f->size = size;
    f->fdate = fdate;
    f->ftime = ftime;
    return 0;
}

// Naplní soubory pro jeden oddíl (nf0 nebo nf1) dle zadaného vzoru
static void populate_partition_files(int dir_calib, int dir_flight, int dir_audio, int dir_video,
                                     uint16_t fdate, uint16_t ftime) {
	char name_str[32];
	unsigned short flight_num = 2606;


    // Amos/Calibration (3 soubory)
    add_virtual_file(dir_calib, "CARE.ini",   (uint32_t)rand(), fdate, ftime);
    add_virtual_file(dir_calib, "Defpar.txx", (uint32_t)rand(), fdate, ftime);
    add_virtual_file(dir_calib, "Calib.cxx",  (uint32_t)rand(), fdate, ftime);

    // Amos/FlightData
    for(int i = 0; i < 30; i++)
    {
    	sprintf(name_str,"%04d_%s_%c_%03d_%03d_%03d", flight_num,"fd1",'L', i, 0, 0);
    	add_virtual_file(dir_flight, name_str, (uint32_t)rand() & 0xffffff, fdate, ftime);
    }

    // Audio
    for(int i = 0; i < 30; i++)
    {
    	sprintf(name_str,"%04d_%s_%c_%03d_%03d_%03d", flight_num,"ad1",'L', i, 0, 0);
    	add_virtual_file(dir_audio, name_str, (uint32_t)rand() & 0xffffff, fdate, ftime);
    }

    // Video
    for(int i = 0; i < 30; i++)
    {
    	sprintf(name_str,"%04d_%s_%c_%03d_%03d_%03d", flight_num,"vd1",'L', i, 0, 0);
    	add_virtual_file(dir_video, name_str, (uint32_t)rand() & 0xffffff, fdate, ftime);
    }
    // Care/Bite a Care/Debug zůstávají prázdné
}

int init_file_system(void) {
    vfs_file_count = 0;

    uint16_t default_date = ((2026 - 1980) << 9) | (11 << 5) | 15;
    uint16_t default_time = (5 << 11) | (2 << 5);

    // Inicializace souborů v hlavním oddílu nf0
    populate_partition_files(
        DIR_NF0_AMOS_CALIBRATION,
        DIR_NF0_AMOS_FLIGHTDATA,
        DIR_NF0_AUDIO,
        DIR_NF0_VIDEO,
        default_date,
        default_time
    );

    // Inicializace souborů v záložním oddílu nf1
    populate_partition_files(
        DIR_NF1_AMOS_CALIBRATION,
        DIR_NF1_AMOS_FLIGHTDATA,
        DIR_NF1_AUDIO,
        DIR_NF1_VIDEO,
        default_date,
        default_time
    );

    return 0;
}

// Normalizuje cestu: odstraní úvodní i koncová lomítka (např. "/nf0/Amos/" -> "nf0/Amos")
static void normalize_path(const char *path, char *out, size_t out_max) {
    if (!out || out_max == 0) return;
    out[0] = '\0';
    if (!path) return;

    while (*path == '/') {
        path++;
    }

    strncpy(out, path, out_max - 1);
    out[out_max - 1] = '\0';

    size_t len = strlen(out);
    while (len > 0 && out[len - 1] == '/') {
        out[--len] = '\0';
    }
}

// Rozdělí cestu na nadřazenou složku a název položky (např. "/nf0/Amos/CARE.ini" -> "nf0/Amos" a "CARE.ini")
static void split_parent_and_name(const char *path, char *dir_part, size_t dir_max, char *name_part, size_t name_max) {
    char norm[128];
    normalize_path(path, norm, sizeof(norm));

    dir_part[0] = '\0';
    name_part[0] = '\0';

    const char *last_slash = strrchr(norm, '/');
    if (last_slash) {
        size_t d_len = (size_t)(last_slash - norm);
        if (d_len >= dir_max) d_len = dir_max - 1;
        memcpy(dir_part, norm, d_len);
        dir_part[d_len] = '\0';

        strncpy(name_part, last_slash + 1, name_max - 1);
        name_part[name_max - 1] = '\0';
    } else {
        strncpy(name_part, norm, name_max - 1);
        name_part[name_max - 1] = '\0';
    }
}

// Vyhledá index adresáře podle normalizované cesty (-1 = root, -2 = nenalezen)
static int find_dir_index(const char *norm_dir_path) {
    if (!norm_dir_path || norm_dir_path[0] == '\0') {
        return VFS_DIR_ROOT;
    }
    for (int i = 0; i < VFS_NUM_DIRS; i++) {
        if (strcmp(vfs_dirs[i].full_path, norm_dir_path) == 0) {
            return i;
        }
    }
    return VFS_DIR_NOT_FOUND;
}

// Vyhledá index souboru podle indexu adresáře a názvu souboru
static int find_file_index(int dir_idx, const char *filename) {
    if (!filename || filename[0] == '\0' || dir_idx == VFS_DIR_NOT_FOUND) {
        return -1;
    }
    for (uint32_t i = 0; i < vfs_file_count; i++) {
        if (vfs_files[i].dir_index == dir_idx && strcmp(vfs_files[i].name, filename) == 0) {
            return (int)i;
        }
    }
    return -1;
}

FRESULT FTP_VFS_Stat(const char *path, FILINFO *fno) {
    if (!path || !fno) return FR_INVALID_PARAMETER;

    char norm_path[128];
    normalize_path(path, norm_path, sizeof(norm_path));

    // 1. Kořenový adresář ("/" nebo "")
    if (norm_path[0] == '\0') {
        fno->fattrib = AM_DIR | AM_RDO;
        fno->fsize = 0;
        fno->fname[0] = '\0';
        fno->fdate = ((2026 - 1980) << 9) | (10 << 5) | 27;
        fno->ftime = (12 << 11) | (0 << 5);
        return FR_OK;
    }

    // 2. Kontrola, zda cesta odpovídá některému adresáři ve stromu
    int d_idx = find_dir_index(norm_path);
    if (d_idx >= 0) {
        fno->fattrib = AM_DIR | AM_RDO;
        fno->fsize = 0;
        strncpy(fno->fname, vfs_dirs[d_idx].name, _MAX_LFN);
        fno->fname[_MAX_LFN] = '\0';
        fno->fdate = ((2026 - 1980) << 9) | (10 << 5) | 27;
        fno->ftime = (12 << 11) | (0 << 5);
        return FR_OK;
    }

    // 3. Rozdělení na adresářovou část a název souboru
    char dir_path[128];
    char fname[64];
    split_parent_and_name(norm_path, dir_path, sizeof(dir_path), fname, sizeof(fname));

    int parent_idx = find_dir_index(dir_path);
    int f_idx = find_file_index(parent_idx, fname);
    if (f_idx >= 0) {
        fno->fattrib = AM_RDO;
        fno->fsize = vfs_files[f_idx].size;
        strncpy(fno->fname, vfs_files[f_idx].name, _MAX_LFN);
        fno->fname[_MAX_LFN] = '\0';
        fno->fdate = vfs_files[f_idx].fdate;
        fno->ftime = vfs_files[f_idx].ftime;
        return FR_OK;
    }

    return FR_NO_FILE;
}

FRESULT FTP_VFS_Opendir(DIR *dp, const char *path) {
    if (!dp || !path) return FR_INVALID_PARAMETER;

    dp->item_index = 0;

    char norm_path[128];
    normalize_path(path, norm_path, sizeof(norm_path));

    if (norm_path[0] == '\0') {
        dp->dir_index = VFS_DIR_ROOT;
        return FR_OK;
    }

    int d_idx = find_dir_index(norm_path);
    if (d_idx < 0) {
        return FR_NO_PATH;
    }

    dp->dir_index = d_idx;
    return FR_OK;
}

FRESULT FTP_VFS_Closedir(DIR *dp) {
    (void)dp;
    return FR_OK;
}

FRESULT FTP_VFS_Readdir(DIR *dp, FILINFO *fno) {
    if (!dp || !fno) return FR_INVALID_PARAMETER;

    // 1. Nejprve vypíšeme všechny přímé podadresáře aktuálního adresáře
    int child_dir_count = 0;
    for (int i = 0; i < VFS_NUM_DIRS; i++) {
        if (vfs_dirs[i].parent_index == dp->dir_index) {
            if (child_dir_count == dp->item_index) {
                strncpy(fno->fname, vfs_dirs[i].name, _MAX_LFN);
                fno->fname[_MAX_LFN] = '\0';
                fno->fsize = 0;
                fno->fattrib = AM_DIR | AM_RDO;
                fno->fdate = ((2026 - 1980) << 9) | (10 << 5) | 27;
                fno->ftime = (12 << 11) | (0 << 5);
                dp->item_index++;
                return FR_OK;
            }
            child_dir_count++;
        }
    }

    // 2. Poté vypíšeme všechny soubory patřící přímo do aktuálního adresáře
    int file_offset = dp->item_index - child_dir_count;
    int current_file_match = 0;
    for (uint32_t i = 0; i < vfs_file_count; i++) {
        if (vfs_files[i].dir_index == dp->dir_index) {
            if (current_file_match == file_offset) {
                strncpy(fno->fname, vfs_files[i].name, _MAX_LFN);
                fno->fname[_MAX_LFN] = '\0';
                fno->fsize = vfs_files[i].size;
                fno->fattrib = AM_RDO;
                fno->fdate = vfs_files[i].fdate;
                fno->ftime = vfs_files[i].ftime;
                dp->item_index++;
                return FR_OK;
            }
            current_file_match++;
        }
    }

    // Konec výpisu adresáře
    fno->fname[0] = '\0';
    fno->fsize = 0;
    return FR_OK;
}

FRESULT FTP_VFS_Open(FIL *fp, const char *path, uint8_t mode) {
    if (!fp || !path) return FR_INVALID_PARAMETER;

    if (!(mode & FA_READ)) {
        return FR_DENIED;
    }

    char dir_path[128];
    char fname[64];
    split_parent_and_name(path, dir_path, sizeof(dir_path), fname, sizeof(fname));

    int d_idx = find_dir_index(dir_path);
    int f_idx = find_file_index(d_idx, fname);

    if (f_idx < 0) {
        return FR_NO_FILE;
    }

    fp->file_index = (uint32_t)f_idx;
    fp->fp = 0;

    return FR_OK;
}

FRESULT FTP_VFS_Close(FIL *fp) {
    if (!fp) return FR_INVALID_PARAMETER;
    fp->fp = 0;
    return FR_OK;
}

FRESULT FTP_VFS_Read(FIL *fp, void *buff, UINT btr, UINT *br) {
    if (!fp || !buff || !br) return FR_INVALID_PARAMETER;

    uint32_t f_idx = fp->file_index;
    if (f_idx >= vfs_file_count) {
        *br = 0;
        return FR_OK;
    }

    uint32_t file_size = vfs_files[f_idx].size;
    if (fp->fp >= file_size) {
        *br = 0;
        return FR_OK;
    }

    uint32_t bytes_left = file_size - fp->fp;
    uint32_t to_read = (btr < bytes_left) ? btr : bytes_left;

    uint8_t *dest = (uint8_t *)buff;
    for (uint32_t i = 0; i < to_read; i++) {
        // Generování patternu 0 - 255 opakovaně podle aktuální pozice
        dest[i] = (uint8_t)((fp->fp + i) & 0xFF);
    }

    fp->fp += to_read;
    *br = (UINT)to_read;

    return FR_OK;
}

uint32_t FTP_VFS_Size(FIL *fp) {
    if (!fp) return 0;
    uint32_t f_idx = fp->file_index;
    if (f_idx >= vfs_file_count) return 0;
    return vfs_files[f_idx].size;
}
