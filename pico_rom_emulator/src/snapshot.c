/*
 * snapshot.c — see snapshot.h.
 */
#include "snapshot.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "ff.h"
#include "img_disk.h"
#include "sd_image.h"
#include "diskio.h"

/* Blocks copied per lease. 16 KB is roughly 20-40 ms of card time: short
 * enough for rosco's retries to wait out, long enough not to crawl. */
#define CHUNK_BLOCKS    32u
#define LEASE_WAIT_MS   20u     /* per poll; the job simply tries again later */
#define IO_TRIES        4u      /* per chunk: the card's SPI link drops the odd read */

typedef enum { JOB_IDLE, JOB_SAVE, JOB_RESTORE } job_op_t;

static uint8_t chunk[CHUNK_BLOCKS * 512u];

static struct {
    job_op_t op;
    char     name[SNAPSHOT_NAME_MAX + 1];
    uint32_t done;          /* blocks copied */
    uint32_t total;         /* blocks to copy */
    uint32_t gen;           /* image generation when a save started */
    uint32_t src_sector;    /* restore: first sector of the snapshot file */
    uint32_t dst_sector;    /* first sector of the destination file */
    uint32_t retries;       /* chunk I/O retried, for the status */
    uint32_t copied;        /* blocks actually copied (the rest were free) */
    bool     planned;       /* plan_init() has run */
    bool     src_open, dst_open;
    FIL      src, dst;
} job;

static struct {
    bool     valid;
    bool     ok;
    char     op[8];
    char     name[SNAPSHOT_NAME_MAX + 1];
    char     msg[160];
} last;

/* ----------------------------------------------------------------- paths */

static void snap_path(char *out, size_t n, const char *name, const char *ext) {
    snprintf(out, n, "%s/%s%s", SNAPSHOT_DIR, name, ext);
}

