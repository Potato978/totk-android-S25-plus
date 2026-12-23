/* Host unit tests for games/totk/runtime/s25_profile.h and S25+ helpers. */
#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE
#include "../games/totk/runtime/s25_profile.h"
#include "../games/totk/runtime/totk_oryon_affinity.h"
#include "../games/totk/runtime/totk_audio_slew.h"
#include "../games/totk/android/gfx/totk_seed_prefetch.h"
#include <assert.h>

static void clear_all(void) {
    const char *keys[] = {
        "TOTK_S25_PROFILE", "TOTK_FRAMEGEN", "TOTK_FPS60",
        "TOTK_ADPF", "TOTK_ADPF_GPU", "TOTK_ADPF_CPU_SPLIT", "TOTK_ADPF_LOAD_HINT", "TOTK_ADPF_TARGET_PCT",
        "TOTK_TIMER_SLACK_NS", "TOTK_PRIO_RENDER", "TOTK_PRIO_WALK",
        "TOTK_VK_DESC_STOCK", "TOTK_VK_NAN_MINMAX", "TOTK_VK_UPLOAD_THREADS", "TOTK_VK_COMPILE_THREADS",
        "TOTK_VK_REC_THREADS", "TOTK_VK_REC_ONE_PRIMARY", "TOTK_VK_LOAD_ELIDE", "TOTK_VK_FEEDBACK_NARROW",
        "TOTK_WB_ALIAS", "TOTK_GPU_TIME", "TOTK_PAUSE_ON_DISPLAY_OFF",
        "TOTK_ORYON_BG_PIN", "TOTK_SEED_PREFETCH", "TOTK_ROMFS_RECLAIM",
        "TOTK_AUDIO_SLEW", "TOTK_XLATE_WORKERS",
        "TOTK_VK_SPLIT_PASS_DRAWS", "TOTK_FRAME_RATE_HINT", "TOTK_FRAME_RATE_HINT_HZ",
        "TOTK_MAP_WARN", "TOTK_DIRTY_UNIT_KB", "TOTK_VK_STAGING_RETAIN_MB", "TOTK_ALIAS_KEEP_RW", "TOTK_VMA_COALESCE_PERCENT"
    };
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) unsetenv(keys[i]);
}

