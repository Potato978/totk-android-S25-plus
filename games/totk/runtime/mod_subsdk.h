/* Native ARM64 exefs/subsdk[1-9] (exlaunch) plugin loader, in-memory rewriter,
 * MOD0 dynamic linker, and Horizon QueryMemory / MapProcessMemory / UnmapProcessMemory.
 *
 * Included by loader.c (and by standalone host unit tests with MOD_SUBSDK_HOST_TEST).
 * Zero effect when no subsdk[1-9] plugins are active. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define MOD_SUBSDK_MAX 9u
#define MOD_SUBSDK_FILE_MAX (16u << 20)
#define MOD_SUBSDK_IMG_MAX (64u << 20)
#define MOD_SUBSDK_MAX_ALIASES 2048u
#define MOD_SUBSDK_CUR_PROCESS 0xFFFF8001u
#define MOD_SUBSDK_RTLD_SIZE 0xC000u

/* Horizon memory states / permissions / results matching services.c and exlaunch. */
enum {
    MOD_ST_FREE = 0u,
    MOD_ST_CODE = 3u,
    MOD_ST_CODEDATA = 4u,
    MOD_ST_SHARED_CODE = 0xFu,
    MOD_ST_INACCESSIBLE = 0x10u
};
enum {
    MOD_PERM_NONE = 0u,
    MOD_PERM_R = 1u,
    MOD_PERM_RW = 3u,
    MOD_PERM_RX = 5u
};
#define MOD_R_OK 0u
#define MOD_R_INVALID_SIZE 0xca01u
#define MOD_R_INVALID_ADDRESS 0xcc01u
#define MOD_R_INVALID_STATE 0xd401u
#define MOD_R_INVALID_PERM 0xd801u
#define MOD_R_INVALID_HANDLE 0xe401u
#define MOD_R_LIMIT_REACHED 0x10801u

