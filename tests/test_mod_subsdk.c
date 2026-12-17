/* Host unit test for games/totk/runtime/mod_subsdk.h and mod_plan.h.
 * Exercises real NSO0 subsdk8/subsdk9 binaries when paths are passed on argv[1..2],
 * plus synthetic LZ4, ARM64 rewriter, and TOTKMODS1 subsdk plan tests. */
#define _POSIX_C_SOURCE 200809L
#define MOD_SUBSDK_HOST_TEST 1

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "../games/totk/runtime/runtime.h"
#include "../games/totk/runtime/mod_plan.h"
#include "../games/totk/runtime/mod_subsdk.h"

static uint8_t *read_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fseek(f, 0, SEEK_END) == 0);
    long n = ftell(f);
    assert(n > 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    uint8_t *b = malloc((size_t)n);
    assert(b != NULL);
    assert(fread(b, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    *out_len = (size_t)n;
    return b;
}

static int64_t decode_b_target(uint64_t pc, uint32_t insn) {
    assert((insn & 0xFC000000u) == 0x14000000u);
    int32_t imm26 = (int32_t)(insn << 6) >> 6;
    return (int64_t)pc + (int64_t)imm26 * 4;
}

static void verify_real_nso(const char *path, unsigned exp_svc, unsigned exp_timer, unsigned exp_sysreg,
                            uint64_t exp_init, unsigned exp_rel_min) {
    size_t len = 0;
    uint8_t *raw = read_all(path, &len);

    SubsdkNsoHeader h;
    assert(mod_subsdk_parse_nso(raw, len, &h) == 0);
    assert(h.text_size > 0);
    assert(h.key_off % 0x4000u == 0);
    assert(h.patch_off == h.key_off + 0x4000u);

    uint8_t *tmp = malloc(h.text_size);
    assert(tmp != NULL);
    assert(mod_subsdk_unpack_seg(raw, h.text_file_off, h.text_comp_size, h.text_size, (h.flags & 1u) != 0, tmp) == 0);
    size_t nspec = mod_subsdk_count_special(tmp, h.text_size);
    free(tmp);

    size_t pcap = (size_t)subsdk_align_up((nspec + 4u) * 48u, 0x4000u);
    size_t total = (size_t)(h.patch_off + pcap);
    uint8_t *img = calloc(1, total);
    assert(img != NULL);

    assert(mod_subsdk_unpack_seg(raw, h.text_file_off, h.text_comp_size, h.text_size, (h.flags & 1u) != 0, img + h.text_mem_off) == 0);
    assert(mod_subsdk_unpack_seg(raw, h.ro_file_off, h.ro_comp_size, h.ro_size, (h.flags & 2u) != 0, img + h.ro_mem_off) == 0);
    assert(mod_subsdk_unpack_seg(raw, h.data_file_off, h.data_comp_size, h.data_size, (h.flags & 4u) != 0, img + h.data_mem_off) == 0);

    SubsdkDyn dyn;
    assert(mod_subsdk_parse_mod0(img, h.data_end, &dyn) == 0);
    assert(dyn.init == exp_init);

    Symbol *syms = NULL;
    unsigned nsym = 0;
    assert(mod_subsdk_build_symbols(img, h.data_end, &dyn, &syms, &nsym) == 0);
    if (exp_rel_min > 0) {
        assert(dyn.relasz / 24u >= exp_rel_min);
        int found_autoload = 0, found_lookup = 0;
        for (unsigned i = 0; i < nsym; i++) {
            if (!syms[i].defined && !strcmp(syms[i].name, "_ZN2nn2ro6detail15g_pAutoLoadListE")) found_autoload = 1;
            if (!syms[i].defined && !strcmp(syms[i].name, "_ZN2nn2ro6detail35g_LookupGlobalManualFunctionPointerE")) found_lookup = 1;
        }
        assert(found_autoload && found_lookup);
    }

    SubsdkRw rw = {
        .img = img, .text_size = h.text_size,
        .key_off = h.key_off, .patch_off = h.patch_off, .patch_cap = pcap,
        .darwin_tp = 0,
    };
    assert(mod_subsdk_rewrite_text(&rw) == 0);
    assert(rw.n_svc == exp_svc);
    assert(rw.n_timer == exp_timer);
    assert(rw.n_sysreg == exp_sysreg);
    assert(rw.ng == exp_svc + exp_timer);

    /* Verify zero unrewritten special instructions remain in text. */
    assert(mod_subsdk_count_special(img, h.text_size) == 0);

    /* Verify gates are strictly sorted and every branch pair matches. */
    for (unsigned i = 0; i < rw.ng; i++) {
        if (i > 0) assert(rw.gates[i].ret > rw.gates[i - 1].ret);
        uint64_t orig = rw.gates[i].original;
        uint32_t b_to_stub = subsdk_rd32(img + orig);
        int64_t stub_start = decode_b_target(orig, b_to_stub);
        assert(stub_start >= (int64_t)h.patch_off && stub_start < (int64_t)(h.patch_off + rw.np * 4u));
        /* site_gate: 9 insns before ret (Android TP = 2 insns) -> ret == stub_start + 36 */
        assert((uint64_t)stub_start + 36u == rw.gates[i].ret);
        uint32_t b_back = subsdk_rd32(img + rw.gates[i].ret + 4u);
        assert(decode_b_target(rw.gates[i].ret + 4u, b_back) == (int64_t)(orig + 4u));
    }

    /* Verify patch area uses Android mrs tpidr_el0 (0xD53BD040), never Darwin tpidrro_el0 (0xD53BD060). */
    unsigned n_android_tp = 0;
    for (size_t i = 0; i < rw.np; i++) {
        uint32_t w = subsdk_rd32(img + h.patch_off + i * 4u);
        assert((w & ~31u) != 0xD53BD060u);
        if ((w & ~31u) == 0xD53BD040u) n_android_tp++;
    }
    assert(n_android_tp == exp_svc + exp_timer + exp_sysreg);

    printf("PASS real NSO %s: svc=%u timer=%u sysreg=%u gates=%u syms=%u rela=%llu\n",
           path, rw.n_svc, rw.n_timer, rw.n_sysreg, rw.ng, nsym, (unsigned long long)(dyn.relasz / 24u));
    free(rw.gates);
    free(syms);
    free(img);
    free(raw);
}

static void test_synthetic_rewrite_and_lz4(void) {
    /* Synthetic text with SVC, CNTPCT, CNTVCT, TPIDRRO_EL0, TPIDR_EL0, MSR TPIDR_EL0, and xzr forms. */
    uint8_t img[0xC000];
    memset(img, 0, sizeof img);
    uint32_t insns[] = {
        0xD40000C1u, /* svc #0x6 */
        0xD53BE020u, /* mrs x0, cntpct_el0 */
        0xD53BE041u, /* mrs x1, cntvct_el0 */
        0xD53BD062u, /* mrs x2, tpidrro_el0 */
        0xD53BD050u, /* mrs x16, tpidr_el0 (tests tmp=x17 conflict avoidance) */
        0xD51BD040u, /* msr tpidr_el0, x0 (tests T=x1) */
        0xD53BE03Fu, /* mrs xzr, cntpct_el0 -> NOP */
    };
    for (size_t i = 0; i < sizeof(insns) / sizeof(insns[0]); i++) subsdk_wr32(img + i * 4u, insns[i]);
    SubsdkRw rw = { .img = img, .text_size = sizeof(insns), .key_off = 0x4000u, .patch_off = 0x8000u, .patch_cap = 0x4000u, .darwin_tp = 0 };
    assert(mod_subsdk_rewrite_text(&rw) == 0);
    assert(rw.n_svc == 1 && rw.n_timer == 2 && rw.n_sysreg == 3 && rw.ng == 3);
    assert(subsdk_rd32(img + 6 * 4u) == 0xD503201Fu); /* xzr -> NOP */
    free(rw.gates);

    /* Malformed LZ4 inputs must fail cleanly without UB. */
    uint8_t out[16];
    const uint8_t bad1[] = { 0xF0 };                         /* truncated literal length */
    const uint8_t bad2[] = { 0x10, 'A', 0x00, 0x00 };        /* zero match offset */
    const uint8_t bad3[] = { 0x10, 'A', 0x05, 0x00 };        /* offset > dp */
    assert(mod_subsdk_lz4_decompress(bad1, sizeof bad1, out, sizeof out) != 0);
    assert(mod_subsdk_lz4_decompress(bad2, sizeof bad2, out, sizeof out) != 0);
    assert(mod_subsdk_lz4_decompress(bad3, sizeof bad3, out, sizeof out) != 0);
    /* Valid LZ4: 1 literal 'A' + match offset=1 len=4 -> "AAAAA" */
    const uint8_t good[] = { 0x10, 'A', 0x01, 0x00 };
    assert(mod_subsdk_lz4_decompress(good, sizeof good, out, 5) == 0);
    assert(memcmp(out, "AAAAA", 5) == 0);
    printf("PASS synthetic rewrite & LZ4 bounds tests\n");
}

static int dummy_file_digest(int fd, size_t size, char out[65]) {
    (void)fd; (void)size;
    memset(out, 'a', 64); out[64] = 0;
    return 0;
}

static void test_mod_plan_subsdk(void) {
    char dir[] = "/tmp/subsdk_plan_XXXXXX";
    /* Use current working dir tmp if /tmp is unavailable. */
    assert(mkdtemp(dir) != NULL);
    char p[512];
    snprintf(p, sizeof p, "%s/mod1", dir); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof p, "%s/mod1/base", dir); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof p, "%s/mod1/base/exefs", dir); assert(mkdir(p, 0700) == 0);

    uint8_t fake_nso[0x100];
    memset(fake_nso, 0, sizeof fake_nso);
    memcpy(fake_nso, "NSO0", 4);
    snprintf(p, sizeof p, "%s/mod1/base/exefs/subsdk8", dir);
    FILE *f = fopen(p, "wb"); assert(f && fwrite(fake_nso, 1, sizeof fake_nso, f) == sizeof fake_nso && fclose(f) == 0);
    snprintf(p, sizeof p, "%s/mod1/base/exefs/subsdk9", dir);
    f = fopen(p, "wb"); assert(f && fwrite(fake_nso, 1, sizeof fake_nso, f) == sizeof fake_nso && fclose(f) == 0);

    char plan_path[512];
    snprintf(plan_path, sizeof plan_path, "%s/active.txt", dir);
    const char *h64 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    /* 1. Valid 2-plugin plan */
    f = fopen(plan_path, "wb");
    fprintf(f, "TOTKMODS1\t0100F2C0115B6000\t1.4.3\t%s\n", h64);
    fprintf(f, "subsdk\tmod1\tmod1/base/exefs/subsdk8\t%s\tsubsdk8\n", h64);
    fprintf(f, "subsdk\tmod1\tmod1/base/exefs/subsdk9\t%s\tsubsdk9\n", h64);
    fclose(f);
    ModPlan plan; ModError err = {0};
    assert(mods_plan_read(plan_path, 0, dummy_file_digest, &plan, &err) == NULL);
    assert(plan.nsubsdk == 2 && plan.count == 2 && plan.npatch == 0 && plan.nroot == 0);
    assert(plan.items[0].subsdk == 1 && !strcmp(plan.items[0].slot, "subsdk8"));
    assert(plan.items[1].subsdk == 1 && !strcmp(plan.items[1].slot, "subsdk9"));
    mods_plan_free(&plan);

    /* 2. Duplicate slot rejected */
    f = fopen(plan_path, "wb");
    fprintf(f, "TOTKMODS1\t0100F2C0115B6000\t1.4.3\t%s\n", h64);
    fprintf(f, "subsdk\tmod1\tmod1/base/exefs/subsdk8\t%s\tsubsdk8\n", h64);
    fprintf(f, "subsdk\tmod1\tmod1/base/exefs/subsdk9\t%s\tsubsdk8\n", h64);
    fclose(f);
    err = (ModError){0};
    assert(mods_plan_read(plan_path, 0, dummy_file_digest, &plan, &err) != NULL);
    assert(!strcmp(err.code, "subsdk_conflict"));
    mods_plan_free(&plan);

    /* 3. subsdk0 slot rejected */
    f = fopen(plan_path, "wb");
    fprintf(f, "TOTKMODS1\t0100F2C0115B6000\t1.4.3\t%s\n", h64);
    fprintf(f, "subsdk\tmod1\tmod1/base/exefs/subsdk8\t%s\tsubsdk0\n", h64);
    fclose(f);
    err = (ModError){0};
    assert(mods_plan_read(plan_path, 0, dummy_file_digest, &plan, &err) != NULL);
    assert(!strcmp(err.code, "subsdk_identity"));
    mods_plan_free(&plan);

    /* 4. Non-NSO0 magic rejected */
    memcpy(fake_nso, "NOPE", 4);
    snprintf(p, sizeof p, "%s/mod1/base/exefs/subsdk8", dir);
    f = fopen(p, "wb"); assert(f && fwrite(fake_nso, 1, sizeof fake_nso, f) == sizeof fake_nso && fclose(f) == 0);
    f = fopen(plan_path, "wb");
    fprintf(f, "TOTKMODS1\t0100F2C0115B6000\t1.4.3\t%s\n", h64);
    fprintf(f, "subsdk\tmod1\tmod1/base/exefs/subsdk8\t%s\tsubsdk8\n", h64);
    fclose(f);
    err = (ModError){0};
    assert(mods_plan_read(plan_path, 0, dummy_file_digest, &plan, &err) != NULL);
    assert(!strcmp(err.code, "subsdk_format"));
    mods_plan_free(&plan);

    printf("PASS mod_plan.h subsdk validation tests\n");
}

int main(int argc, char **argv) {
    test_synthetic_rewrite_and_lz4();
    test_mod_plan_subsdk();
    if (argc >= 3) {
        verify_real_nso(argv[1], 18, 4, 0, 0x161c, 0);
        verify_real_nso(argv[2], 15, 38, 2, 0x60a0, 414);
    }
    return 0;
}
