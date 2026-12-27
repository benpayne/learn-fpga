/*
 * snapshot.h — keep copies of the served disk image and put one back.
 *
 * A snapshot is, for now, a whole-file copy of /rosco/disk.img kept as
 * /rosco/snap/<name>.img on the Pico's SD card. (A block-level, copy-on-write
 * snapshot can replace this later behind the same API.)
 *
 * Copies run as a background job on core0, a chunk at a time between rosco's
 * transactions, so rosco keeps being served and core0 keeps petting the
 * watchdog. Each chunk borrows the card through the image lease: a rosco
 * request that lands inside a chunk fails and is retried (Beavix backs off).
 *
 *   save     disk.img -> snap/<name>.tmp, renamed to <name>.img when complete.
 *            Abandoned if the image is written meanwhile (rosco or an upload),
 *            since the copy would be torn.
 *   restore  snap/<name>.img -> disk.new, then the existing image swap puts it
 *            live once the bus is idle; the outgoing image becomes disk.old.
 *            Reset rosco afterwards: it still has the old filesystem cached.
 *
 * Both destinations are allocated contiguously up front (f_expand): the
 * emulator serves only a contiguous image, and a full card fails at the start
 * rather than halfway.
 *
 * All functions are core0 only.
 */
#ifndef SNAPSHOT_H
#define SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>

#define SNAPSHOT_DIR      "/rosco/snap"
#define SNAPSHOT_NAME_MAX 24

/* Letters, digits, '-' and '_', 1..SNAPSHOT_NAME_MAX characters. */
bool snapshot_name_valid(const char *name);

/* Start a job. On failure return false with a short reason in err. */
bool snapshot_start_save(const char *name, char *err, size_t errlen);
bool snapshot_start_restore(const char *name, char *err, size_t errlen);

/* Remove a snapshot. Refused while a job is running. */
bool snapshot_delete(const char *name, char *err, size_t errlen);

/* JSON: {"job":{...},"last":{...},"free_kb":N,"snapshots":[{"name","kb"}...]} */
void snapshot_status_json(char *out, size_t outlen);

/* Advance the running job by one chunk. Call from core0's main loop. */
void snapshot_poll(void);

#endif /* SNAPSHOT_H */