/* ---- little-endian helpers ---- */
static inline uint16_t subsdk_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t subsdk_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t subsdk_rd64(const uint8_t *p) {
    return (uint64_t)subsdk_rd32(p) | ((uint64_t)subsdk_rd32(p + 4) << 32);
}
static inline void subsdk_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline uint64_t subsdk_align_up(uint64_t v, uint64_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

/* ---- bounds-checked raw LZ4 block decompressor ---- */
static inline int mod_subsdk_lz4_decompress(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len) {
    size_t sp = 0, dp = 0;
    while (sp < src_len) {
        uint8_t tok = src[sp++];
        size_t lit = (size_t)(tok >> 4);
        if (lit == 15u) {
            for (;;) {
                if (sp >= src_len) return -1;
                uint8_t b = src[sp++];
                if (lit > dst_len - dp) return -1;
                lit += b;
                if (b != 255u) break;
            }
        }
        if (lit > src_len - sp || lit > dst_len - dp) return -1;
        if (lit) { memcpy(dst + dp, src + sp, lit); sp += lit; dp += lit; }
        if (sp == src_len) break;
        if (src_len - sp < 2u) return -1;
        size_t off = subsdk_rd16(src + sp);
        sp += 2u;
        if (!off || off > dp) return -1;
        size_t mlen = (size_t)(tok & 15u) + 4u;
        if ((tok & 15u) == 15u) {
            for (;;) {
                if (sp >= src_len) return -1;
                uint8_t b = src[sp++];
                if (mlen > dst_len - dp) return -1;
                mlen += b;
                if (b != 255u) break;
            }
        }
        if (mlen > dst_len - dp) return -1;
        for (size_t i = 0; i < mlen; i++) dst[dp + i] = dst[dp - off + i];
        dp += mlen;
    }
    return (sp == src_len && dp == dst_len) ? 0 : -1;
}

/* ---- NSO0 header parse & segment decompression ---- */
typedef struct {
    uint32_t flags;
    uint32_t text_file_off, text_mem_off, text_size, text_comp_size;
    uint32_t ro_file_off, ro_mem_off, ro_size, ro_comp_size;
    uint32_t data_file_off, data_mem_off, data_size, data_comp_size, bss_size;
    uint8_t build_id[32];
    uint64_t data_end;     /* 4 KiB aligned end of data + bss */
    uint64_t key_off;      /* 16 KiB aligned key page offset */
    uint64_t patch_off;    /* 16 KiB aligned patch area offset */
} SubsdkNsoHeader;

static inline int mod_subsdk_parse_nso(const uint8_t *buf, size_t len, SubsdkNsoHeader *h) {
    memset(h, 0, sizeof *h);
    if (!buf || len < 0x100u || memcmp(buf, "NSO0", 4) != 0) return -1;
    h->flags = subsdk_rd32(buf + 0x0c);
    h->text_file_off = subsdk_rd32(buf + 0x10);
    h->text_mem_off = subsdk_rd32(buf + 0x14);
    h->text_size = subsdk_rd32(buf + 0x18);
    h->ro_file_off = subsdk_rd32(buf + 0x20);
    h->ro_mem_off = subsdk_rd32(buf + 0x24);
    h->ro_size = subsdk_rd32(buf + 0x28);
    h->data_file_off = subsdk_rd32(buf + 0x30);
    h->data_mem_off = subsdk_rd32(buf + 0x34);
    h->data_size = subsdk_rd32(buf + 0x38);
    h->bss_size = subsdk_rd32(buf + 0x3c);
    memcpy(h->build_id, buf + 0x40, 32);
    h->text_comp_size = subsdk_rd32(buf + 0x60);
    h->ro_comp_size = subsdk_rd32(buf + 0x64);
    h->data_comp_size = subsdk_rd32(buf + 0x68);

    if (h->text_mem_off != 0 || h->text_size == 0) return -1;
    if ((h->ro_mem_off & 0xfffu) || (h->data_mem_off & 0xfffu)) return -1;
    uint64_t text_end_4k = subsdk_align_up(h->text_size, 0x1000u);
    uint64_t ro_end_4k = subsdk_align_up((uint64_t)h->ro_mem_off + h->ro_size, 0x1000u);
    if (h->ro_mem_off < text_end_4k || h->data_mem_off < ro_end_4k) return -1;
    uint64_t data_total = (uint64_t)h->data_size + (uint64_t)h->bss_size;
    if (data_total > MOD_SUBSDK_IMG_MAX || h->data_mem_off > MOD_SUBSDK_IMG_MAX - data_total) return -1;
    h->data_end = subsdk_align_up((uint64_t)h->data_mem_off + data_total, 0x1000u);
    h->key_off = subsdk_align_up(h->data_end, 0x4000u);
    h->patch_off = h->key_off + 0x4000u;
    if (h->patch_off > MOD_SUBSDK_IMG_MAX) return -1;

    uint32_t tc = (h->flags & 1u) ? h->text_comp_size : h->text_size;
    uint32_t rc = (h->flags & 2u) ? h->ro_comp_size : h->ro_size;
    uint32_t dc = (h->flags & 4u) ? h->data_comp_size : h->data_size;
    if ((uint64_t)h->text_file_off + tc > len) return -1;
    if ((uint64_t)h->ro_file_off + rc > len) return -1;
    if ((uint64_t)h->data_file_off + dc > len) return -1;
    return 0;
}

static inline int mod_subsdk_unpack_seg(const uint8_t *buf, uint32_t foff, uint32_t comp_sz,
                                        uint32_t uncomp_sz, int compressed, uint8_t *dst) {
    if (!uncomp_sz) return 0;
    if (!compressed) { memcpy(dst, buf + foff, uncomp_sz); return 0; }
    return mod_subsdk_lz4_decompress(buf + foff, comp_sz, dst, uncomp_sz);
}

/* ---- ARM64 instruction encoders matching rewrite.c byte-for-byte ---- */
static inline int64_t subsdk_floordiv(int64_t a, int64_t b) {
    int64_t q = a / b, r = a % b;
    return (r != 0 && ((r < 0) != (b < 0))) ? q - 1 : q;
}
static inline uint32_t subsdk_enc_b(uint64_t frm, uint64_t to, int *err) {
    int64_t off = (int64_t)(to - frm);
    if (off < -(1 << 27) || off >= (1 << 27) || (off & 3)) { *err = 1; return 0xD503201Fu; }
    return 0x14000000u | ((uint32_t)(off >> 2) & 0x3FFFFFFu);
}
static inline uint32_t subsdk_enc_pair(uint32_t op, int t, int t2, int n, int64_t off) {
    return op | (((uint32_t)subsdk_floordiv(off, 8) & 0x7Fu) << 15) | ((uint32_t)t2 << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t subsdk_enc_stur(int t, int n, int64_t off) {
    return 0xF8000000u | (((uint32_t)off & 0x1FFu) << 12) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t subsdk_enc_ldur(int t, int n, int64_t off) {
    return 0xF8400000u | (((uint32_t)off & 0x1FFu) << 12) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t subsdk_enc_ldrx(int t, int n, uint32_t imm12) {
    return 0xF9400000u | (imm12 << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t subsdk_enc_strx(int t, int n) {
    return 0xF9000000u | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t subsdk_enc_adrp(int d, uint64_t pc, uint64_t target, int *err) {
    int64_t imm = ((int64_t)(target & ~0xFFFull) - (int64_t)(pc & ~0xFFFull)) / 4096;
    if (imm < -(1 << 20) || imm >= (1 << 20)) { *err = 1; return 0xD503201Fu; }
    return 0x90000000u | (((uint32_t)imm & 3u) << 29) | (((uint32_t)(imm >> 2) & 0x7FFFFu) << 5) | (uint32_t)d;
}
static inline uint32_t subsdk_enc_addr(int d, int n, int m) {
    return 0x8B000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}

typedef struct {
    uint8_t *img;
    uint64_t text_size, key_off, patch_off, patch_cap;
    size_t np;          /* emitted 32-bit instructions in patch area */
    Gate *gates;
    unsigned ng, capg;
    unsigned n_svc, n_timer, n_sysreg;
    int darwin_tp;      /* 1 = Darwin TPIDRRO_EL0, 0 = Linux/Android *(TPIDR_EL0 + 16) */
    int err;
} SubsdkRw;

static inline uint64_t subsdk_rw_here(const SubsdkRw *R) { return R->patch_off + (uint64_t)R->np * 4u; }
static inline void subsdk_rw_emit(SubsdkRw *R, uint32_t w) {
    if ((uint64_t)(R->np + 1u) * 4u > R->patch_cap) { R->err = 1; return; }
    subsdk_wr32(R->img + R->patch_off + (uint64_t)R->np * 4u, w);
    R->np++;
}
static inline void subsdk_rw_host_tp(SubsdkRw *R, int reg) {
    if (reg < 0 || reg >= 31) { R->err = 1; return; }
    if (R->darwin_tp) {
        subsdk_rw_emit(R, 0xD53BD060u | (uint32_t)reg);
    } else {
        subsdk_rw_emit(R, 0xD53BD040u | (uint32_t)reg);
        subsdk_rw_emit(R, subsdk_enc_ldrx(reg, reg, 2u));
    }
}
static inline void subsdk_rw_slot_addr(SubsdkRw *R, int base, int key_reg, uint32_t key_idx) {
    subsdk_rw_emit(R, subsdk_enc_adrp(key_reg, subsdk_rw_here(R), R->key_off, &R->err));
    subsdk_rw_emit(R, subsdk_enc_ldrx(key_reg, key_reg, key_idx));
    subsdk_rw_emit(R, subsdk_enc_addr(base, base, key_reg));
}
static inline int mod_subsdk_is_special_insn(uint32_t w) {
    if ((w & 0xFFE0001Fu) == 0xD4000001u) return 1; /* SVC #imm16 */
    if ((w & 0xFFFFFFE0u) == 0xD53BE020u) return 2; /* MRS xN, CNTPCT_EL0 */
    if ((w & 0xFFFFFFE0u) == 0xD53BE040u) return 3; /* MRS xN, CNTVCT_EL0 */
    if ((w & 0xFFFFFFE0u) == 0xD53BD060u) return 4; /* MRS xN, TPIDRRO_EL0 */
    if ((w & 0xFFFFFFE0u) == 0xD53BD040u) return 5; /* MRS xN, TPIDR_EL0 */
    if ((w & 0xFFFFFFE0u) == 0xD51BD040u) return 6; /* MSR TPIDR_EL0, xN */
    return 0;
}
static inline size_t mod_subsdk_count_special(const uint8_t *text, uint64_t text_size) {
    size_t n = 0;
    for (uint64_t pc = 0; pc + 4u <= text_size; pc += 4u) {
        if (mod_subsdk_is_special_insn(subsdk_rd32(text + pc))) n++;
    }
    return n;
}
static inline int mod_subsdk_rewrite_text(SubsdkRw *R) {
    for (uint64_t pc = 0; pc + 4u <= R->text_size; pc += 4u) {
        uint32_t w = subsdk_rd32(R->img + pc);
        int kind = mod_subsdk_is_special_insn(w);
        if (!kind) continue;
        if (kind == 1 || kind == 2 || kind == 3) {
            unsigned timer = (kind != 1);
            unsigned arg = timer ? (w & 31u) : ((w >> 5) & 0xFFFFu);
            if (timer && arg == 31u) { subsdk_wr32(R->img + pc, 0xD503201Fu); continue; }
            if (timer && arg == 18u) { R->err = 1; return -1; }
            uint64_t start = subsdk_rw_here(R);
            subsdk_rw_emit(R, subsdk_enc_pair(0xA9800000u, 29, 30, 31, -16)); /* stp x29,x30,[sp,#-16]! */
            subsdk_rw_host_tp(R, 30);
            subsdk_rw_slot_addr(R, 30, 29, 3u);                               /* KGATE = 3 */
            subsdk_rw_emit(R, subsdk_enc_ldrx(30, 30, 0u));                   /* ldr x30,[x30] */
            subsdk_rw_emit(R, subsdk_enc_ldrx(29, 31, 0u));                   /* ldr x29,[sp] */
            subsdk_rw_emit(R, 0xD63F0000u | (30u << 5));                      /* blr x30 */
            uint64_t ret = subsdk_rw_here(R);
            subsdk_rw_emit(R, subsdk_enc_pair(0xA8C00000u, 29, 30, 31, 16));  /* ldp x29,x30,[sp],#16 */
            subsdk_rw_emit(R, subsdk_enc_b(subsdk_rw_here(R), pc + 4u, &R->err));
            subsdk_wr32(R->img + pc, subsdk_enc_b(pc, start, &R->err));
            if (R->ng == R->capg) {
                unsigned nc = R->capg ? R->capg * 2u : 64u;
                Gate *ng = realloc(R->gates, (size_t)nc * sizeof *ng);
                if (!ng) { R->err = 1; return -1; }
                R->gates = ng; R->capg = nc;
            }
            R->gates[R->ng++] = (Gate){.ret = ret, .original = pc, .timer = timer, .arg = arg};
            if (timer) R->n_timer++; else R->n_svc++;
        } else if (kind == 4 || kind == 5) {
            int rd = (int)(w & 31u);
            if (rd == 31) { subsdk_wr32(R->img + pc, 0xD503201Fu); continue; }
            int tmp = (rd != 16) ? 16 : 17;
            uint32_t key_idx = (kind == 4) ? 2u : 1u; /* KTLR=2 (TPIDRRO_EL0), KTLS=1 (TPIDR_EL0) */
            uint64_t start = subsdk_rw_here(R);
            subsdk_rw_emit(R, subsdk_enc_stur(tmp, 31, -16));
            subsdk_rw_host_tp(R, rd);
            subsdk_rw_slot_addr(R, rd, tmp, key_idx);
            subsdk_rw_emit(R, subsdk_enc_ldrx(rd, rd, 0u));
            subsdk_rw_emit(R, subsdk_enc_ldur(tmp, 31, -16));
            subsdk_rw_emit(R, subsdk_enc_b(subsdk_rw_here(R), pc + 4u, &R->err));
            subsdk_wr32(R->img + pc, subsdk_enc_b(pc, start, &R->err));
            R->n_sysreg++;
        } else if (kind == 6) {
            int rt = (int)(w & 31u);
            int T = (rt != 0) ? 0 : 1;
            int tmp = (16 != rt && 16 != T) ? 16 : 17;
            uint64_t start = subsdk_rw_here(R);
            subsdk_rw_emit(R, subsdk_enc_stur(T, 31, -16));
            subsdk_rw_emit(R, subsdk_enc_stur(tmp, 31, -24));
            subsdk_rw_host_tp(R, T);
            subsdk_rw_slot_addr(R, T, tmp, 1u); /* KTLS = 1 */
            subsdk_rw_emit(R, subsdk_enc_strx(rt, T));
            subsdk_rw_emit(R, subsdk_enc_ldur(tmp, 31, -24));
            subsdk_rw_emit(R, subsdk_enc_ldur(T, 31, -16));
            subsdk_rw_emit(R, subsdk_enc_b(subsdk_rw_here(R), pc + 4u, &R->err));
            subsdk_wr32(R->img + pc, subsdk_enc_b(pc, start, &R->err));
            R->n_sysreg++;
        }
        if (R->err) return -1;
    }
    return R->err ? -1 : 0;
}

/* ---- MOD0 / ELF dynamic metadata parser ---- */
typedef struct {
    uint64_t init, init_array, init_array_sz;
    uint64_t strtab, strsz, symtab, syment;
    uint64_t rela, relasz, relaent;
    uint64_t jmprel, pltrelsz;
    uint64_t elf_hash, gnu_hash;
    unsigned nsym;
} SubsdkDyn;

static inline int mod_subsdk_parse_mod0(const uint8_t *img, uint64_t img_end, SubsdkDyn *d) {
    memset(d, 0, sizeof *d);
    if (img_end < 0x10u) return -1;
    uint32_t mod0_off = subsdk_rd32(img + 4);
    if ((uint64_t)mod0_off + 0x1cu > img_end || memcmp(img + mod0_off, "MOD0", 4) != 0) return -1;
    int32_t dyn_rel = (int32_t)subsdk_rd32(img + mod0_off + 4);
    int64_t dyn_off = (int64_t)mod0_off + (int64_t)dyn_rel;
    if (dyn_off < 0 || (uint64_t)dyn_off + 16u > img_end) return -1;

    for (uint64_t p = (uint64_t)dyn_off; p + 16u <= img_end; p += 16u) {
        int64_t tag = (int64_t)subsdk_rd64(img + p);
        uint64_t val = subsdk_rd64(img + p + 8);
        if (tag == 0) break;
        switch (tag) {
        case 2: d->pltrelsz = val; break;
        case 4: d->elf_hash = val; break;
        case 5: d->strtab = val; break;
        case 6: d->symtab = val; break;
        case 7: d->rela = val; break;
        case 8: d->relasz = val; break;
        case 9: d->relaent = val; break;
        case 10: d->strsz = val; break;
        case 11: d->syment = val; break;
        case 12: d->init = val; break;
        case 23: d->jmprel = val; break;
        case 25: d->init_array = val; break;
        case 27: d->init_array_sz = val; break;
        case 0x6ffffef5LL: d->gnu_hash = val; break;
        default: break;
        }
    }
    if (!d->syment) d->syment = 24u;
    if (!d->relaent) d->relaent = 24u;
    if (d->syment != 24u || d->relaent != 24u) return -1;

    /* Determine symbol table count safely from DT_HASH or symtab..strtab gap. */
    if (d->symtab && d->strtab && d->symtab < img_end && d->strtab <= img_end) {
        uint64_t n = 0;
        if (d->elf_hash && d->elf_hash + 8u <= img_end) {
            n = subsdk_rd32(img + d->elf_hash + 4);
        } else if (d->strtab > d->symtab) {
            n = (d->strtab - d->symtab) / 24u;
        }
        uint64_t max_n = (img_end - d->symtab) / 24u;
        if (n > max_n) n = max_n;
        if (n > 65536u) n = 65536u;
        d->nsym = (unsigned)n;
    }
    return 0;
}

static inline int mod_subsdk_build_symbols(const uint8_t *img, uint64_t img_end, const SubsdkDyn *d,
                                           Symbol **out_syms, unsigned *out_nsym) {
    *out_syms = NULL; *out_nsym = 0;
    if (!d->nsym || !d->symtab || !d->strtab || !d->strsz) return 0;
    if (d->strtab + d->strsz > img_end || d->symtab + (uint64_t)d->nsym * 24u > img_end) return -1;
    Symbol *syms = calloc(d->nsym, sizeof *syms);
    if (!syms) return -1;
    for (unsigned i = 0; i < d->nsym; i++) {
        const uint8_t *e = img + d->symtab + (uint64_t)i * 24u;
        uint32_t st_name = subsdk_rd32(e);
        uint8_t st_info = e[4];
        uint16_t st_shndx = subsdk_rd16(e + 6);
        uint64_t st_value = subsdk_rd64(e + 8);
        uint64_t st_size = subsdk_rd64(e + 16);
        const char *name = (st_name < d->strsz) ? (const char *)(img + d->strtab + st_name) : "";
        /* Ensure string is NUL-terminated within strtab. */
        if (st_name < d->strsz && !memchr(name, 0, (size_t)(d->strsz - st_name))) name = "";
        syms[i] = (Symbol){
            .name = name,
            .value = st_value,
            .size = st_size,
            .defined = (st_shndx != 0),
            .binding = (unsigned)(st_info >> 4),
            .type = (unsigned)(st_info & 0xFu)
        };
    }
    *out_syms = syms;
    *out_nsym = d->nsym;
    return 0;
}

/* ---- Runtime state & Horizon QueryMemory / MapProcessMemory / UnmapProcessMemory ---- */
#ifndef MOD_SUBSDK_HOST_TEST

typedef struct {
    Module mod;
    char slot[16];
    char mod_id[48];
    char path[512];
    SubsdkNsoHeader hdr;
    SubsdkDyn dyn;
    uint8_t *file_bytes;
    size_t file_size;
    size_t patch_cap;
    Symbol *owned_syms;
    Gate *owned_gates;
} SubsdkPlugin;

typedef struct {
    uint64_t dst, src, size;
    uint8_t *snap;
    int live;
} SubsdkAlias;

/* Empty circular intrusive list head for nn::ro::detail::g_pAutoLoadList. */
typedef struct SubsdkAutoLoadList {
    struct SubsdkAutoLoadList *front, *back;
} SubsdkAutoLoadList;
static SubsdkAutoLoadList g_subsdk_autoload_head = { &g_subsdk_autoload_head, &g_subsdk_autoload_head };
static SubsdkAutoLoadList *g_subsdk_p_autoload_list = &g_subsdk_autoload_head;
static void *g_subsdk_lookup_fn_ptr = NULL;

static SubsdkPlugin subsdk_plugins[MOD_SUBSDK_MAX];
static unsigned subsdk_count = 0;
static uint8_t *subsdk_arena = NULL;
static size_t subsdk_arena_size = 0;
static uint64_t subsdk_rtld_base = 0;
static uint8_t *subsdk_pool_base = NULL;
static uint64_t subsdk_pool_size = 0;
static SubsdkAlias subsdk_aliases[MOD_SUBSDK_MAX_ALIASES];
static unsigned subsdk_nalias = 0;
static pthread_mutex_t subsdk_lock = PTHREAD_MUTEX_INITIALIZER;
static int subsdk_in_init = 0;
static size_t subsdk_host_ps = 0x1000u;

static uintptr_t subsdk_lookup_global_manual(const char *name) {
    if (!name || !*name) return 0;
    return (uintptr_t)runtime_symbol(name);
}

static void *subsdk_rtld_shim(const char *name) {
    if (!strcmp(name, "_ZN2nn2ro6detail15g_pAutoLoadListE")) return &g_subsdk_p_autoload_list;
    if (!strcmp(name, "_ZN2nn2ro6detail35g_LookupGlobalManualFunctionPointerE")) {
        if (!g_subsdk_lookup_fn_ptr)
            g_subsdk_lookup_fn_ptr = runtime_hle_wrap_named((void *)subsdk_lookup_global_manual,
                                                            "_ZN2nn2ro6detail35g_LookupGlobalManualFunctionPointerE");
        return &g_subsdk_lookup_fn_ptr;
    }
    return NULL;
}

unsigned runtime_subsdk_count(void) { return subsdk_count; }

static int subsdk_cmp_slot(const void *a, const void *b) {
    const SubsdkPlugin *pa = a, *pb = b;
    return strcmp(pa->slot, pb->slot);
}

static size_t subsdk_module_total_size(const SubsdkNsoHeader *h, const uint8_t *nso_bytes, size_t *out_patch_cap) {
    /* Decompress text briefly (or inspect uncompressed text) to count special insns accurately. */
    uint8_t *tmp = malloc(h->text_size);
    need(tmp != NULL, "subsdk text temp");
    need(mod_subsdk_unpack_seg(nso_bytes, h->text_file_off, h->text_comp_size,
                               h->text_size, (h->flags & 1u) != 0, tmp) == 0, "subsdk text decompress");
    size_t nspec = mod_subsdk_count_special(tmp, h->text_size);
    free(tmp);
    /* Each stub is at most 12 instructions (48 bytes); reserve at least 16 KiB. */
    size_t pcap = (size_t)subsdk_align_up((nspec + 4u) * 48u, 0x4000u);
    if (out_patch_cap) *out_patch_cap = pcap;
    return (size_t)(h->patch_off + pcap);
}

/* Discover subsdk[1-9] plugins from the active ModPlan (or optional TOTK_MOD_SUBSDKS env var).
 * Called once before map_module() in loader.c. */
static void mod_subsdk_prepare(void) {
    long ps = sysconf(_SC_PAGESIZE);
    subsdk_host_ps = (ps == 0x4000) ? 0x4000u : 0x1000u;
#if defined(TOTK_GAME_V143)
    ModPlan *plan = runtime_mods_plan();
    if (plan && !plan->vanilla && plan->nsubsdk) {
        for (size_t i = 0; i < plan->count && subsdk_count < MOD_SUBSDK_MAX; i++) {
            ModPlanItem *it = &plan->items[i];
            if (!it->subsdk) continue;
            uint8_t *bytes = NULL; size_t sz = 0;
            if (mods_read_fd(it->fd, MOD_SUBSDK_FILE_MAX, &bytes, &sz)) {
                ModError err = {0};
                mods_error(&err, "subsdk_io", it, "subsdk plugin missing, changed, or exceeds 16 MiB");
                runtime_mods_fail(&err);
            }
            char hex[65]; host_sha256_hex(bytes, sz, hex);
            if (strcmp(hex, it->digest)) {
                free(bytes);
                ModError err = {0};
                mods_error(&err, "subsdk_digest", it, "subsdk plugin digest changed");
                runtime_mods_fail(&err);
            }
            SubsdkPlugin *sp = &subsdk_plugins[subsdk_count];
            memset(sp, 0, sizeof *sp);
            if (mod_subsdk_parse_nso(bytes, sz, &sp->hdr)) {
                free(bytes);
                ModError err = {0};
                mods_error(&err, "subsdk_format", it, "invalid NSO0 subsdk plugin");
                runtime_mods_fail(&err);
            }
            snprintf(sp->slot, sizeof sp->slot, "%s", it->slot);
            snprintf(sp->mod_id, sizeof sp->mod_id, "%s", it->id);
            snprintf(sp->path, sizeof sp->path, "%s", it->path);
            sp->file_bytes = bytes;
            sp->file_size = sz;
            sp->mod.name = sp->slot;
            sp->mod.text_end = sp->hdr.text_size;
            sp->mod.ro_off = sp->hdr.ro_mem_off;
            sp->mod.data_off = sp->hdr.data_mem_off;
            sp->mod.key_off = sp->hdr.key_off;
            sp->mod.patch_off = sp->hdr.patch_off;
            sp->mod.size = subsdk_module_total_size(&sp->hdr, bytes, &sp->patch_cap);
            sp->mod.file_size = sp->mod.size;
            subsdk_count++;
            close(it->fd); it->fd = -1;
        }
    }
    /* Optional developer override: colon-separated paths when no managed plan is active. */
    if (!subsdk_count && (!plan || (!plan->vanilla && !plan->managed))) {
        const char *env = getenv("TOTK_MOD_SUBSDKS");
        if (env && *env && strcmp(env, "0")) {
            char *dup = strdup(env);
            if (dup) {
                for (char *tok = dup, *next; tok && *tok && subsdk_count < MOD_SUBSDK_MAX; tok = next) {
                    next = strchr(tok, ':'); if (next) *next++ = 0;
                    if (!*tok) continue;
                    int fd = open(tok, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                    if (fd < 0) runtime_fail("TOTK_MOD_SUBSDKS: cannot open plugin");
                    uint8_t *bytes = NULL; size_t sz = 0;
                    if (mods_read_fd(fd, MOD_SUBSDK_FILE_MAX, &bytes, &sz)) { close(fd); runtime_fail("TOTK_MOD_SUBSDKS: unreadable plugin"); }
                    close(fd);
                    const char *base_name = strrchr(tok, '/'); base_name = base_name ? base_name + 1 : tok;
                    SubsdkPlugin *sp = &subsdk_plugins[subsdk_count];
                    memset(sp, 0, sizeof *sp);
                    need(mod_subsdk_parse_nso(bytes, sz, &sp->hdr) == 0, "TOTK_MOD_SUBSDKS: invalid NSO0");
                    snprintf(sp->slot, sizeof sp->slot, "%s", base_name);
                    snprintf(sp->path, sizeof sp->path, "%s", tok);
                    sp->file_bytes = bytes; sp->file_size = sz;
                    sp->mod.name = sp->slot;
                    sp->mod.text_end = sp->hdr.text_size;
                    sp->mod.ro_off = sp->hdr.ro_mem_off;
                    sp->mod.data_off = sp->hdr.data_mem_off;
                    sp->mod.key_off = sp->hdr.key_off;
                    sp->mod.patch_off = sp->hdr.patch_off;
                    sp->mod.size = subsdk_module_total_size(&sp->hdr, bytes, &sp->patch_cap);
                    sp->mod.file_size = sp->mod.size;
                    subsdk_count++;
                }
                free(dup);
            }
        }
    }
#endif
    if (subsdk_count > 1u) qsort(subsdk_plugins, subsdk_count, sizeof subsdk_plugins[0], subsdk_cmp_slot);
}

/* Reserve a single contiguous ascending virtual arena for:
 *   [rtld (48 KiB)] [guard] [main] [guard] [subsdk0] [guard] [subsdk1..N] [guard] [sdk] [guard]
 * Guarantees exact Switch module order (rtld < main < subsdk0 < subsdk1..9 < sdk) and
 * keeps every subsdk within ±80 MiB of main's .text (well inside ARM64 B/BL ±128 MiB reach). */
static void mod_subsdk_reserve_arena(Module *core_mods, unsigned ncore) {
    if (!subsdk_count) return;
    size_t guard = 0x4000u;
    size_t total = MOD_SUBSDK_RTLD_SIZE + guard;
    for (unsigned i = 0; i < ncore; i++) {
        size_t msz = page_up(core_mods[i].file_size) + (!strcmp(core_mods[i].name, "main") ? 0x4000u : 0u);
        total += msz + guard;
    }
    for (unsigned i = 0; i < subsdk_count; i++) total += subsdk_plugins[i].mod.size + guard;

    subsdk_arena = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    need(subsdk_arena != MAP_FAILED, "subsdk contiguous module arena");
    subsdk_arena_size = total;

    size_t cur = 0;
    subsdk_rtld_base = (uintptr_t)(subsdk_arena + cur);
    {
        /* Populate synthetic rtld image (16 KiB RX text + 16 KiB R rodata + 16 KiB RW data)
         * with a valid NSO0 MOD0 header and ModuleName("rtld") so exlaunch FindModules() can
         * inspect rtld+4 (MOD0 offset) and rodata+0 (ModuleName) without faulting on PROT_NONE. */
        uint8_t *rtld = (uint8_t *)(uintptr_t)subsdk_rtld_base;
        need(runtime_mprotect(rtld, MOD_SUBSDK_RTLD_SIZE, PROT_READ | PROT_WRITE, NVN_DIRTY_MP_MODULE) == 0,
             "subsdk synthetic rtld RW");
        memset(rtld, 0, MOD_SUBSDK_RTLD_SIZE);
        subsdk_wr32(rtld + 0x00u, 0x14000002u);           /* b +8 */
        subsdk_wr32(rtld + 0x04u, 0x00000100u);           /* mod0_offset = 0x100 */
        subsdk_wr32(rtld + 0x08u, 0xd65f03c0u);           /* ret */
        subsdk_wr32(rtld + 0x100u, 0x30444f4du);          /* "MOD0" */
        subsdk_wr32(rtld + 0x104u, 0x00004040u - 0x100u); /* dynamic_offset -> rodata+0x40 (DT_NULL) */
        subsdk_wr32(rtld + 0x108u, 0x00008000u - 0x100u); /* bss_start_offset */
        subsdk_wr32(rtld + 0x10cu, 0x0000c000u - 0x100u); /* bss_end_offset */
        subsdk_wr32(rtld + 0x110u, 0u);                   /* eh_frame_hdr_start */
        subsdk_wr32(rtld + 0x114u, 0u);                   /* eh_frame_hdr_end */
        subsdk_wr32(rtld + 0x118u, 0x00008000u - 0x100u); /* runtime_module_offset */
        subsdk_wr32(rtld + 0x4000u, 0u);                  /* ModuleName.pad */
        subsdk_wr32(rtld + 0x4004u, 4u);                  /* ModuleName.len */
        memcpy(rtld + 0x4008u, "rtld", 5u);               /* ModuleName.name */
        __builtin___clear_cache((char *)rtld, (char *)(rtld + 0x4000u));
        need(runtime_mprotect(rtld, 0x4000u, PROT_READ | PROT_EXEC, NVN_DIRTY_MP_MODULE) == 0, "subsdk rtld RX");
        need(runtime_mprotect(rtld + 0x4000u, 0x4000u, PROT_READ, NVN_DIRTY_MP_MODULE) == 0, "subsdk rtld R");
    }
    cur += MOD_SUBSDK_RTLD_SIZE + guard;

    /* Core modules order: 0=main, 1=subsdk0, then plugins, then 2=sdk. */
    for (unsigned i = 0; i < ncore && i < 2u; i++) {
        size_t msz = page_up(core_mods[i].file_size) + (!strcmp(core_mods[i].name, "main") ? 0x4000u : 0u);
        core_mods[i].base = subsdk_arena + cur;
        cur += msz + guard;
    }
    for (unsigned i = 0; i < subsdk_count; i++) {
        subsdk_plugins[i].mod.base = subsdk_arena + cur;
        cur += subsdk_plugins[i].mod.size + guard;
    }
    for (unsigned i = 2u; i < ncore; i++) {
        size_t msz = page_up(core_mods[i].file_size) + (!strcmp(core_mods[i].name, "main") ? 0x4000u : 0u);
        core_mods[i].base = subsdk_arena + cur;
        cur += msz + guard;
    }
    need(cur == total, "subsdk arena layout accounting");

    /* Reserve a large PROT_NONE|MAP_NORESERVE alias pool INSIDE the guest Aslr region
     * [0x2000000000, 0x8000000000) (above Alias 0x2180000000..0x3180000000, below Android
     * libraries at ~0x7300000000) so exlaunch RwPages::RwPages() finds Free pages via svcQueryMemory. */
    static const uint64_t pool_hints[] = { 0x3200000000ULL, 0x4000000000ULL, 0x5000000000ULL, 0x6000000000ULL };
    static const uint64_t pool_tries[] = {
        256ULL << 30, 192ULL << 30, 128ULL << 30, 64ULL << 30, 32ULL << 30, 16ULL << 30, 4ULL << 30, 1ULL << 30, 256ULL << 20
    };
    for (size_t t = 0; t < sizeof(pool_tries) / sizeof(pool_tries[0]) && !subsdk_pool_base; t++) {
        for (size_t h = 0; h < sizeof(pool_hints) / sizeof(pool_hints[0]); h++) {
            uint64_t hint = pool_hints[h], sz = pool_tries[t];
            if (hint + sz > 0x7200000000ULL) continue;
            void *p = mmap((void *)(uintptr_t)hint, (size_t)sz, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            if (p != MAP_FAILED) {
                uint64_t a = (uintptr_t)p;
                if (a >= 0x2000000000ULL && a + sz <= 0x8000000000ULL) {
                    subsdk_pool_base = p;
                    subsdk_pool_size = sz;
                    break;
                }
                munmap(p, (size_t)sz);
            }
        }
    }
    if (!subsdk_pool_base) {
        void *p = mmap(NULL, 64ULL << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p != MAP_FAILED) { subsdk_pool_base = p; subsdk_pool_size = 64ULL << 20; }
    }
    need(subsdk_pool_base != NULL, "subsdk alias pool reservation");
    fprintf(stderr, "[mods] subsdk arena=%p size=%#zx rtld=%#llx alias_pool=%p (%llu MiB) plugins=%u\n",
            subsdk_arena, subsdk_arena_size, (unsigned long long)subsdk_rtld_base,
            subsdk_pool_base, (unsigned long long)(subsdk_pool_size >> 20), subsdk_count);
}

/* Unpack, rewrite, and parse symbols for all subsdk plugins into their reserved arena slots. */
static void mod_subsdk_load_all(void) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        SubsdkPlugin *sp = &subsdk_plugins[i];
        Module *m = &sp->mod;
        need(runtime_mprotect(m->base, m->size, PROT_READ | PROT_WRITE, NVN_DIRTY_MP_MODULE) == 0, "subsdk RW map");
        need(mod_subsdk_unpack_seg(sp->file_bytes, sp->hdr.text_file_off, sp->hdr.text_comp_size,
                                   sp->hdr.text_size, (sp->hdr.flags & 1u) != 0, m->base + sp->hdr.text_mem_off) == 0,
             "subsdk unpack text");
        need(mod_subsdk_unpack_seg(sp->file_bytes, sp->hdr.ro_file_off, sp->hdr.ro_comp_size,
                                   sp->hdr.ro_size, (sp->hdr.flags & 2u) != 0, m->base + sp->hdr.ro_mem_off) == 0,
             "subsdk unpack rodata");
        need(mod_subsdk_unpack_seg(sp->file_bytes, sp->hdr.data_file_off, sp->hdr.data_comp_size,
                                   sp->hdr.data_size, (sp->hdr.flags & 4u) != 0, m->base + sp->hdr.data_mem_off) == 0,
             "subsdk unpack data");
        free(sp->file_bytes); sp->file_bytes = NULL;

        /* Rewrite SVC / CNTPCT / CNTVCT / TPIDRRO_EL0 / TPIDR_EL0 into patch_off stubs. */
        SubsdkRw rw = {
            .img = m->base, .text_size = sp->hdr.text_size,
            .key_off = m->key_off, .patch_off = m->patch_off, .patch_cap = sp->patch_cap,
#if defined(__APPLE__)
            .darwin_tp = 1,
#else
            .darwin_tp = 0,
#endif
        };
        need(mod_subsdk_rewrite_text(&rw) == 0, "subsdk ARM64 rewrite");
        sp->owned_gates = rw.gates;
        m->gates = rw.gates;
        m->ngate = rw.ng;

        /* Populate key page identically to loader.c map_module(). */
        uint64_t *key = (uint64_t *)(void *)(m->base + m->key_off);
#if defined(__APPLE__)
        for (unsigned k = 0; k < 8u; k++) key[k] = (uint64_t)runtime_keys[k] * 8u;
#else
        for (unsigned k = 0; k < 8u; k++) key[k] = runtime_slot_off[k];
#endif

        /* Parse MOD0 + ELF dynamic tables & build symbol hash table for cross-module lookup. */
        need(mod_subsdk_parse_mod0(m->base, sp->hdr.data_end, &sp->dyn) == 0, "subsdk MOD0 parse");
        need(mod_subsdk_build_symbols(m->base, sp->hdr.data_end, &sp->dyn, &sp->owned_syms, &m->nsym) == 0,
             "subsdk symtab parse");
        m->symbols = sp->owned_syms;
        m->init = sp->dyn.init;
        m->init_array = sp->dyn.init_array;
        m->init_size = sp->dyn.init_array_sz;
        if (m->nsym) make_hash(m);

        fprintf(stderr, "[mods] loaded %s at %p size=%#zx text=%#x ro=%#x+%#x data=%#x+%#x bss=%#x "
                "svc=%u timer=%u sysreg=%u gates=%u syms=%u init=%#llx\n",
                sp->slot, m->base, m->size, sp->hdr.text_size, sp->hdr.ro_mem_off, sp->hdr.ro_size,
                sp->hdr.data_mem_off, sp->hdr.data_size, sp->hdr.bss_size,
                rw.n_svc, rw.n_timer, rw.n_sysreg, m->ngate, m->nsym, (unsigned long long)m->init);
    }
}

static void mod_subsdk_apply_rela_table(SubsdkPlugin *sp, uint64_t off, uint64_t sz) {
    if (!off || !sz) return;
    Module *m = &sp->mod;
    need(off + sz <= sp->hdr.data_end && (sz % 24u) == 0, "subsdk rela bounds");
    for (uint64_t p = off; p < off + sz; p += 24u) {
        uint64_t r_off = subsdk_rd64(m->base + p);
        uint64_t r_info = subsdk_rd64(m->base + p + 8);
        int64_t r_add = (int64_t)subsdk_rd64(m->base + p + 16);
        uint32_t kind = (uint32_t)(r_info & 0xFFFFFFFFu);
        uint32_t sym_idx = (uint32_t)(r_info >> 32);
        need(r_off + 8u <= sp->hdr.data_end, "subsdk reloc target bounds");
        uintptr_t v = 0;
        if (kind == 1027u) { /* R_AARCH64_RELATIVE */
            v = (uintptr_t)m->base + (uintptr_t)r_add;
            m->relative++;
        } else if (kind == 257u || kind == 1025u || kind == 1026u) {
            need(sym_idx < m->nsym, "subsdk reloc sym index");
            const Symbol *s = &m->symbols[sym_idx];
            void *pfn = runtime_override(s->name);
            if (pfn) pfn = runtime_hle_wrap_named(pfn, s->name);
            if (!pfn) pfn = s->defined ? (s->value < sp->hdr.data_end ? m->base + s->value : NULL) : runtime_symbol(s->name);
            if (!pfn) pfn = subsdk_rtld_shim(s->name);
            if (!pfn && s->binding != 2u) {
                fprintf(stderr, "[mods] %s unresolved strong symbol: %s\n", sp->slot, s->name);
                runtime_fail("subsdk strong import unresolved");
            }
            if (!pfn) m->weak++;
            if (pfn && !s->defined) m->cross++;
            v = (uintptr_t)pfn + (uintptr_t)(kind == 1026u ? 0 : r_add);
            m->symbolic++;
        } else if (kind == 0u) {
            continue;
        } else {
            fprintf(stderr, "[mods] %s unsupported reloc kind %u at %#llx\n", sp->slot, kind, (unsigned long long)r_off);
            runtime_fail("subsdk unsupported relocation kind");
        }
        memcpy(m->base + r_off, &v, 8);
    }
}

static void mod_subsdk_relocate_all(void) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        SubsdkPlugin *sp = &subsdk_plugins[i];
        mod_subsdk_apply_rela_table(sp, sp->dyn.rela, sp->dyn.relasz);
        mod_subsdk_apply_rela_table(sp, sp->dyn.jmprel, sp->dyn.pltrelsz);
        fprintf(stderr, "[mods] relocated %s: relative=%u symbolic=%u cross=%u weak=%u\n",
                sp->slot, sp->mod.relative, sp->mod.symbolic, sp->mod.cross, sp->mod.weak);
    }
}

static int subsdk_page_prot(const SubsdkPlugin *sp, uint64_t off) {
    if (off < sp->hdr.ro_mem_off) return PROT_READ | PROT_EXEC;
    if (off < sp->hdr.data_mem_off) return PROT_READ;
    if (off < sp->mod.key_off) return PROT_READ | PROT_WRITE;
    if (off < sp->mod.patch_off) return PROT_READ;
    return PROT_READ | PROT_EXEC;
}

static void mod_subsdk_seal_all(void) {
    size_t ps = subsdk_host_ps;
    for (unsigned i = 0; i < subsdk_count; i++) {
        SubsdkPlugin *sp = &subsdk_plugins[i];
        Module *m = &sp->mod;
        for (uint64_t p = 0; p < m->size; p += ps) {
            int prot = 0;
            for (uint64_t sub = 0; sub < ps && p + sub < m->size; sub += 0x1000u)
                prot |= subsdk_page_prot(sp, p + sub);
            /* Never leave a page RWX if a 16 KiB host page straddles rodata/text or rodata/data. */
            if ((prot & PROT_EXEC) && (prot & PROT_WRITE)) prot = PROT_READ | PROT_EXEC;
            need(runtime_mprotect(m->base + p, ps, prot, NVN_DIRTY_MP_MODULE) == 0, "subsdk seal mprotect");
        }
        host_icache_flush(m->base, subsdk_align_up(sp->hdr.text_size, ps));
        host_icache_flush(m->base + m->patch_off, m->size - m->patch_off);
    }
}

/* ---- Lookup helpers called by loader.c ---- */
static void *mod_subsdk_lookup_symbol(const char *name) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        if (!m->hash || !m->nsym) continue;
        void *p = module_symbol(m, name);
        if (p) return p;
    }
    return NULL;
}

static uint8_t *mod_subsdk_module_base(const char *name) {
    for (unsigned i = 0; i < subsdk_count; i++)
        if (!strcmp(subsdk_plugins[i].slot, name)) return subsdk_plugins[i].mod.base;
    return NULL;
}

static int mod_subsdk_dispatch(uint64_t ret, uint64_t *regs) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        uintptr_t b = (uintptr_t)m->base;
        if (!b || ret < b || ret >= b + m->size) continue;
        unsigned lo = 0, hi = m->ngate;
        while (lo < hi) {
            unsigned mid = lo + (hi - lo) / 2u;
            if (b + m->gates[mid].ret < ret) lo = mid + 1u; else hi = mid;
        }
        if (lo == m->ngate || b + m->gates[lo].ret != ret) continue;
        const Gate *g = &m->gates[lo];
        if (g->timer) {
            need(g->arg < 31u && g->arg != 18u, "subsdk timer target register");
            regs[g->arg] = guest_clock_ns_to_ticks(runtime_now_ns());
            __atomic_fetch_add(&timer_calls, 1, __ATOMIC_RELAXED);
            return 1;
        }
        __atomic_fetch_add(&svc_calls, 1, __ATOMIC_RELAXED);
        runtime_svc(g->arg, regs, m->name, g->original);
        return 1;
    }
    return 0;
}

static int mod_subsdk_describe_address(uint64_t a, char *out, size_t n) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        if (a >= (uintptr_t)m->base && a < (uintptr_t)m->base + m->size) {
            snprintf(out, n, "%s+0x%llx", m->name, (unsigned long long)(a - (uintptr_t)m->base));
            return 1;
        }
    }
    return 0;
}

