/*
 * fatdir.c — read a FAT16/FAT32 root directory out of a raw disk image.
 *
 * Only as much FAT as listing a root directory needs: locate the volume,
 * decode the BPB, walk the root directory, and assemble long names. No write
 * support, no subdirectory recursion, no cluster allocation.
 *
 * The volume is located exactly the way rosco's fat_io_lib does it, including
 * its quirk of treating any partition type byte <= 0x06 as a partition. If
 * rosco and this disagreed about where the filesystem starts, the web UI would
 * confidently show a listing rosco cannot see — which is worse than showing
 * nothing. See specs/006-rosco-sd-emulator/research.md and
 * tools/image/check_image.py, which implement the same rule.
 */

#include "fatdir.h"

#include <string.h>

#define SECTOR_SIZE 512

/* Offsets into the MBR */
#define MBR_SIG            0x1FE
#define MBR_PART1_TYPE     0x1C2
#define MBR_PART1_LBA      0x1C6

/* Offsets into the BPB / boot sector */
#define BPB_BYTSPERSEC     0x0B
#define BPB_SECPERCLUS     0x0D
#define BPB_RSVDSECCNT     0x0E
#define BPB_NUMFATS        0x10
#define BPB_ROOTENTCNT     0x11
#define BPB_TOTSEC16       0x13
#define BPB_FATSZ16        0x16
#define BPB_TOTSEC32       0x20
#define BPB_FATSZ32        0x24
#define BPB_FAT32_ROOTCLUS 0x2C

/* Directory entry layout */
#define DIR_ENTRY_SIZE     32
#define DIR_NAME           0x00
#define DIR_ATTR           0x0B
#define DIR_FSTCLUSHI      0x14
#define DIR_FSTCLUSLO      0x1A
#define DIR_FILESIZE       0x1C

#define ATTR_READ_ONLY 0x01
#define ATTR_HIDDEN    0x02
#define ATTR_SYSTEM    0x04
#define ATTR_VOLUME_ID 0x08
#define ATTR_DIRECTORY 0x10
#define ATTR_LONG_NAME 0x0F   /* RO|HIDDEN|SYSTEM|VOLUME_ID */

static uint16_t rd16(const uint8_t *p, int off) {
    return (uint16_t)(p[off] | ((uint16_t)p[off + 1] << 8));
}

