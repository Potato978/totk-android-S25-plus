/* Priority-ordered, offset-sorted seed.vkpack readahead helper.
 * Sorts packed warm shader spans by priority (title/menu 't' first, then world 'm', then others)
 * and physical file offset, coalescing nearby spans into sequential 2 MiB posix_fadvise
 * (POSIX_FADV_WILLNEED) windows before background warm reads begin. */
#pragma once
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct totk_seed_span {
    uint64_t offset;
    size_t size;
    uint8_t prio; /* 0 = title/menu ('t'), 1 = world ('m'), 2 = other */
} totk_seed_span;

static inline int totk_seed_prefetch_enabled(void) {
    const char *e = getenv("TOTK_SEED_PREFETCH");
    return !e || atoi(e) != 0;
}

static inline uint8_t totk_seed_name_prio(const char *name) {
    if (!name || !*name) return 2;
    /* Heuristic: title/menu shader tags or '_t' / '-t' / leading 't' before world 'm' */
    if (strstr(name, "_t.") || strstr(name, "-t.") || strstr(name, "title") || name[0] == 't') return 0;
    if (strstr(name, "_m.") || strstr(name, "-m.") || strstr(name, "world") || name[0] == 'm') return 1;
    return 2;
}

static inline int totk_seed_span_cmp(const void *a, const void *b) {
    const totk_seed_span *sa = (const totk_seed_span *)a;
    const totk_seed_span *sb = (const totk_seed_span *)b;
    if (sa->prio != sb->prio) return (int)sa->prio - (int)sb->prio;
    if (sa->offset < sb->offset) return -1;
    if (sa->offset > sb->offset) return 1;
    return 0;
}

static inline unsigned totk_seed_prefetch_issue(int fd, totk_seed_span *spans, size_t count) {
    if (fd < 0 || !spans || count == 0 || !totk_seed_prefetch_enabled()) return 0;
#if defined(POSIX_FADV_WILLNEED)
    qsort(spans, count, sizeof *spans, totk_seed_span_cmp);
    const uint64_t max_gap = 64u << 10;     /* coalesce spans within 64 KiB */
    const uint64_t max_win = 2u << 20;      /* cap each readahead window at 2 MiB */
    unsigned issued = 0;
    size_t i = 0;
    while (i < count) {
        uint8_t prio = spans[i].prio;
        uint64_t start = spans[i].offset;
        uint64_t end = start + (uint64_t)spans[i].size;
        size_t j = i + 1;
        while (j < count && spans[j].prio == prio) {
            uint64_t next_off = spans[j].offset;
            uint64_t next_end = next_off + (uint64_t)spans[j].size;
            if (next_off > end + max_gap) break;
            if (next_end > start + max_win) break;
            if (next_end > end) end = next_end;
            j++;
        }
        if (end > start) {
            (void)posix_fadvise(fd, (off_t)start, (off_t)(end - start), POSIX_FADV_WILLNEED);
            issued++;
        }
        i = j;
    }
    return issued;
#else
    (void)fd; (void)spans; (void)count;
    return 0;
#endif
}