static int mod_subsdk_trace_caller(uint64_t lr) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        if (lr >= (uintptr_t)m->base && lr < (uintptr_t)m->base + m->size) {
            fprintf(stderr, "[totk] caller %s+0x%llx\n", m->name, (unsigned long long)(lr - (uintptr_t)m->base));
            return 1;
        }
    }
    return 0;
}

static int mod_subsdk_guest_code_pc(uint64_t a) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        uint64_t b = (uintptr_t)m->base;
        if (b && a >= b && a - b < m->text_end) return 1;
    }
    return 0;
}

static int mod_subsdk_module_offset(uint64_t pc, const char **name, uint64_t *off) {
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        if (pc >= (uintptr_t)m->base && pc < (uintptr_t)m->base + m->size) {
            *name = m->name; *off = pc - (uintptr_t)m->base; return 1;
        }
    }
    return 0;
}

static uint64_t mod_subsdk_image_bytes(void) {
    uint64_t total = 0;
    for (unsigned i = 0; i < subsdk_count; i++) total += subsdk_plugins[i].mod.key_off;
    return total;
}

/* ---- Commit modified words from an alias back to its source module + flush I-cache ---- */
static int subsdk_find_source_prot(uint64_t addr) {
    for (unsigned i = 0; i < NM; i++) {
        Module *m = &modules[i];
        uint64_t b = (uintptr_t)m->base;
        if (addr >= b && addr < b + m->size) return (int)expected_protection(m, addr - b);
    }
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        uint64_t b = (uintptr_t)m->base;
        if (addr >= b && addr < b + m->size) return subsdk_page_prot(&subsdk_plugins[i], addr - b);
    }
    return -1;
}