int main(void) {
    assert(totk_s25_is_target("SM8750", "SM-S936U") == 1);
    assert(totk_s25_is_target("SM8750-AB", "Generic") == 1);
    assert(totk_s25_is_target("CQ8725S", "Odin3") == 1);
    assert(totk_s25_is_target("unknown", "SM-S936B") == 1);
    assert(totk_s25_is_target("SM8550", "SM-S916U") == 0);
    assert(totk_s25_is_target("SM87500", "Other") == 0);

    clear_all();
    setenv("TOTK_FPS60", "1", 1);
    assert(totk_s25_profile_apply_for("SM8750", "SM-S936U") == 30);
    assert(!strcmp(getenv("TOTK_MAP_WARN"), "1"));
    assert(getenv("TOTK_DIRTY_UNIT_KB") == NULL);
    assert(!strcmp(getenv("TOTK_VK_STAGING_RETAIN_MB"), "24"));
    assert(!strcmp(getenv("TOTK_ALIAS_KEEP_RW"), "1"));
    assert(!strcmp(getenv("TOTK_VMA_COALESCE_PERCENT"), "60"));
    assert(!strcmp(getenv("TOTK_ADPF"), "full"));
    assert(!strcmp(getenv("TOTK_VK_SPLIT_PASS_DRAWS"), "512"));
    assert(!strcmp(getenv("TOTK_VK_NAN_MINMAX"), "1"));
    assert(!strcmp(getenv("TOTK_VK_COMPILE_THREADS"), "2"));
    assert(!strcmp(getenv("TOTK_VK_REC_THREADS"), "2"));
    assert(!strcmp(getenv("TOTK_VK_REC_ONE_PRIMARY"), "1"));
    assert(!strcmp(getenv("TOTK_VK_LOAD_ELIDE"), "1"));
    assert(!strcmp(getenv("TOTK_VK_FEEDBACK_NARROW"), "1"));
    assert(!strcmp(getenv("TOTK_WB_ALIAS"), "1"));
    assert(!strcmp(getenv("TOTK_GPU_TIME"), "hardware"));
    assert(!strcmp(getenv("TOTK_PAUSE_ON_DISPLAY_OFF"), "0"));
    assert(!strcmp(getenv("TOTK_FRAME_RATE_HINT"), "1"));
    assert(!strcmp(getenv("TOTK_FRAME_RATE_HINT_HZ"), "max"));
    assert(!strcmp(getenv("TOTK_ORYON_BG_PIN"), "1"));
    assert(!strcmp(getenv("TOTK_SEED_PREFETCH"), "1"));
    assert(!strcmp(getenv("TOTK_ROMFS_RECLAIM"), "1"));
    assert(!strcmp(getenv("TOTK_AUDIO_SLEW"), "1"));
    assert(!strcmp(getenv("TOTK_XLATE_WORKERS"), "2"));
    assert(getenv("TOTK_VK_DESC_STOCK") == NULL);

    clear_all();
    setenv("TOTK_VK_NAN_MINMAX", "0", 1);
    assert(totk_s25_profile_apply_for("SM8750", "SM-S936U") == 29);
    assert(!strcmp(getenv("TOTK_VK_NAN_MINMAX"), "0"));

    clear_all();
    setenv("TOTK_FPS60", "0", 1);
    setenv("TOTK_FRAMEGEN", "locked", 1);
    assert(totk_s25_profile_apply_for("SM8750", "SM-S936U") == 27);
    assert(getenv("TOTK_VK_SPLIT_PASS_DRAWS") == NULL);
    assert(getenv("TOTK_FRAME_RATE_HINT") == NULL);
    assert(!strcmp(getenv("TOTK_ADPF_GPU"), "1"));

    clear_all();
    setenv("TOTK_S25_PROFILE", "0", 1);
    assert(totk_s25_profile_apply_for("SM8750", "SM-S936U") == 0);

    clear_all();
    assert(totk_s25_profile_apply_for("SM8550", "Thor") == 0);

    /* Oryon affinity test: 6x 3530 MHz perf + 2x 4470 MHz prime (79% ratio) */
    cpu_set_t allowed, selected;
    CPU_ZERO(&allowed);
    unsigned cap[CPU_SETSIZE];
    memset(cap, 0, sizeof cap);
    for (unsigned c = 0; c < 8; c++) {
        CPU_SET(c, &allowed);
        cap[c] = (c < 6) ? 3530u : 4470u;
    }
    const char *dec = "unchanged";
    unsetenv("TOTK_ORYON_BG_PIN");
    assert(totk_oryon_background_select(&allowed, cap, 3530u, 4470u, &selected, &dec) == 0);
    setenv("TOTK_ORYON_BG_PIN", "1", 1);
    assert(totk_oryon_background_select(&allowed, cap, 3530u, 4470u, &selected, &dec) == 1);
    assert(!strcmp(dec, "exclude-prime"));
    assert(CPU_COUNT(&selected) == 6);
    assert(!CPU_ISSET(6, &selected) && !CPU_ISSET(7, &selected));

    /* Audio PI slew controller bounds test (+/-0.4%) */
    totk_audio_slew sl;
    memset(&sl, 0, sizeof sl);
    setenv("TOTK_AUDIO_SLEW", "1", 1);
    assert(totk_audio_slew_enabled(&sl) == 1);
    double r_hi = totk_audio_slew_step(&sl, 4096, 1024);
    assert(r_hi > 1.0 && r_hi <= 1.004001);
    totk_audio_slew_reset(&sl);
    double r_lo = totk_audio_slew_step(&sl, 256, 1024);
    assert(r_lo < 1.0 && r_lo >= 0.995999);

    /* Seed prefetch priority ordering test */
    assert(totk_seed_name_prio("title_t.spv") == 0);
    assert(totk_seed_name_prio("world_m.spv") == 1);
    assert(totk_seed_name_prio("fx_other.spv") == 2);

    printf("test_s25_profile: all assertions passed\n");
    return 0;
}
