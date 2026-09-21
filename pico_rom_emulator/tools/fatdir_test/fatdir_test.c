/*
 * fatdir_test.c — run fatdir.c over a real image file on the host.
 *
 * Usage: fatdir_test disk.img
 *
 * The point is to check the listing against `mdir` on the same image before
 * the parser ever runs on the Pico, where the only feedback is a web page.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fatdir.h"

static FILE *img;

static bool read_block(uint32_t block, uint8_t *dst, void *ctx) {
    (void)ctx;
    if (fseek(img, (long)block * 512L, SEEK_SET) != 0) return false;
    return fread(dst, 1, 512, img) == 512;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: fatdir_test <image>\n");
        return 2;
    }
    img = fopen(argv[1], "rb");
    if (!img) { perror(argv[1]); return 1; }

    fatdir_entry_t entries[256];
    fatdir_info_t info;
    int n = fatdir_list_root(read_block, NULL, entries, 256, &info);

    if (n < 0) {
        printf("error: %s\n", fatdir_strerror(n));
        return 1;
    }

    printf("volume: FAT%d, lba_begin=%u, %u clusters, %u sec/clus, %u FATs\n",
           info.fat_bits, info.lba_begin, info.clusters,
           info.sectors_per_cluster, info.num_fats);
    printf("root directory: %d entries\n\n", n);

    int shown = n < 256 ? n : 256;
    unsigned long total = 0;
    for (int i = 0; i < shown; i++) {
        printf("  %-40s %-13s %10u%s\n",
               entries[i].name, entries[i].shortname,
               entries[i].size, entries[i].is_dir ? "  <DIR>" : "");
        total += entries[i].size;
    }
    printf("\n  %d entries, %lu bytes\n", n, total);
    return 0;
}
