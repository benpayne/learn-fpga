// RetroKernel - Filesystem (FAT16/FAT32 via fat_io_lib + Pico virtual disk)

#include "kernel.h"

// FAT library
#include "fat_io_lib/fat_filelib.h"

// Pico virtual disk
#include "pico_disk.h"

typedef int (*fn_diskio_read)(uint32_t sector, uint8_t *buffer, uint32_t sector_count);
typedef int (*fn_diskio_write)(uint32_t sector, uint8_t *buffer, uint32_t sector_count);

// SD card
extern int sd_init(void);
extern int sd_readsector(uint32_t start_block, uint8_t *buffer, uint32_t sector_count);
extern int sd_writesector(uint32_t start_block, uint8_t *buffer, uint32_t sector_count);

#define FAT_INIT_OK 0

static int fs_mounted = 0;
static char cwd[MAX_PATH] = "/";

// ---- Path routing helpers ----

// Check if path starts with "/vdisk/"
static int is_vdisk_path(const char *path) {
    return path[0] == '/' && path[1] == 'v' && path[2] == 'd' &&
           path[3] == 'i' && path[4] == 's' && path[5] == 'k' &&
           path[6] == '/';
}

int fs_init(void) {
    if (sd_init()) return 0;

    fl_init();
    if (fl_attach_media((fn_diskio_read)sd_readsector,
                        (fn_diskio_write)sd_writesector) != FAT_INIT_OK) {
        return 0;
    }

    fs_mounted = 1;
    return 1;
}

// List directory on Pico virtual disk
static int vdisk_list_dir(const char *path) {
    if (!pico_disk_available()) {
        con_set_fg(GPU_BRIGHT_RED);
        con_puts("vdisk: not connected\n");
        return 0;
    }

    pico_dirent_t entries[4];
    int offset = 0;
    int files = 0, dirs = 0;
    uint32_t total_size = 0;

    while (1) {
        int count = pico_readdir(path, entries, 4, offset);
        if (count <= 0) break;

        for (int i = 0; i < count; i++) {
            if (entries[i].flags & PICO_DIR_FLAG_IS_DIR) {
                con_set_fg(GPU_BRIGHT_CYAN);
                con_puts(entries[i].name);
                con_puts("/\n");
                dirs++;
            } else {
                con_set_fg(GPU_WHITE);
                con_puts(entries[i].name);
                int len = 0;
                const char *p = entries[i].name;
                while (*p++) len++;
                while (len < 20) { con_putc(' '); len++; }
                con_set_fg(GPU_LIGHT_GRAY);
                con_dec(entries[i].size);
                con_putc('\n');
                files++;
                total_size += entries[i].size;
            }
        }
        offset += count;
    }

    con_set_fg(GPU_LIGHT_GRAY);
    con_dec(files);
    con_puts(" file(s), ");
    con_dec(dirs);
    con_puts(" dir(s), ");
    con_dec(total_size);
    con_puts(" bytes\n");

    return 1;
}