static int subsdk_valid_source_range(uint64_t src, uint64_t size) {
    for (unsigned i = 0; i < NM; i++) {
        Module *m = &modules[i];
        uint64_t b = (uintptr_t)m->base;
        if (src >= b && src - b <= m->key_off && size <= m->key_off - (src - b)) return 1;
    }
    for (unsigned i = 0; i < subsdk_count; i++) {
        Module *m = &subsdk_plugins[i].mod;
        uint64_t b = (uintptr_t)m->base;
        if (src >= b && src - b <= m->key_off && size <= m->key_off - (src - b)) return 1;
    }
    return 0;
}

static unsigned subsdk_commit_alias_locked(SubsdkAlias *al) {
    if (!al->live || !al->snap) return 0;
    size_t ps = subsdk_host_ps;
    unsigned patched = 0;
    const uint32_t *cur = (const uint32_t *)(uintptr_t)al->dst;
    const uint32_t *old = (const uint32_t *)al->snap;
    size_t nwords = (size_t)(al->size / 4u);
    for (size_t i = 0; i < nwords; i++) if (cur[i] != old[i]) { patched = 1; break; }
    if (!patched) return 0;

    uint64_t lo = al->src & ~(uint64_t)(ps - 1u);
    uint64_t hi = subsdk_align_up(al->src + al->size, ps);
    if (runtime_mprotect((void *)(uintptr_t)lo, (size_t)(hi - lo), PROT_READ | PROT_WRITE, NVN_DIRTY_MP_MODULE) != 0)
        runtime_fail("subsdk commit mprotect RW");

    patched = 0;
    uint32_t *dst_words = (uint32_t *)(uintptr_t)al->src;
    for (size_t i = 0; i < nwords; i++) {
        if (cur[i] != old[i]) {
            dst_words[i] = cur[i];
            ((uint32_t *)al->snap)[i] = cur[i];
            patched++;
        }
    }
    for (uint64_t p = lo; p < hi; p += ps) {
        int prot = 0;
        for (uint64_t sub = 0; sub < ps; sub += 0x1000u) {
            int sp = subsdk_find_source_prot(p + sub);
            if (sp >= 0) prot |= sp;
        }
        if ((prot & PROT_EXEC) && (prot & PROT_WRITE)) prot = PROT_READ | PROT_EXEC;
        if (!prot) prot = PROT_READ;
        if (runtime_mprotect((void *)(uintptr_t)p, ps, prot, NVN_DIRTY_MP_MODULE) != 0)
            runtime_fail("subsdk commit mprotect restore");
    }
    host_icache_flush((void *)(uintptr_t)lo, (size_t)(hi - lo));
    return patched;
}

