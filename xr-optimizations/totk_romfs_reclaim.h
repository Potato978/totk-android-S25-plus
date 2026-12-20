#ifndef TOTK_ROMFS_RECLAIM_H
#define TOTK_ROMFS_RECLAIM_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>

#define TOTK_ROMFS_RING_CAP 64

typedef struct {
    off_t  offset;
    size_t length;
} totk_romfs_span_t;

typedef struct {
    totk_romfs_span_t ring[TOTK_ROMFS_RING_CAP];
    size_t            head;
    size_t            count;
    uint64_t          evicted_bytes;
} totk_romfs_reclaim_t;

static inline void totk_romfs_reclaim_init(totk_romfs_reclaim_t *r) {
    r->head = 0;
    r->count = 0;
    r->evicted_bytes = 0;
}

/* Tracks streamed RomFS spans and issues POSIX_FADV_DONTNEED on the oldest span
 * once the ring wraps, keeping Android page-cache footprint lean under lmkd. */
static inline void totk_romfs_reclaim_push(totk_romfs_reclaim_t *r,
                                           int romfs_fd,
                                           off_t offset,
                                           size_t length) {
    if (r->count == TOTK_ROMFS_RING_CAP) {
        totk_romfs_span_t old = r->ring[r->head];
        if (romfs_fd >= 0 && old.length > 0) {
            (void)posix_fadvise(romfs_fd, old.offset, (off_t)old.length, POSIX_FADV_DONTNEED);
            r->evicted_bytes += old.length;
        }
    } else {
        r->count++;
    }
    r->ring[r->head].offset = offset;
    r->ring[r->head].length = length;
    r->head = (r->head + 1u) % TOTK_ROMFS_RING_CAP;
}

#endif /* TOTK_ROMFS_RECLAIM_H */
