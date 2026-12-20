/* RomFS cold-block page-cache reclaimer (32-slot ring).
 * Tracks large sequential RomFS reads (>= 256 KiB) and evicts aged-out blocks via
 * page-aligned posix_fadvise(POSIX_FADV_DONTNEED) so OS page-cache bloat does not
 * trigger Android lmkd kills when running alongside XR apps in 12 GB RAM. */
#pragma once
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#define TOTK_ROMFS_RECLAIM_SLOTS 32u
#define TOTK_ROMFS_RECLAIM_MIN_BYTES (256u << 10)

typedef struct totk_romfs_reclaim_slot {
    int fd;
    off_t offset;
    off_t length;
} totk_romfs_reclaim_slot;

typedef struct totk_romfs_reclaim {
    pthread_mutex_t mu;
    totk_romfs_reclaim_slot ring[TOTK_ROMFS_RECLAIM_SLOTS];
    unsigned head;
    int enabled; /* -1 = off, 0 = unset, 1 = on */
    uint64_t page_size;
} totk_romfs_reclaim;

static inline void totk_romfs_reclaim_record(totk_romfs_reclaim *r, int fd, uint64_t offset, uint64_t length) {
    if (!r || fd < 0 || length < TOTK_ROMFS_RECLAIM_MIN_BYTES) return;
#if defined(POSIX_FADV_DONTNEED)
    pthread_mutex_lock(&r->mu);
    if (r->enabled == 0) {
        const char *e = getenv("TOTK_ROMFS_RECLAIM");
        r->enabled = (e && atoi(e) == 0) ? -1 : 1;
        long ps = sysconf(_SC_PAGESIZE);
        r->page_size = (ps > 0) ? (uint64_t)ps : 4096u;
        for (unsigned i = 0; i < TOTK_ROMFS_RECLAIM_SLOTS; i++) r->ring[i].fd = -1;
    }
    if (r->enabled < 0) {
        pthread_mutex_unlock(&r->mu);
        return;
    }
    uint64_t ps = r->page_size;
    /* Align inward to full pages so adjacent hot data sharing a boundary page is untouched. */
    uint64_t start = (offset + ps - 1u) & ~(ps - 1u);
    uint64_t end = (offset + length) & ~(ps - 1u);
    if (end <= start) {
        pthread_mutex_unlock(&r->mu);
        return;
    }
    totk_romfs_reclaim_slot evict = r->ring[r->head];
    r->ring[r->head].fd = fd;
    r->ring[r->head].offset = (off_t)start;
    r->ring[r->head].length = (off_t)(end - start);
    r->head = (r->head + 1u) % TOTK_ROMFS_RECLAIM_SLOTS;
    pthread_mutex_unlock(&r->mu);
    if (evict.fd >= 0 && evict.length > 0) {
        (void)posix_fadvise(evict.fd, evict.offset, evict.length, POSIX_FADV_DONTNEED);
    }
#else
    (void)r; (void)fd; (void)offset; (void)length;
#endif
}