uint64_t runtime_subsdk_map_process_memory(uint64_t dst, uint32_t proc, uint64_t src, uint64_t size) {
    if (proc != MOD_SUBSDK_CUR_PROCESS) return MOD_R_INVALID_HANDLE;
    if ((dst & 0xfffu) || (src & 0xfffu)) return MOD_R_INVALID_ADDRESS;
    if (!size || (size & 0xfffu)) return MOD_R_INVALID_SIZE;
    if (!subsdk_pool_base || dst < (uintptr_t)subsdk_pool_base ||
        dst - (uintptr_t)subsdk_pool_base > subsdk_pool_size ||
        size > subsdk_pool_size - (dst - (uintptr_t)subsdk_pool_base)) return MOD_R_INVALID_ADDRESS;
    if (!subsdk_valid_source_range(src, size)) return MOD_R_INVALID_STATE;

    pthread_mutex_lock(&subsdk_lock);
    for (unsigned i = 0; i < subsdk_nalias; i++) {
        if (!subsdk_aliases[i].live) continue;
        uint64_t a0 = subsdk_aliases[i].dst, a1 = a0 + subsdk_aliases[i].size;
        if (dst < a1 && dst + size > a0) { pthread_mutex_unlock(&subsdk_lock); return MOD_R_INVALID_STATE; }
    }
    int slot = -1;
    for (unsigned i = 0; i < subsdk_nalias; i++) if (!subsdk_aliases[i].live) { slot = (int)i; break; }
    if (slot < 0) {
        if (subsdk_nalias >= MOD_SUBSDK_MAX_ALIASES) { pthread_mutex_unlock(&subsdk_lock); return MOD_R_LIMIT_REACHED; }
        slot = (int)subsdk_nalias++;
    }
    size_t ps = subsdk_host_ps;
    uint64_t lo = dst & ~(uint64_t)(ps - 1u);
    uint64_t hi = subsdk_align_up(dst + size, ps);
    if (runtime_mprotect((void *)(uintptr_t)lo, (size_t)(hi - lo), PROT_READ | PROT_WRITE, NVN_DIRTY_MP_MODULE) != 0) {
        pthread_mutex_unlock(&subsdk_lock);
        return MOD_R_INVALID_STATE;
    }
    uint8_t *snap = malloc((size_t)size);
    if (!snap) { pthread_mutex_unlock(&subsdk_lock); return MOD_R_LIMIT_REACHED; }
    memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, (size_t)size);
    memcpy(snap, (const void *)(uintptr_t)src, (size_t)size);
    subsdk_aliases[slot] = (SubsdkAlias){ .dst = dst, .src = src, .size = size, .snap = snap, .live = 1 };
    pthread_mutex_unlock(&subsdk_lock);
    return MOD_R_OK;
}

