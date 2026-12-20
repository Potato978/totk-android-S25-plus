#ifndef TOTK_STAGING_RING_H
#define TOTK_STAGING_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TOTK_STAGING_MAX_INFLIGHT 16

typedef struct {
    uint64_t fence_seq;
    size_t   head_at_submit;
} totk_ring_ticket_t;

typedef struct {
    uint8_t *base_ptr;
    size_t   capacity;
    size_t   head, tail, bytes_in_use, peak_in_use;
    uint64_t alloc_count, overflow_count;
    totk_ring_ticket_t tickets[TOTK_STAGING_MAX_INFLIGHT];
    uint32_t ticket_head, ticket_tail;
} totk_staging_ring_t;

typedef struct {
    uint8_t *cpu_ptr;
    size_t   gpu_offset;
    size_t   size;
    bool     ok;
} totk_staging_alloc_t;

static inline size_t totk_align_up(size_t val, size_t align) {
    return (align <= 1) ? val : ((val + (align - 1u)) & ~(align - 1u));
}

static inline void totk_staging_ring_init(totk_staging_ring_t *r,
                                          uint8_t *mapped_base,
                                          size_t capacity_bytes) {
    *r = (totk_staging_ring_t){ .base_ptr = mapped_base, .capacity = capacity_bytes };
}

static inline totk_staging_alloc_t totk_staging_ring_alloc(totk_staging_ring_t *r,
                                                           size_t size,
                                                           size_t alignment) {
    totk_staging_alloc_t out = { NULL, 0, 0, false };
    if (size == 0 || size > r->capacity) { r->overflow_count++; return out; }
    if (alignment == 0) alignment = 1;

    size_t aligned_head = totk_align_up(r->head, alignment);
    if (aligned_head + size > r->capacity) {
        size_t waste = r->capacity - r->head;
        if (r->bytes_in_use + waste + size > r->capacity) { r->overflow_count++; return out; }
        r->bytes_in_use += waste + size;
        r->head = size;
        aligned_head = 0;
    } else {
        size_t pad = aligned_head - r->head;
        if (r->bytes_in_use + pad + size > r->capacity) { r->overflow_count++; return out; }
        r->bytes_in_use += pad + size;
        r->head = (aligned_head + size == r->capacity) ? 0 : (aligned_head + size);
    }
    if (r->bytes_in_use > r->peak_in_use) r->peak_in_use = r->bytes_in_use;
    r->alloc_count++;
    out.cpu_ptr = r->base_ptr ? (r->base_ptr + aligned_head) : NULL;
    out.gpu_offset = aligned_head;
    out.size = size;
    out.ok = true;
    return out;
}

static inline bool totk_staging_ring_mark_submit(totk_staging_ring_t *r, uint64_t fence_seq) {
    uint32_t next = (r->ticket_head + 1u) % TOTK_STAGING_MAX_INFLIGHT;
    if (next == r->ticket_tail) return false;
    r->tickets[r->ticket_head] = (totk_ring_ticket_t){ fence_seq, r->head };
    r->ticket_head = next;
    return true;
}

static inline void totk_staging_ring_retire(totk_staging_ring_t *r, uint64_t completed_fence_seq) {
    while (r->ticket_tail != r->ticket_head) {
        totk_ring_ticket_t t = r->tickets[r->ticket_tail];
        if (t.fence_seq > completed_fence_seq) break;
        size_t freed = (t.head_at_submit >= r->tail)
            ? (t.head_at_submit - r->tail)
            : ((r->capacity - r->tail) + t.head_at_submit);
        r->tail = t.head_at_submit;
        r->bytes_in_use = (freed >= r->bytes_in_use) ? 0 : (r->bytes_in_use - freed);
        r->ticket_tail = (r->ticket_tail + 1u) % TOTK_STAGING_MAX_INFLIGHT;
    }
}
#endif
