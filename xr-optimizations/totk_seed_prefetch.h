#ifndef TOTK_SEED_PREFETCH_H
#define TOTK_SEED_PREFETCH_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t offset;
    uint32_t size;
    uint8_t  priority; /* Higher value prefetched first (e.g., VS/FS > CS) */
} totk_seed_rec_t;

typedef struct {
    uint64_t offset;
    uint64_t length;
} totk_readahead_win_t;

/* Sorts seed.vkpack records by descending priority, then ascending file offset,
 * and coalesces nearby reads into sequential UFS 4.0 readahead windows. */
static inline size_t totk_seed_build_readahead(totk_seed_rec_t *recs,
                                               size_t count,
                                               uint64_t max_gap_bytes,
                                               uint64_t max_win_bytes,
                                               totk_readahead_win_t *out_wins,
                                               size_t max_out_wins) {
    if (!recs || !out_wins || count == 0 || max_out_wins == 0) return 0;

    for (size_t i = 1; i < count; ++i) {
        totk_seed_rec_t key = recs[i];
        size_t j = i;
        while (j > 0 && (recs[j - 1].priority < key.priority ||
               (recs[j - 1].priority == key.priority && recs[j - 1].offset > key.offset))) {
            recs[j] = recs[j - 1];
            --j;
        }
        recs[j] = key;
    }

    size_t w = 0;
    out_wins[0].offset = recs[0].offset;
    out_wins[0].length = recs[0].size;

    for (size_t i = 1; i < count; ++i) {
        uint64_t cur_end = out_wins[w].offset + out_wins[w].length;
        uint64_t rec_end = recs[i].offset + recs[i].size;
        uint64_t merged_len = (rec_end > cur_end ? rec_end : cur_end) - out_wins[w].offset;
        if (recs[i].offset >= out_wins[w].offset &&
            recs[i].offset <= cur_end + max_gap_bytes &&
            merged_len <= max_win_bytes) {
            out_wins[w].length = merged_len;
        } else if (w + 1 < max_out_wins) {
            ++w;
            out_wins[w].offset = recs[i].offset;
            out_wins[w].length = recs[i].size;
        } else {
            break;
        }
    }
    return w + 1;
}

#endif /* TOTK_SEED_PREFETCH_H */