uint64_t runtime_subsdk_unmap_process_memory(uint64_t dst, uint32_t proc, uint64_t src, uint64_t size) {
    if (proc != MOD_SUBSDK_CUR_PROCESS) return MOD_R_INVALID_HANDLE;
    if ((dst & 0xfffu) || (src & 0xfffu)) return MOD_R_INVALID_ADDRESS;
    if (!size || (size & 0xfffu)) return MOD_R_INVALID_SIZE;

    pthread_mutex_lock(&subsdk_lock);
    SubsdkAlias *al = NULL;
    for (unsigned i = 0; i < subsdk_nalias; i++) {
        if (subsdk_aliases[i].live && subsdk_aliases[i].dst == dst &&
            subsdk_aliases[i].src == src && subsdk_aliases[i].size == size) {
            al = &subsdk_aliases[i]; break;
        }
    }
    if (!al) { pthread_mutex_unlock(&subsdk_lock); return MOD_R_INVALID_STATE; }

    subsdk_commit_alias_locked(al);
    free(al->snap);
    al->snap = NULL;
    al->live = 0;

    /* Return any completely unused host pages in alias_pool back to PROT_NONE. */
    size_t ps = subsdk_host_ps;
    uint64_t lo = dst & ~(uint64_t)(ps - 1u);
    uint64_t hi = subsdk_align_up(dst + size, ps);
    for (uint64_t p = lo; p < hi; p += ps) {
        int used = 0;
        for (unsigned i = 0; i < subsdk_nalias; i++) {
            if (!subsdk_aliases[i].live) continue;
            if (p < subsdk_aliases[i].dst + subsdk_aliases[i].size && p + ps > subsdk_aliases[i].dst) { used = 1; break; }
        }
        if (!used) runtime_mprotect((void *)(uintptr_t)p, ps, PROT_NONE, NVN_DIRTY_MP_MODULE);
    }
    pthread_mutex_unlock(&subsdk_lock);
    return MOD_R_OK;
}