static uint32_t rd32(const uint8_t *p, int off) {
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
           ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

const char *fatdir_strerror(int status) {
    switch (status) {
    case FATDIR_ERR_READ:       return "image read failed";
    case FATDIR_ERR_SIGNATURE:  return "no 0x55AA boot signature";
    case FATDIR_ERR_NOT_FAT:    return "not a FAT filesystem";
    case FATDIR_ERR_SECTORSIZE: return "bytes-per-sector is not 512";
    case FATDIR_ERR_EXFAT:      return "exFAT (FAT16/FAT32 only)";
    default:                    return status < 0 ? "unknown error" : "ok";
    }
}

/* rosco's fat_access.c fatfs_init(), same switch, same fallback. */
static bool rosco_valid_partition(uint8_t type_code) {
    switch (type_code) {
    case 0x0B: case 0x06: case 0x0C:
    case 0x0E: case 0x0F: case 0x05:
        return true;
    case 0x00:
        return false;
    default:
        return type_code <= 0x06;
    }
}

/* Render the 8.3 name from a directory entry into `out` (at least 13 bytes). */
static void format_shortname(const uint8_t *ent, char *out) {
    int n = 0;
    for (int i = 0; i < 8; i++) {
        if (ent[DIR_NAME + i] == ' ') break;
        out[n++] = (char)ent[DIR_NAME + i];
    }
    if (ent[DIR_NAME + 8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11; i++) {
            if (ent[DIR_NAME + i] == ' ') break;
            out[n++] = (char)ent[DIR_NAME + i];
        }
    }
    out[n] = '\0';
}

/*
 * Copy the 13 UTF-16 code units of one long-name entry into `dst` as bytes.
 * Anything outside Latin-1 becomes '?' — this listing feeds a web page and a
 * retro machine that cannot represent more than that anyway.
 * Returns the number of characters written, stopping at a terminator.
 */
static int lfn_chunk(const uint8_t *ent, char *dst) {
    static const int offs[13] = {1, 3, 5, 7, 9,            /* 5 chars  */
                                 14, 16, 18, 20, 22, 24,   /* 6 chars  */
                                 28, 30};                  /* 2 chars  */
    int n = 0;
    for (int i = 0; i < 13; i++) {
        uint16_t c = rd16(ent, offs[i]);
        if (c == 0x0000 || c == 0xFFFF) break;
        dst[n++] = (c < 0x80) ? (char)c : '?';
    }
    return n;
}

int fatdir_list_root(fatdir_read_fn read, void *ctx,
                     fatdir_entry_t *out, int max,
                     fatdir_info_t *info) {
    uint8_t sec[SECTOR_SIZE];

    if (!read || !out || max <= 0) {
        return FATDIR_ERR_READ;
    }

    /* ---- locate the volume ------------------------------------------- */
    if (!read(0, sec, ctx)) {
        return FATDIR_ERR_READ;
    }
    if (rd16(sec, MBR_SIG) != 0xAA55) {
        return FATDIR_ERR_SIGNATURE;
    }

    uint32_t lba_begin = 0;
    if (rosco_valid_partition(sec[MBR_PART1_TYPE])) {
        lba_begin = rd32(sec, MBR_PART1_LBA);
    }

    if (lba_begin != 0) {
        if (!read(lba_begin, sec, ctx)) {
            return FATDIR_ERR_READ;
        }
    }

    /* ---- decode the BPB ---------------------------------------------- */
    if (memcmp(sec + 3, "EXFAT   ", 8) == 0) {
        return FATDIR_ERR_EXFAT;
    }

    uint16_t bytes_per_sec = rd16(sec, BPB_BYTSPERSEC);
    if (bytes_per_sec != SECTOR_SIZE) {
        return FATDIR_ERR_SECTORSIZE;
    }

    uint8_t  sec_per_clus = sec[BPB_SECPERCLUS];
    uint16_t reserved     = rd16(sec, BPB_RSVDSECCNT);
    uint8_t  num_fats     = sec[BPB_NUMFATS];
    uint16_t root_entries = rd16(sec, BPB_ROOTENTCNT);
    uint32_t fat_sectors  = rd16(sec, BPB_FATSZ16);
    uint32_t total        = rd16(sec, BPB_TOTSEC16);

    if (fat_sectors == 0) fat_sectors = rd32(sec, BPB_FATSZ32);
    if (total == 0)       total       = rd32(sec, BPB_TOTSEC32);

    uint32_t root_cluster = rd32(sec, BPB_FAT32_ROOTCLUS);

    if (sec_per_clus == 0 || num_fats == 0 || fat_sectors == 0 || total == 0) {
        return FATDIR_ERR_NOT_FAT;
    }

    uint32_t root_dir_sectors =
        ((uint32_t)root_entries * DIR_ENTRY_SIZE + (SECTOR_SIZE - 1)) / SECTOR_SIZE;
    uint32_t first_data_sector = reserved + (num_fats * fat_sectors) + root_dir_sectors;
    if (total <= first_data_sector) {
        return FATDIR_ERR_NOT_FAT;
    }
    uint32_t clusters = (total - first_data_sector) / sec_per_clus;

    int fat_bits = (clusters < 4085) ? 12 : (clusters < 65525) ? 16 : 32;

    if (info) {
        info->lba_begin           = lba_begin;
        info->total_sectors       = total;
        info->clusters            = clusters;
        info->bytes_per_sector    = bytes_per_sec;
        info->sectors_per_cluster = sec_per_clus;
        info->num_fats            = num_fats;
        info->fat_bits            = fat_bits;
    }

    /* ---- walk the root directory -------------------------------------- */
    /*
     * FAT12/16 keep the root in a fixed contiguous run of sectors. FAT32 makes
     * it an ordinary cluster chain, so it needs the FAT walked. Both are
     * handled by producing the next sector to read on each iteration.
     */
    uint32_t root_start = lba_begin + reserved + (num_fats * fat_sectors);
    uint32_t data_start = lba_begin + first_data_sector;

    uint32_t cluster     = root_cluster;      /* FAT32 only */
    uint32_t sector_in_c = 0;
    uint32_t sectors_done = 0;

    int count = 0;
    char lfn[FATDIR_NAME_MAX];
    int  lfn_len = 0;
    bool lfn_valid = false;

    for (;;) {
        uint32_t lba;

        if (fat_bits == 32) {
            if (cluster < 2 || cluster >= 0x0FFFFFF8) break;
            lba = data_start + (cluster - 2) * sec_per_clus + sector_in_c;
        } else {
            if (sectors_done >= root_dir_sectors) break;
            lba = root_start + sectors_done;
        }

        if (!read(lba, sec, ctx)) {
            return FATDIR_ERR_READ;
        }

        for (int off = 0; off < SECTOR_SIZE; off += DIR_ENTRY_SIZE) {
            const uint8_t *ent = sec + off;
            uint8_t first = ent[DIR_NAME];
            uint8_t attr  = ent[DIR_ATTR];

            if (first == 0x00) {
                goto done;             /* no further entries, anywhere */
            }
            if (first == 0xE5) {
                lfn_valid = false;     /* deleted; any pending LFN is stale */
                continue;
            }

            if ((attr & ATTR_LONG_NAME) == ATTR_LONG_NAME) {
                /* Long-name entries precede their 8.3 entry, last part first,
                 * so each chunk is prepended rather than appended. */
                char chunk[16];
                int  n = lfn_chunk(ent, chunk);
                if (ent[0] & 0x40) {          /* bit 6: last piece -> restart */
                    lfn_len = 0;
                    lfn_valid = true;
                }
                if (lfn_valid && lfn_len + n < FATDIR_NAME_MAX) {
                    memmove(lfn + n, lfn, (size_t)lfn_len);
                    memcpy(lfn, chunk, (size_t)n);
                    lfn_len += n;
                } else {
                    lfn_valid = false;
                }
                continue;
            }

            if (attr & ATTR_VOLUME_ID) {
                lfn_valid = false;     /* volume label, not a file */
                continue;
            }

            if (count < max) {
                fatdir_entry_t *e = &out[count];
                format_shortname(ent, e->shortname);
                if (lfn_valid && lfn_len > 0) {
                    memcpy(e->name, lfn, (size_t)lfn_len);
                    e->name[lfn_len] = '\0';
                } else {
                    memcpy(e->name, e->shortname, sizeof(e->shortname));
                }
                e->attr   = attr;
                e->is_dir = (attr & ATTR_DIRECTORY) != 0;
                e->size   = e->is_dir ? 0u : rd32(ent, DIR_FILESIZE);
            }
            count++;
            lfn_valid = false;
            lfn_len = 0;
        }

        if (fat_bits == 32) {
            if (++sector_in_c >= sec_per_clus) {
                sector_in_c = 0;
                /* Follow the chain: the FAT32 entry is 4 bytes. */
                uint32_t fat_off = cluster * 4u;
                uint32_t fat_lba = lba_begin + reserved + (fat_off / SECTOR_SIZE);
                if (!read(fat_lba, sec, ctx)) {
                    return FATDIR_ERR_READ;
                }
                cluster = rd32(sec, (int)(fat_off % SECTOR_SIZE)) & 0x0FFFFFFFu;
            }
        } else {
            sectors_done++;
        }
    }

done:
    return count;
}