bool snapshot_name_valid(const char *name) {
    size_t len = strlen(name);
    if (len == 0 || len > SNAPSHOT_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static void set_err(char *err, size_t n, const char *msg) {
    if (err && n) {
        snprintf(err, n, "%s", msg);
    }
}

/* ---------------------------------------------------------- job end */

/* Close, tidy up and record the outcome. Called with the lease held. */
static void job_finish(bool ok, const char *msg) {
    char path[64];

    if (job.src_open) { f_close(&job.src); job.src_open = false; }
    if (job.dst_open) { f_close(&job.dst); job.dst_open = false; }

    if (!ok) {
        /* Leave nothing half-written behind. */
        if (job.op == JOB_SAVE) {
            snap_path(path, sizeof(path), job.name, ".tmp");
            f_unlink(path);
        } else if (job.op == JOB_RESTORE) {
            f_unlink(SD_IMAGE_NEW_PATH);
        }
    }

    last.valid = true;
    last.ok = ok;
    snprintf(last.op, sizeof(last.op), "%s",
             job.op == JOB_SAVE ? "save" : "restore");
    snprintf(last.name, sizeof(last.name), "%s", job.name);
    if (ok) {
        snprintf(last.msg, sizeof(last.msg), "%s (%lu of %lu blocks copied)",
                 msg, (unsigned long)job.copied, (unsigned long)job.total);
    } else {
        snprintf(last.msg, sizeof(last.msg), "%s", msg);
    }
    printf("[SNAP] %s %s: %s\n", last.op, last.name, msg);

    job.op = JOB_IDLE;
}

/* Bytes free on the Pico's own card. Lease held. */
static uint64_t card_free_bytes(void) {
    DWORD fre = 0;
    FATFS *fs = NULL;
    if (f_getfree("0:", &fre, &fs) != FR_OK || !fs) {
        return 0;
    }
    return (uint64_t)fre * fs->csize * 512u;
}

/*
 * The copy moves raw sectors, not FatFs reads and writes: both ends are one
 * contiguous run, and after a disk error a FatFs file stays in an error state,
 * so a chunk could not be retried. FatFs only creates, sizes and closes them.
 */

/* First absolute sector of a file known to be contiguous (FatFs's own
 * clst2sect() arithmetic). */
static uint32_t file_first_sector(FIL *f) {
    FATFS *fs = f->obj.fs;
    return (uint32_t)(fs->database + (LBA_t)(f->obj.sclust - 2u) * fs->csize);
}

static bool raw_read(uint32_t sector, uint8_t *dst, uint32_t n) {
    for (uint32_t t = 0; t < IO_TRIES; t++) {
        if (disk_read(0, dst, (LBA_t)sector, n) == RES_OK) return true;
        job.retries++;
    }
    return false;
}

static bool raw_write(uint32_t sector, const uint8_t *src, uint32_t n) {
    for (uint32_t t = 0; t < IO_TRIES; t++) {
        if (disk_write(0, src, (LBA_t)sector, n) == RES_OK) return true;
        job.retries++;
    }
    return false;
}

/* Create path with size bytes allocated in one contiguous run. Lease held. */
static FRESULT open_contiguous(FIL *f, const char *path, FSIZE_t size) {
    FRESULT fr = f_open(f, path, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK) {
        return fr;
    }
    fr = f_expand(f, size, 1);
    if (fr == FR_OK && f->obj.sclust < 2u) {
        fr = FR_INT_ERR;
    }
    if (fr != FR_OK) {
        f_close(f);
        f_unlink(path);
    }
    return fr;
}

static bool job_busy(char *err, size_t n) {
    if (job.op != JOB_IDLE) {
        set_err(err, n, "a snapshot job is already running");
        return true;
    }
    if (sd_image_swap_pending()) {
        set_err(err, n, "an image swap is pending");
        return true;
    }
    return false;
}

/* ---------------------------------------------------------- start */

bool snapshot_start_save(const char *name, char *err, size_t errlen) {
    if (!snapshot_name_valid(name)) {
        set_err(err, errlen, "invalid name (letters, digits, - and _ only)");
        return false;
    }
    if (job_busy(err, errlen)) {
        return false;
    }
    uint32_t blocks = img_disk_block_count();
    if (!img_disk_attached() || blocks == 0) {
        set_err(err, errlen, "no image is being served");
        return false;
    }
    if (!sd_image_lease_acquire(3000)) {
        set_err(err, errlen, "card busy; is rosco mid-transfer?");
        return false;
    }

    FRESULT fr = f_mkdir(SNAPSHOT_DIR);
    if (fr != FR_OK && fr != FR_EXIST) {
        sd_image_lease_release();
        set_err(err, errlen, "cannot create " SNAPSHOT_DIR);
        return false;
    }
    FSIZE_t size = (FSIZE_t)blocks * 512u;
    if (card_free_bytes() < (uint64_t)size) {
        sd_image_lease_release();
        set_err(err, errlen, "not enough free space on the Pico's card");
        return false;
    }

    memset(&job, 0, sizeof(job));
    snprintf(job.name, sizeof(job.name), "%s", name);
    char path[64];
    snap_path(path, sizeof(path), name, ".tmp");
    fr = open_contiguous(&job.dst, path, size);
    sd_image_lease_release();
    if (fr != FR_OK) {
        set_err(err, errlen, fr == FR_DENIED
                    ? "no contiguous free space for the snapshot"
                    : "cannot create the snapshot file");
        return false;
    }

    job.dst_open = true;
    job.dst_sector = file_first_sector(&job.dst);
    job.total = blocks;
    job.gen = img_disk_generation();
    job.op = JOB_SAVE;
    printf("[SNAP] save %s: %lu blocks\n", name, (unsigned long)blocks);
    return true;
}

bool snapshot_start_restore(const char *name, char *err, size_t errlen) {
    if (!snapshot_name_valid(name)) {
        set_err(err, errlen, "invalid name");
        return false;
    }
    if (job_busy(err, errlen)) {
        return false;
    }
    if (!sd_image_lease_acquire(3000)) {
        set_err(err, errlen, "card busy; is rosco mid-transfer?");
        return false;
    }

    memset(&job, 0, sizeof(job));
    snprintf(job.name, sizeof(job.name), "%s", name);
    char path[64];
    snap_path(path, sizeof(path), name, ".img");
    FRESULT fr = f_open(&job.src, path, FA_READ);
    if (fr != FR_OK) {
        sd_image_lease_release();
        set_err(err, errlen, "no such snapshot");
        return false;
    }
    job.src_open = true;

    /* The copy reads the snapshot as one run of sectors. Snapshots are
     * created contiguous; check, in case one was copied on by hand. */
    {
        static DWORD tbl[4];
        tbl[0] = 4;
        job.src.cltbl = tbl;
        FRESULT lr = f_lseek(&job.src, CREATE_LINKMAP);
        job.src.cltbl = NULL;
        if (lr != FR_OK || tbl[0] != 4 || job.src.obj.sclust < 2u) {
            f_close(&job.src);
            job.src_open = false;
            sd_image_lease_release();
            set_err(err, errlen, "snapshot file is fragmented; it must be one "
                                 "contiguous run");
            return false;
        }
    }
    job.src_sector = file_first_sector(&job.src);

    FSIZE_t size = f_size(&job.src);
    if (size < 1024u * 512u || (size % 512u) != 0) {
        f_close(&job.src);
        job.src_open = false;
        sd_image_lease_release();
        set_err(err, errlen, "snapshot file has an unusable size");
        return false;
    }
    if (card_free_bytes() < (uint64_t)size) {
        f_close(&job.src);
        job.src_open = false;
        sd_image_lease_release();
        set_err(err, errlen, "not enough free space on the Pico's card");
        return false;
    }

    fr = open_contiguous(&job.dst, SD_IMAGE_NEW_PATH, size);
    if (fr != FR_OK) {
        f_close(&job.src);
        job.src_open = false;
        sd_image_lease_release();
        set_err(err, errlen, fr == FR_DENIED
                    ? "no contiguous free space for the restored image"
                    : "cannot create " SD_IMAGE_NEW_PATH);
        return false;
    }
    sd_image_lease_release();

    job.dst_open = true;
    job.dst_sector = file_first_sector(&job.dst);
    job.total = (uint32_t)(size / 512u);
    job.op = JOB_RESTORE;
    printf("[SNAP] restore %s: %lu blocks\n", name, (unsigned long)job.total);
    return true;
}

bool snapshot_delete(const char *name, char *err, size_t errlen) {
    if (!snapshot_name_valid(name)) {
        set_err(err, errlen, "invalid name");
        return false;
    }
    if (job.op != JOB_IDLE) {
        set_err(err, errlen, "a snapshot job is running");
        return false;
    }
    if (!sd_image_lease_acquire(3000)) {
        set_err(err, errlen, "card busy; is rosco mid-transfer?");
        return false;
    }
    char path[64];
    snap_path(path, sizeof(path), name, ".img");
    FRESULT fr = f_unlink(path);
    sd_image_lease_release();
    if (fr != FR_OK) {
        set_err(err, errlen, fr == FR_NO_FILE ? "no such snapshot"
                                              : "delete failed");
        return false;
    }
    return true;
}

/* ---------------------------------------------------------- the job */

/* ------------------------------------------------------ sparse copy plan
 *
 * Only blocks that matter are copied: everything before the FAT data area
 * (MBR, gap, boot sector, FATs, FAT16 root directory), every cluster the FAT
 * marks as in use, and anything after the filesystem. Free clusters are
 * skipped: their contents mean nothing to FAT, so the destination keeps
 * whatever its sectors held. Anything not recognised as FAT16/FAT32 is copied
 * in full. The FAT is read from the source: the image for a save, the
 * snapshot for a restore.
 */

static struct {
    bool     sparse;
    uint32_t data_start;    /* first block of cluster 2 */
    uint32_t data_end;      /* first block after the filesystem */
    uint32_t fat_start;
    uint32_t clusters;
    uint8_t  spc;
    uint8_t  bits;          /* 16 or 32 */
    uint32_t fat_cached;    /* FAT block in fat_buf, UINT32_MAX for none */
    uint8_t  fat_buf[512];
} plan;

static bool src_read(uint32_t blk, uint8_t *dst, uint32_t n) {
    if (job.op == JOB_RESTORE) {
        return raw_read(job.src_sector + blk, dst, n);
    }
    for (uint32_t t = 0; t < IO_TRIES; t++) {
        if (img_disk_read(blk, dst, n)) return true;
        job.retries++;
    }
    return false;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Does this block look like a FAT boot sector with 512-byte sectors? */
static bool is_bpb(const uint8_t *b) {
    return (b[0] == 0xEB || b[0] == 0xE9) && le16(b + 11) == 512 &&
           b[13] != 0 && le16(b + 14) != 0 && b[16] != 0 &&
           b[510] == 0x55 && b[511] == 0xAA;
}

/* Work out the layout. Any failure means a full copy, never a wrong one. */
static bool plan_init(void) {
    uint8_t *b = chunk;
    uint32_t part = 0;

    memset(&plan, 0, sizeof(plan));
    plan.fat_cached = UINT32_MAX;
    if (!src_read(0, b, 1)) return false;
    if (!is_bpb(b)) {
        if (b[510] != 0x55 || b[511] != 0xAA) return true;   /* full copy */
        part = le32(b + 0x1BE + 8);                    /* partition 1 start */
        if (b[0x1BE + 4] == 0 || part == 0 || part >= job.total) return true;
        if (!src_read(part, b, 1)) return false;
        if (!is_bpb(b)) return true;
    }
    uint32_t rsvd   = le16(b + 14);
    uint32_t nfats  = b[16];
    uint32_t rootent = le16(b + 17);
    uint32_t totsec = le16(b + 19) ? le16(b + 19) : le32(b + 32);
    uint32_t fatsz  = le16(b + 22) ? le16(b + 22) : le32(b + 36);
    uint32_t spc    = b[13];
    if (totsec == 0 || fatsz == 0) return true;

    uint32_t fat_start  = part + rsvd;
    uint32_t root_secs  = (rootent * 32u + 511u) / 512u;
    uint32_t data_start = fat_start + nfats * fatsz + root_secs;
    uint32_t data_end   = part + totsec;
    if (data_start >= data_end || data_end > job.total) return true;
    uint32_t clusters = (data_end - data_start) / spc;
    if (clusters < 4085u) return true;                   /* FAT12: full copy */

    plan.bits       = clusters < 65525u ? 16 : 32;
    plan.fat_start  = fat_start;
    plan.data_start = data_start;
    plan.data_end   = data_start + clusters * spc;
    plan.clusters   = clusters;
    plan.spc        = (uint8_t)spc;
    plan.sparse     = true;
    return true;
}

/* 1 if cluster c is in use, 0 if free, -1 on a read error. */
static int cluster_used(uint32_t c) {
    uint32_t off = c * (plan.bits / 8u);
    uint32_t blk = plan.fat_start + off / 512u;
    if (blk != plan.fat_cached) {
        if (!src_read(blk, plan.fat_buf, 1)) return -1;
        plan.fat_cached = blk;
    }
    const uint8_t *e = plan.fat_buf + off % 512u;
    uint32_t v = plan.bits == 16 ? le16(e) : (le32(e) & 0x0FFFFFFFu);
    return v != 0;
}

/* The next run to copy at or after pos: *start and *n (n == 0 means "move to
 * *start and come back", so one pass never scans the whole FAT). */
static bool next_run(uint32_t pos, uint32_t *start, uint32_t *n) {
    uint32_t limit = job.total;
    if (plan.sparse && pos < plan.data_start) limit = plan.data_start;
    if (!plan.sparse || pos < plan.data_start || pos >= plan.data_end) {
        *start = pos;
        *n = limit - pos < CHUNK_BLOCKS ? limit - pos : CHUNK_BLOCKS;
        return true;
    }
    uint32_t c = (pos - plan.data_start) / plan.spc + 2u;
    uint32_t last = plan.clusters + 1u;
    for (uint32_t scanned = 0; ; scanned++, c++) {
        if (c > last) { *start = plan.data_end; *n = 0; return true; }
        if (scanned == 4096u) {
            *start = plan.data_start + (c - 2u) * plan.spc; *n = 0; return true;
        }
        int u = cluster_used(c);
        if (u < 0) return false;
        if (u) break;
    }
    uint32_t base = plan.data_start + (c - 2u) * plan.spc;
    uint32_t s = pos > base ? pos : base;
    uint32_t e = base + plan.spc;
    while (e - s < CHUNK_BLOCKS && ++c <= last) {
        int u = cluster_used(c);
        if (u < 0) return false;
        if (!u) break;
        e += plan.spc;
    }
    *start = s;
    *n = e - s < CHUNK_BLOCKS ? e - s : CHUNK_BLOCKS;
    return true;
}

/* ---------------------------------------------------------- the job */

static bool job_complete(void) {
    if (job.op == JOB_SAVE) {
        char tmp[64], final[64];
        f_close(&job.dst);
        job.dst_open = false;
        snap_path(tmp, sizeof(tmp), job.name, ".tmp");
        snap_path(final, sizeof(final), job.name, ".img");
        f_unlink(final);                       /* replacing an old one */
        if (f_rename(tmp, final) != FR_OK) {
            job_finish(false, "renaming the finished snapshot failed");
            return false;
        }
        job_finish(true, "saved");
        return true;
    }
    f_close(&job.src);
    job.src_open = false;
    f_close(&job.dst);
    job.dst_open = false;
    /* Still holding the lease: request_swap checks the file on card 0. */
    if (!sd_image_request_swap()) {
        job_finish(false, "the image swap could not be requested");
        return false;
    }
    job_finish(true, "copied; the image is swapped in once rosco is idle. "
                     "Reset rosco afterwards");
    return true;
}

static void step(void) {
    /* For a save, a write to the image since the start means the copy would
     * mix old and new blocks; likewise if the image is about to be replaced. */
    if (job.op == JOB_SAVE &&
        (img_disk_generation() != job.gen || !img_disk_attached())) {
        job_finish(false, "the image changed during the copy; "
                          "try again while rosco is idle");
        return;
    }
    if (!job.planned) {
        if (!plan_init()) {
            job_finish(false, "reading the source failed");
            return;
        }
        job.planned = true;
        printf("[SNAP] %s copy\n", plan.sparse ? "sparse" : "full");
    }
    uint32_t start, n;
    if (!next_run(job.done, &start, &n)) {
        job_finish(false, "reading the source's FAT failed");
        return;
    }
    if (n) {
        if (!src_read(start, chunk, n)) {
            job_finish(false, job.op == JOB_SAVE ? "reading the image failed"
                                                 : "reading the snapshot failed");
            return;
        }
        if (!raw_write(job.dst_sector + start, chunk, n)) {
            job_finish(false, "writing the copy failed");
            return;
        }
        job.copied += n;
    }
    job.done = start + n;
    if (job.done >= job.total) {
        job_complete();
    }
}

void snapshot_poll(void) {
    if (job.op == JOB_IDLE) {
        return;
    }
    if (!sd_image_lease_acquire(LEASE_WAIT_MS)) {
        return;                     /* rosco is busy; try on the next pass */
    }
    step();
    sd_image_lease_release();
}

/* ---------------------------------------------------------- status */

void snapshot_status_json(char *out, size_t outlen) {
    size_t pos = 0;
#define EMIT(...) do { \
        int w_ = snprintf(out + pos, pos < outlen ? outlen - pos : 0, __VA_ARGS__); \
        if (w_ > 0) pos += (size_t)w_; \
    } while (0)

    if (job.op != JOB_IDLE) {
        EMIT("{\"job\":{\"op\":\"%s\",\"name\":\"%s\",\"done_blocks\":%lu,"
             "\"total_blocks\":%lu,\"percent\":%lu,\"copied_blocks\":%lu,\"retries\":%lu},",
             job.op == JOB_SAVE ? "save" : "restore", job.name,
             (unsigned long)job.done, (unsigned long)job.total,
             (unsigned long)(job.total ? (uint64_t)job.done * 100u / job.total
                                       : 0),
             (unsigned long)job.copied, (unsigned long)job.retries);
    } else {
        EMIT("{\"job\":null,");
    }
    if (last.valid) {
        EMIT("\"last\":{\"op\":\"%s\",\"name\":\"%s\",\"ok\":%s,\"msg\":\"%s\"},",
             last.op, last.name, last.ok ? "true" : "false", last.msg);
    } else {
        EMIT("\"last\":null,");
    }

    /* The listing reads card 0, so it needs the lease too. Skipped rather
     * than waited for if rosco is busy. */
    if (!sd_image_lease_acquire(2000)) {
        EMIT("\"free_kb\":null,\"snapshots\":null,"
             "\"error\":\"card busy; listing skipped\"}");
        return;
    }
    EMIT("\"free_kb\":%lu,\"snapshots\":[",
         (unsigned long)(card_free_bytes() / 1024u));

    DIR dir;
    FILINFO fi;
    bool first = true;
    if (f_opendir(&dir, SNAPSHOT_DIR) == FR_OK) {
        while (f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
            size_t len = strlen(fi.fname);
            if ((fi.fattrib & AM_DIR) || len <= 4 ||
                strcmp(fi.fname + len - 4, ".img") != 0) {
                continue;
            }
            fi.fname[len - 4] = '\0';
            if (!snapshot_name_valid(fi.fname)) {
                continue;
            }
            EMIT("%s{\"name\":\"%s\",\"kb\":%lu}", first ? "" : ",",
                 fi.fname, (unsigned long)(fi.fsize / 1024u));
            first = false;
        }
        f_closedir(&dir);
    }
    sd_image_lease_release();
    EMIT("]}");
#undef EMIT
}