int fs_list_dir(const char *path) {
    // Build full path first (needed for both vdisk and SD checks)
    char fullpath[MAX_PATH];
    int fp = 0;

    if (path[0] == '.' && (path[1] == '\0' || path[1] == '/')) {
        int i = 0;
        while (cwd[i] && fp < MAX_PATH - 1) fullpath[fp++] = cwd[i++];
    } else if (path[0] == '/') {
        while (path[fp] && fp < MAX_PATH - 1) { fullpath[fp] = path[fp]; fp++; }
    } else {
        int i = 0;
        while (cwd[i] && fp < MAX_PATH - 1) fullpath[fp++] = cwd[i++];
        if (fp > 0 && fullpath[fp-1] != '/') fullpath[fp++] = '/';
        i = 0;
        while (path[i] && fp < MAX_PATH - 1) fullpath[fp++] = path[i++];
    }
    fullpath[fp] = '\0';

    // Route /vdisk/ paths to Pico virtual disk
    if (is_vdisk_path(fullpath)) {
        return vdisk_list_dir(fullpath);
    }

    if (!fs_mounted) {
        con_puts("no filesystem mounted\n");
        return 0;
    }

    // Use fl_opendir/fl_readdir for directory listing with dual output
    FL_DIR dirstat;
    fl_dirent dirent;

    if (!fl_opendir(fullpath, &dirstat)) {
        con_set_fg(GPU_BRIGHT_RED);
        con_puts("ls: cannot open ");
        con_puts(fullpath);
        con_putc('\n');
        return 0;
    }

    int files = 0, dirs = 0;
    uint32_t total_size = 0;

    while (fl_readdir(&dirstat, &dirent) == 0) {
        if (dirent.is_dir) {
            con_set_fg(GPU_BRIGHT_CYAN);
            con_puts(dirent.filename);
            con_puts("/\n");
            dirs++;
        } else {
            con_set_fg(GPU_WHITE);
            con_puts(dirent.filename);
            // Pad to column 20
            int len = 0;
            const char *p = dirent.filename;
            while (*p++) len++;
            while (len < 20) { con_putc(' '); len++; }
            con_set_fg(GPU_LIGHT_GRAY);
            con_dec(dirent.size);
            con_putc('\n');
            files++;
            total_size += dirent.size;
        }
    }

    fl_closedir(&dirstat);

    con_set_fg(GPU_LIGHT_GRAY);
    con_dec(files);
    con_puts(" file(s), ");
    con_dec(dirs);
    con_puts(" dir(s), ");
    con_dec(total_size);
    con_puts(" bytes\n");

    return 1;
}

// Build a full path from cwd + relative path into dest buffer
// Returns length of resulting path
static int build_path(char *dest, const char *path) {
    int fp = 0;
    if (path[0] == '/') {
        while (path[fp] && fp < MAX_PATH - 1) { dest[fp] = path[fp]; fp++; }
    } else {
        int i = 0;
        while (cwd[i] && fp < MAX_PATH - 1) dest[fp++] = cwd[i++];
        if (fp > 0 && dest[fp-1] != '/') dest[fp++] = '/';
        i = 0;
        while (path[i] && fp < MAX_PATH - 1) dest[fp++] = path[i++];
    }
    dest[fp] = '\0';
    return fp;
}

// Verify a directory exists by trying to open it
static int dir_exists(const char *path) {
    FL_DIR dirstat;
    if (fl_opendir(path, &dirstat)) {
        fl_closedir(&dirstat);
        return 1;
    }
    return 0;
}

int fs_chdir(const char *path) {
    if (!fs_mounted) return 0;

    if (path[0] == '.' && path[1] == '.' && (path[2] == '\0' || path[2] == '/')) {
        // Go up
        int len = 0;
        while (cwd[len]) len++;
        if (len > 1) {
            if (cwd[len-1] == '/') len--;
            while (len > 0 && cwd[len-1] != '/') len--;
            if (len == 0) len = 1;
            cwd[len] = '\0';
        }
        return 1;
    }

    // Build candidate path
    char newpath[MAX_PATH];
    int len = build_path(newpath, path);

    // Ensure trailing /
    if (len > 1 && newpath[len-1] != '/') { newpath[len] = '/'; newpath[len+1] = '\0'; len++; }

    // Verify directory exists (root always exists)
    if (len > 1 && !dir_exists(newpath)) {
        return 0;
    }

    // Set cwd
    int i = 0;
    while (newpath[i] && i < MAX_PATH - 1) { cwd[i] = newpath[i]; i++; }
    cwd[i] = '\0';
    return 1;
}

// Returns: 1=created, 0=failed, -1=already exists
int fs_mkdir(const char *path) {
    char fullpath[MAX_PATH];
    build_path(fullpath, path);

    // vdisk is read-only
    if (is_vdisk_path(fullpath)) return 0;

    if (!fs_mounted) return 0;

    if (dir_exists(fullpath))
        return -1;  // Already exists

    return fl_createdirectory(fullpath);
}

