#ifndef TOTK_VMA_COALESCE_H
#define TOTK_VMA_COALESCE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t start;
    uint64_t end; /* Exclusive byte offset */
} totk_vma_extent_t;

/* Sorts (insertion sort for small arrays, fast path when nearly sorted) and
 * coalesces overlapping or gap-adjacent dirty-page ranges within max_gap_bytes. */
static inline size_t totk_vma_coalesce_extents(totk_vma_extent_t *extents,
                                               size_t count,
                                               uint64_t max_gap_bytes) {
    if (!extents || count <= 1) return count;

    for (size_t i = 1; i < count; ++i) {
        totk_vma_extent_t key = extents[i];
        size_t j = i;
        while (j > 0 && (extents[j - 1].start > key.start ||
               (extents[j - 1].start == key.start && extents[j - 1].end > key.end))) {
            extents[j] = extents[j - 1];
            --j;
        }
        extents[j] = key;
    }

    size_t out = 0;
    for (size_t i = 1; i < count; ++i) {
        if (extents[i].start <= extents[out].end + max_gap_bytes) {
            if (extents[i].end > extents[out].end) {
                extents[out].end = extents[i].end;
            }
        } else {
            ++out;
            extents[out] = extents[i];
        }
    }
    return out + 1;
}

#endif /* TOTK_VMA_COALESCE_H */