uint64_t runtime_subsdk_set_process_memory_permission(uint32_t proc, uint64_t addr, uint64_t size, unsigned perm) {
    if (proc != MOD_SUBSDK_CUR_PROCESS) return MOD_R_INVALID_HANDLE;
    if (addr & 0xfffu) return MOD_R_INVALID_ADDRESS;
    if (!size || (size & 0xfffu)) return MOD_R_INVALID_SIZE;
    if (perm != 0u && perm != 1u && perm != 3u && perm != 5u) return MOD_R_INVALID_PERM;
    if (!subsdk_valid_source_range(addr, size)) return MOD_R_INVALID_STATE;
    /* Delegate data permissions to runtime_module_permission when possible; otherwise accept safely. */
    if (perm == 0u || perm == 1u || perm == 3u) {
        uint64_t r = runtime_module_permission(addr, size, perm);
        if (r == 0) return 0;
    }
    return MOD_R_OK;
}

/* ---- QueryMemory view for exlaunch (rtld -> main -> subsdk0 -> subsdk1..9 -> sdk + alias_pool) ---- */
static void subsdk_clip(uint64_t a, uint64_t *lo, uint64_t *hi, uint64_t b, uint64_t n) {
    if (!n) return;
    uint64_t e = b + n;
    if (e <= a && e > *lo) *lo = e;
    if (b > a && b < *hi) *hi = b;
}