const char *fs_getcwd(void) {
    return cwd;
}

// Load file from Pico virtual disk
static int vdisk_load_file(const char *path, void *dest, uint32_t max_size) {
    if (!pico_disk_available()) return -1;

    int32_t file_size = pico_open(path);
    if (file_size < 0) return -1;

    uint32_t to_read = (uint32_t)file_size;
    if (to_read > max_size) to_read = max_size;

    uint32_t offset = 0;
    uint8_t *dst = (uint8_t *)dest;

    while (offset < to_read) {
        uint32_t chunk = to_read - offset;
        int32_t got = pico_read(dst + offset, offset, chunk);
        if (got <= 0) break;
        offset += (uint32_t)got;
    }

    pico_close();
    return (int)offset;
}

int fs_load_file(const char *path, void *dest, uint32_t max_size) {
    // Build full path
    char fullpath[MAX_PATH];
    int fp = 0;

    if (path[0] == '/') {
        // Absolute
        while (path[fp] && fp < MAX_PATH - 1) { fullpath[fp] = path[fp]; fp++; }
    } else {
        // Relative to cwd
        int i = 0;
        while (cwd[i] && fp < MAX_PATH - 1) fullpath[fp++] = cwd[i++];
        if (fp > 0 && fullpath[fp-1] != '/') fullpath[fp++] = '/';
        i = 0;
        while (path[i] && fp < MAX_PATH - 1) fullpath[fp++] = path[i++];
    }
    fullpath[fp] = '\0';

    // Route /vdisk/ paths to Pico virtual disk
    if (is_vdisk_path(fullpath)) {
        return vdisk_load_file(fullpath, dest, max_size);
    }

    if (!fs_mounted) return -1;

    void *f = fl_fopen(fullpath, "r");
    if (!f) return -1;

    int total = fl_fread(dest, 1, max_size, f);
    fl_fclose(f);
    return total;
}

int fs_save_file(const char *path, const void *data, uint32_t size) {
    // Build full path
    char fullpath[MAX_PATH];
    int fp = 0;

    if (path[0] == '/') {
        while (path[fp] && fp < MAX_PATH - 1) { fullpath[fp] = path[fp]; fp++; }
    } else {
        int i = 0;
        while (cwd[i] && fp < MAX_PATH - 1) fullpath[fp++] = cwd[i++];
        if (fp > 0 && fullpath[fp-1] != '/') fullpath[fp++] = '/';
        i = 0;
        while (path[i] && fp < MAX_PATH - 1) fullpath[fp++] = path[i++];
    }
    fullpath[fp] = '\0';

    // vdisk is read-only
    if (is_vdisk_path(fullpath)) return -1;

    if (!fs_mounted) return -1;

    void *f = fl_fopen(fullpath, "w");
    if (!f) return -1;

    int written = fl_fwrite(data, 1, size, f);
    fl_fclose(f);
    return written;
}

int fs_remove(const char *path) {
    char fullpath[MAX_PATH];
    build_path(fullpath, path);

    // vdisk is read-only
    if (is_vdisk_path(fullpath)) return 0;

    if (!fs_mounted) return 0;

    return fl_remove(fullpath) == 0 ? 1 : 0;
}

int fs_copy(const char *src, const char *dst) {
    // Load source file into temp buffer (supports both SD and vdisk sources)
    uint8_t *buf = (uint8_t *)0x900000;
    int size = fs_load_file(src, buf, 0x500000); // 5MB max
    if (size < 0) return -1;

    // Save to destination
    return fs_save_file(dst, buf, size);
}

int fs_file_size(const char *path) {
    // Build full path
    char fullpath[MAX_PATH];
    build_path(fullpath, path);

    // vdisk: use pico_stat for efficient size query
    if (is_vdisk_path(fullpath)) {
        if (!pico_disk_available()) return -1;
        return (int)pico_stat(fullpath);
    }

    // SD card: no efficient stat yet
    // TODO: use fl_fstat or similar
    return -1;
}