static int subsdk_query_module_seg(uint64_t addr, uint64_t b, uint64_t text_end_4k, uint64_t ro_off,
                                   uint64_t data_off, uint64_t data_end_4k,
                                   uint64_t *base, uint64_t *size, unsigned *state, unsigned *perm, unsigned *attr) {
    if (addr < b || addr >= b + data_end_4k) return 0;
    uint64_t off = addr - b;
    *attr = 0;
    if (off < ro_off) {
        *base = b; *size = ro_off; *state = MOD_ST_CODE; *perm = MOD_PERM_RX; return 1;
    }
    if (off < data_off) {
        *base = b + ro_off; *size = data_off - ro_off; *state = MOD_ST_CODE; *perm = MOD_PERM_R; return 1;
    }
    (void)text_end_4k;
    *base = b + data_off; *size = data_end_4k - data_off; *state = MOD_ST_CODEDATA; *perm = MOD_PERM_RW; return 1;
}

int runtime_subsdk_query_memory(uint64_t addr, uint64_t *base, uint64_t *size,
                                unsigned *state, unsigned *perm, unsigned *attr) {
    if (!subsdk_count) return 0;
    /* 1. Fake rtld triplet (index 0): 16 KiB RX, 16 KiB R, 16 KiB RW */
    if (subsdk_rtld_base && addr >= subsdk_rtld_base && addr < subsdk_rtld_base + MOD_SUBSDK_RTLD_SIZE) {
        return subsdk_query_module_seg(addr, subsdk_rtld_base, 0x4000u, 0x4000u, 0x8000u, MOD_SUBSDK_RTLD_SIZE,
                                       base, size, state, perm, attr);
    }
    /* 2. Loaded subsdk[1-9] plugins */
    for (unsigned i = 0; i < subsdk_count; i++) {
        const SubsdkPlugin *sp = &subsdk_plugins[i];
        if (subsdk_query_module_seg(addr, (uintptr_t)sp->mod.base, subsdk_align_up(sp->hdr.text_size, 0x1000u),
                                    sp->hdr.ro_mem_off, sp->hdr.data_mem_off, sp->hdr.data_end,
                                    base, size, state, perm, attr)) return 1;
    }
    /* 3. Alias pool (active SharedCode RW aliases vs Free ranges) */
    if (subsdk_pool_base && addr >= (uintptr_t)subsdk_pool_base && addr < (uintptr_t)subsdk_pool_base + subsdk_pool_size) {
        pthread_mutex_lock(&subsdk_lock);
        for (unsigned i = 0; i < subsdk_nalias; i++) {
            const SubsdkAlias *al = &subsdk_aliases[i];
            if (al->live && addr >= al->dst && addr < al->dst + al->size) {
                *base = al->dst; *size = al->size; *state = MOD_ST_SHARED_CODE; *perm = MOD_PERM_RW; *attr = 0;
                pthread_mutex_unlock(&subsdk_lock);
                return 1;
            }
        }
        uint64_t lo = (uintptr_t)subsdk_pool_base, hi = lo + subsdk_pool_size;
        for (unsigned i = 0; i < subsdk_nalias; i++)
            if (subsdk_aliases[i].live) subsdk_clip(addr, &lo, &hi, subsdk_aliases[i].dst, subsdk_aliases[i].size);
        pthread_mutex_unlock(&subsdk_lock);
        *base = lo; *size = hi - lo; *state = MOD_ST_FREE; *perm = MOD_PERM_NONE; *attr = 0;
        return 1;
    }
    /* 4. During plugin DT_INIT, report core modules cleanly and all unknown gaps as Inaccessible
     *    so exl::util::FindModules walks the entire address space in ~20 calls without hanging. */
    if (subsdk_in_init) {
        for (unsigned i = 0; i < NM; i++) {
            const Module *m = &modules[i];
            uint64_t b = (uintptr_t)m->base;
            if (addr >= b && addr < b + m->key_off) {
                uint64_t ro_off = m->ro_off ? m->ro_off : page_up(m->text_end);
                return subsdk_query_module_seg(addr, b, ro_off, ro_off, m->data_off, m->key_off,
                                               base, size, state, perm, attr);
            }
        }
        /* Unknown gap: clamp to nearest known module/rtld/pool boundary and report Inaccessible. */
        uint64_t lo = 0, hi = (1ULL << 39);
        if (addr >= hi) { *base = hi; *size = (~0ULL - hi) + 1ULL; *state = MOD_ST_INACCESSIBLE; *perm = 0; *attr = 0; return 1; }
        if (subsdk_rtld_base) subsdk_clip(addr, &lo, &hi, subsdk_rtld_base, MOD_SUBSDK_RTLD_SIZE);
        for (unsigned i = 0; i < NM; i++) subsdk_clip(addr, &lo, &hi, (uintptr_t)modules[i].base, modules[i].key_off);
        for (unsigned i = 0; i < subsdk_count; i++)
            subsdk_clip(addr, &lo, &hi, (uintptr_t)subsdk_plugins[i].mod.base, subsdk_plugins[i].hdr.data_end);
        if (subsdk_pool_base) subsdk_clip(addr, &lo, &hi, (uintptr_t)subsdk_pool_base, subsdk_pool_size);
        *base = lo; *size = hi - lo; *state = MOD_ST_INACCESSIBLE; *perm = MOD_PERM_NONE; *attr = 0;
        return 1;
    }
    return 0;
}

/* Run all subsdk[1-9] plugin DT_INITs in reverse slot order (subsdk9 -> subsdk1),
 * matching Switch rtld initialization order (after sdk DT_INIT, before subsdk0/main DT_INIT). */
static void mod_subsdk_run_inits(void) {
    if (!subsdk_count) return;
    subsdk_in_init = 1;
    for (int i = (int)subsdk_count - 1; i >= 0; i--) {
        SubsdkPlugin *sp = &subsdk_plugins[i];
        Module *m = &sp->mod;
        fprintf(stderr, "[mods] ENTER %s DT_INIT at +%#llx (init_array=%llu)\n",
                sp->slot, (unsigned long long)m->init, (unsigned long long)(m->init_size / 8u));
        if (m->init) {
            ((void (*)(void))(m->base + m->init))();
        } else if (m->init_array && m->init_size) {
            for (uint64_t off = 0; off + 8u <= m->init_size; off += 8u) {
                uintptr_t fn = 0;
                memcpy(&fn, m->base + m->init_array + off, 8);
                if (fn) ((void (*)(void))fn)();
            }
        }
        /* Flush any aliases the plugin kept mapped past DT_INIT. */
        pthread_mutex_lock(&subsdk_lock);
        unsigned live = 0, words = 0;
        for (unsigned k = 0; k < subsdk_nalias; k++) {
            if (subsdk_aliases[k].live) { live++; words += subsdk_commit_alias_locked(&subsdk_aliases[k]); }
        }
        pthread_mutex_unlock(&subsdk_lock);
        fprintf(stderr, "[mods] RETURN %s DT_INIT (live_aliases=%u flushed_words=%u)\n", sp->slot, live, words);
    }
    subsdk_in_init = 0;
}

#endif /* !MOD_SUBSDK_HOST_TEST */
