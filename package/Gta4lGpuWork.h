/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l-nm-work=1 (gpu190): 30-word compositor workload census record shared by NativeMetal
 * (rust/native-metal-v2-ffi pack_work_note) and the display path (Gta4lGpuNative.cpp).
 *
 * The record travels in NativeAdreno Method 18 kind 1 rows:
 *   row[0] = note word count (30), row[1] = pid, row[2..31] = words[0..29].
 * Validation is best-effort: magic, payload checksum, duplicate sequence/fence-low guards,
 * count, and stable row snapshot. A torn, ambiguous or stale row never affects presentation.
 */
#ifndef GTA4L_GPU_WORK_H
#define GTA4L_GPU_WORK_H

#include <stdint.h>
#include <string.h>

#define GTA4L_WORK_WORDS 30u
#define GTA4L_WORK_MAGIC 0x47574B03u /* 'GWK' schema 3 */
#define GTA4L_WORK_ROWS 512u

/* words[7] feature bitmap (schema 2). */
#define GTA4L_WORK_F_FULL             (1u << 0)  /* one or more full-panel passes */
#define GTA4L_WORK_F_EXTRA_FULL       (1u << 1)  /* more than one full-panel pass */
#define GTA4L_WORK_F_MID              (1u << 2)  /* mid-size pass(es) */
#define GTA4L_WORK_F_MID_SAMPLED_GFX  (1u << 3)
#define GTA4L_WORK_F_MID_SAMPLED_COMP (1u << 4)
#define GTA4L_WORK_F_MID_UNREAD       (1u << 5)
#define GTA4L_WORK_F_MID_OVERWRITTEN  (1u << 6)
#define GTA4L_WORK_F_CAND_FULL_BLEND  (1u << 7)  /* full-panel blend pass consuming a mid target */
#define GTA4L_WORK_F_FBF              (1u << 8)
#define GTA4L_WORK_F_PAIR             (1u << 9)
#define GTA4L_WORK_F_OVERFLOW         (1u << 10)
#define GTA4L_WORK_F_REUSE_HITS       (1u << 11)
#define GTA4L_WORK_F_REUSE_REJECT     (1u << 12)
#define GTA4L_WORK_F_MID_EXTERNAL     (1u << 13)
#define GTA4L_WORK_F_MID_PRIVATE      (1u << 14)
#define GTA4L_WORK_F_SINGLE_FULL_SMALL (1u << 15)
#define GTA4L_WORK_F_COMPUTE_SCANNED  (1u << 16)
#define GTA4L_WORK_F_UNKNOWN_DRAW     (1u << 17)
#define GTA4L_WORK_F_MID_UNRESOLVED   (1u << 18)
#define GTA4L_WORK_F_OVF_EMIT         (1u << 19)
#define GTA4L_WORK_F_OVF_SAT16        (1u << 20)
#define GTA4L_WORK_F_OVF_SAT8         (1u << 21)
#define GTA4L_WORK_F_OVF_MIDCAP       (1u << 22)
#define GTA4L_WORK_F_CAND_AMBIG       (1u << 24)
#define GTA4L_WORK_F_MID_CHAIN        (1u << 25)

/* words[22] mid-target / relationship flags (schema 2). */
#define GTA4L_WORK_MID_F_LOAD_LOAD          (1u << 0)
#define GTA4L_WORK_MID_F_LOAD_CLEAR         (1u << 1)
#define GTA4L_WORK_MID_F_LOAD_DONTCARE      (1u << 2)
#define GTA4L_WORK_MID_F_STORE_STORE        (1u << 3)
#define GTA4L_WORK_MID_F_STORE_DONTCARE     (1u << 4)
#define GTA4L_WORK_MID_F_PRIVATE            (1u << 5)
#define GTA4L_WORK_MID_F_EXTERNAL           (1u << 6)
#define GTA4L_WORK_MID_F_CONSUMED_FULL_BLEND (1u << 7)
#define GTA4L_WORK_MID_F_CONSUMED_OTHER     (1u << 8)
#define GTA4L_WORK_MID_F_UNREAD             (1u << 9)
#define GTA4L_WORK_MID_F_OVERWRITTEN_UNREAD (1u << 10)
#define GTA4L_WORK_MID_F_SAMPLED_COMPUTE    (1u << 11)
#define GTA4L_WORK_MID_F_SAMPLED_GFX        (1u << 12)
#define GTA4L_WORK_MID_F_CHAIN              (1u << 13)
#define GTA4L_WORK_MID_F_CAND_STRICT        (1u << 14)
#define GTA4L_WORK_MID_F_CAND_AMBIG         (1u << 15)
#define GTA4L_WORK_MID_F_TABLE_FULL         (1u << 16)

/* words[8] low byte: primary workload class (mutually exclusive). */
enum gta4l_work_class {
    GTA4L_WORK_CLS_UNKNOWN = 0,
    GTA4L_WORK_CLS_SINGLE_FULL = 1,  /* exactly one full-panel pass, no mid */
    GTA4L_WORK_CLS_MULTI_FULL = 2,   /* multiple full-panel passes, no mid */
    GTA4L_WORK_CLS_MID_ONLY = 3,     /* mid-size pass(es), no full-panel pass */
    GTA4L_WORK_CLS_FULL_MID = 4,     /* full-panel pass(es) and mid passes */
    GTA4L_WORK_CLS_OTHER = 5,        /* neither full-panel nor mid pass */
    GTA4L_WORK_CLASS_COUNT = 6
};

struct gta4l_work_record {
    uint32_t valid;
    uint32_t magic;
    uint32_t seq;
    uint32_t fence_lo;
    uint32_t fence_hi;
    uint32_t submit_time_lo;
    uint32_t submit_time_hi;
    uint32_t submit_dur_us;
    uint32_t features;
    uint32_t primary_class;
    uint32_t flags;
    uint32_t overflow;
    uint32_t total_passes;
    uint32_t total_draws;
    uint32_t full_main_passes;
    uint32_t full_small_passes;
    uint32_t full_main_draws;
    uint32_t full_small_draws;
    uint32_t large_opaque_draws;
    uint32_t large_blend_draws;
    uint32_t mid_passes;
    uint32_t mid_draws;
    uint32_t mid_targets;
    uint32_t mid_unresolved;
    uint32_t mid_sampled_gfx;
    uint32_t mid_sampled_compute;
    uint32_t mid_private;
    uint32_t mid_external;
    uint32_t mid_flags;
    uint32_t mid_area_kpx;
    uint32_t mid_max_w;
    uint32_t mid_max_h;
    uint32_t cand_passes;
    uint32_t cand_draws;
    uint32_t cand_strict_draws;
    uint32_t cand_ambig_draws;
    uint32_t cand_src_w;
    uint32_t cand_src_h;
    uint32_t cand_dst_w;
    uint32_t cand_dst_h;
    uint32_t cand_area_kpx;
    uint32_t reuse_checked;
    uint32_t reuse_hits;
    uint32_t reuse_miss_sig;
    uint32_t reuse_miss_gen;
    uint32_t reuse_rej_external;
    uint32_t reuse_rej_load;
    uint32_t reuse_rej_body;
    uint32_t reuse_rej_untracked;
    uint32_t reuse_hits_draws;
    uint32_t reuse_hits_kpx;
    uint32_t reuse_hit_mid_passes;
    uint32_t reuse_hit_full_passes;
    uint32_t large_area_kpx;
    uint32_t blend_area_kpx;
    uint64_t fence;
    uint64_t submit_time_us;
};

static inline uint32_t gta4l_work_lo16(uint32_t w) { return w & 0xFFFFu; }
static inline uint32_t gta4l_work_hi16(uint32_t w) { return w >> 16; }

/* Same FNV-1a 32 over words[0..26] as the NativeMetal packer. */
static inline uint32_t gta4l_work_checksum(const uint32_t words[GTA4L_WORK_WORDS])
{
    uint32_t h = 0x811C9DC5u;
    for (unsigned i = 0; i < 27u; ++i) {
        h ^= words[i];
        h *= 0x01000193u;
    }
    return h;
}

/*
 * Validate one 30-word snapshot and decode it. Returns 0 when the magic, schema valid bit,
 * checksum and duplicate sequence/fence guards all agree; -1 otherwise. `fence_lo` is the
 * expected hardware fence low word (0 to accept any). The caller still checks the full fence.
 */
static inline int gta4l_work_decode(const uint32_t words[GTA4L_WORK_WORDS], uint32_t fence_lo,
                                    struct gta4l_work_record *out)
{
    if (!words || !out) return -1;
    memset(out, 0, sizeof *out);
    if (words[0] != GTA4L_WORK_MAGIC) return -1;
    if (words[28] != words[1] || words[29] != words[2]) return -1;
    if (words[27] != gta4l_work_checksum(words)) return -1;
    if (fence_lo != 0u && words[2] != fence_lo) return -1;
    if ((words[8] & (1u << 8)) == 0u) return -1; /* census validity bit */
    const uint32_t cls = words[8] & 0xFFu;
    if (cls >= GTA4L_WORK_CLASS_COUNT) return -1;

    out->valid = 1u;
    out->magic = words[0];
    out->seq = words[1];
    out->fence_lo = words[2];
    out->fence_hi = words[3];
    out->submit_time_lo = words[4];
    out->submit_time_hi = words[5];
    out->submit_dur_us = words[6];
    out->features = words[7];
    out->primary_class = cls;
    out->flags = (words[8] >> 8) & 0xFFu;
    out->overflow = ((words[7] & GTA4L_WORK_F_OVERFLOW) != 0u || (words[8] & (1u << 9)) != 0u) ? 1u : 0u;
    out->total_passes = gta4l_work_lo16(words[9]);
    out->total_draws = gta4l_work_hi16(words[9]);
    out->full_main_passes = gta4l_work_lo16(words[10]);
    out->full_small_passes = gta4l_work_hi16(words[10]);
    out->full_main_draws = gta4l_work_lo16(words[11]);
    out->full_small_draws = gta4l_work_hi16(words[11]);
    out->large_opaque_draws = gta4l_work_lo16(words[12]);
    out->large_blend_draws = gta4l_work_hi16(words[12]);
    out->mid_passes = gta4l_work_lo16(words[14]);
    out->mid_draws = gta4l_work_hi16(words[14]);
    out->mid_targets = gta4l_work_lo16(words[15]);
    out->mid_unresolved = gta4l_work_hi16(words[15]);
    out->mid_sampled_gfx = gta4l_work_lo16(words[16]);
    out->mid_sampled_compute = gta4l_work_hi16(words[16]);
    out->mid_private = gta4l_work_lo16(words[17]);
    out->mid_external = gta4l_work_hi16(words[17]);
    out->mid_area_kpx = gta4l_work_lo16(words[18]);
    out->cand_area_kpx = gta4l_work_hi16(words[18]);
    out->mid_max_w = gta4l_work_lo16(words[19]);
    out->mid_max_h = gta4l_work_hi16(words[19]);
    out->cand_src_w = gta4l_work_lo16(words[20]);
    out->cand_src_h = gta4l_work_hi16(words[20]);
    out->cand_dst_w = gta4l_work_lo16(words[21]);
    out->cand_dst_h = gta4l_work_hi16(words[21]);
    out->mid_flags = words[22];
    out->cand_passes = words[23] & 0xFFu;
    out->cand_draws = (words[23] >> 8) & 0xFFu;
    out->cand_strict_draws = (words[23] >> 16) & 0xFFu;
    out->cand_ambig_draws = (words[23] >> 24) & 0xFFu;
    out->reuse_checked = words[24] & 0xFFu;
    out->reuse_hits = (words[24] >> 8) & 0xFFu;
    out->reuse_miss_sig = (words[24] >> 16) & 0xFFu;
    out->reuse_miss_gen = (words[24] >> 24) & 0xFFu;
    out->reuse_rej_external = words[25] & 0xFFu;
    out->reuse_rej_load = (words[25] >> 8) & 0xFFu;
    out->reuse_rej_body = (words[25] >> 16) & 0xFFu;
    out->reuse_rej_untracked = (words[25] >> 24) & 0xFFu;
    out->reuse_hits_draws = words[13] & 0xFFu;
    out->reuse_hits_kpx = ((words[13] >> 8) & 0xFFu) * 4u;
    out->reuse_hit_mid_passes = (words[13] >> 16) & 0xFFu;
    out->reuse_hit_full_passes = (words[13] >> 24) & 0xFFu;
    out->large_area_kpx = gta4l_work_lo16(words[26]);
    out->blend_area_kpx = ((words[8] >> 16) << 16) | gta4l_work_hi16(words[26]);
    out->fence = (uint64_t)out->fence_lo | ((uint64_t)out->fence_hi << 32);
    out->submit_time_us = (uint64_t)out->submit_time_lo | ((uint64_t)out->submit_time_hi << 32);
    return 0;
}

/* One Note ring row (count, pid, 30 words) snapshot decode. */
static inline int gta4l_work_row_decode(const uint32_t row[2u + GTA4L_WORK_WORDS],
                                        uint32_t fence_lo, struct gta4l_work_record *out)
{
    if (!row || row[0] != GTA4L_WORK_WORDS) return -1;
    return gta4l_work_decode(&row[2], fence_lo, out);
}

/*
 * gta4l-nm-work=2 (gpu201): schema 6 (GWP6) fence-correlated compositor pass-profile sample record.
 * The same Method 18 kind 1 ring row layout (count=30, pid, words[0..29]) is used. Magic 'GWP6';
 * words[29] is FNV-1a over words[0..28]. Schema 6 adds partial-occlusion measurements for the mode-1
 * detail pass (hole/union-mask scissor opportunities, per-draw GPU-time-weighted bounds, top draw
 * ordinal and quality counters) and drops the schema 5 bbox/texture/sampler/blend payload.
 */
#define GTA4L_WORK2_MAGIC 0x47575036u /* 'GWP6' */
#define GTA4L_WORK2_WORDS 30u
#define GTA4L_WORK2_META_PATTERN_MASK 7u
#define GTA4L_WORK2_META_MODE_SHIFT 3u
#define GTA4L_WORK2_META_MODE_MASK 7u
#define GTA4L_WORK2_META_DETAIL_VALID (1u << 6)
#define GTA4L_WORK2_META_SECOND_DRAW (1u << 7)
#define GTA4L_WORK2_META_D0_TS_VALID (1u << 8)
#define GTA4L_WORK2_META_D1_TS_VALID (1u << 9)
#define GTA4L_WORK2_META_TIMING_OK (1u << 10)
#define GTA4L_WORK2_META_ENTRY_TRUNC (1u << 11)
#define GTA4L_WORK2_META_DRAW_TRUNC (1u << 12)
#define GTA4L_WORK2_META_CENSUS_OVF (1u << 13)
#define GTA4L_WORK2_META_TARGET_ATTR (1u << 14)
#define GTA4L_WORK2_META_OCC_VALID (1u << 15)
#define GTA4L_WORK2_META_OCC_CAND (1u << 16)
#define GTA4L_WORK2_META_OCC_OPT (1u << 17)
#define GTA4L_WORK2_META_OCC_GEOM (1u << 18)
#define GTA4L_WORK2_META_OCC_UNPROV (1u << 19)
#define GTA4L_WORK2_META_OCC_UNION (1u << 20)
#define GTA4L_WORK2_META_OCC_OVF (1u << 21)
#define GTA4L_WORK2_META_OCC_TS_GAP (1u << 22)
#define GTA4L_WORK2_META_CLASS_SHIFT 24u
#define GTA4L_WORK2_META_CLASS_MASK 0xFu
#define GTA4L_WORK2_META_SEL_SHIFT 28u
#define GTA4L_WORK2_META_SEL_MASK 0xFu
#define GTA4L_WORK2_ATTR_RESOLVED (1u << 0)
#define GTA4L_WORK2_ATTR_EXT_KIND (1u << 11)
#define GTA4L_WORK2_ATTR_EXT_SHARED (1u << 12)
#define GTA4L_WORK2_ATTR_SCANOUT_CAP (1u << 13)
#define GTA4L_WORK2_ATTR_HOST_IMPORT (1u << 14)
#define GTA4L_WORK2_ATTR_VIEW (1u << 15)

/* words[28] low 16: partial-occlusion quality/status flags (mirrors NativeMetal OCC_F_*). */
#define GTA4L_WORK2_OCC_VALID (1u << 0)
#define GTA4L_WORK2_OCC_NO_TRACE (1u << 1)
#define GTA4L_WORK2_OCC_PASS_NONZERO (1u << 2)
#define GTA4L_WORK2_OCC_MISMATCH (1u << 3)
#define GTA4L_WORK2_OCC_TRUNC (1u << 4)
#define GTA4L_WORK2_OCC_UNPROVEN (1u << 5)
#define GTA4L_WORK2_OCC_TS_GAP (1u << 6)
#define GTA4L_WORK2_OCC_UNION (1u << 7)
#define GTA4L_WORK2_OCC_OVF (1u << 8)
#define GTA4L_WORK2_OCC_NO_CAND (1u << 9)
#define GTA4L_WORK2_OCC_FALLBACK (1u << 10)
#define GTA4L_WORK2_OCC_NO_PASS_TIME (1u << 11)
#define GTA4L_WORK2_OCC_WHY_SHIFT 12u

/* words[26]: top candidate draw ordinal/flags/us; words[27]: top save/region kpx. */
#define GTA4L_WORK2_TOP_GEOM (1u << 0)
#define GTA4L_WORK2_TOP_REMOVABLE (1u << 1)
#define GTA4L_WORK2_TOP_OPT (1u << 2)
#define GTA4L_WORK2_TOP_BLEND (1u << 3)
#define GTA4L_WORK2_TOP_PREMUL (1u << 4)
#define GTA4L_WORK2_TOP_UNION (1u << 5)

struct gta4l_work2_record {
    uint32_t valid;
    uint32_t sample_seq;
    uint32_t fence_lo;
    uint32_t fence_hi;
    uint32_t meta;
    uint32_t pattern;
    uint32_t sample_mode;
    uint32_t class_id;
    uint32_t flags;
    uint32_t total_passes;
    uint32_t timed_passes;
    uint32_t body_us;
    uint32_t timed_pass_us;
    uint32_t full_us;
    uint32_t mid_us;
    uint32_t tail_us;
    uint32_t slow_us;
    uint32_t target_w;
    uint32_t target_h;
    uint32_t slow_flags;
    uint32_t slow_fmt;
    uint32_t target_attr;
    uint32_t slow_pass_ord;
    uint32_t slow_draws;
    uint32_t slow_scissor;
    uint32_t slow_mrt;
    uint32_t d0_us;
    uint32_t d1_us;
    uint32_t pair_tail_us;
    uint32_t n_surv;
    uint32_t n_geom;
    uint32_t n_cand;
    uint32_t n_opt;
    uint32_t n_cov;
    uint32_t n_union;
    uint32_t n_cap;
    uint32_t save_kpx;
    uint32_t save_opt_kpx;
    uint32_t cover_kpx;
    uint32_t w_strict_us;
    uint32_t w_opt_us;
    uint32_t top_ord;
    uint32_t top_flags;
    uint32_t top_us;
    uint32_t top_save_kpx;
    uint32_t top_region_kpx;
    uint32_t occ_flags;
    uint32_t ts_bad;
    uint32_t align_bad;
    uint64_t fence;
};

static inline uint32_t gta4l_work2_checksum(const uint32_t words[GTA4L_WORK2_WORDS])
{
    uint32_t h = 0x811C9DC5u;
    for (unsigned i = 0; i < 29u; ++i) {
        h ^= words[i];
        h *= 0x01000193u;
    }
    return h;
}

static inline uint32_t gta4l_work2_lo16(uint32_t w) { return w & 0xFFFFu; }
static inline uint32_t gta4l_work2_hi16(uint32_t w) { return w >> 16; }

static inline int gta4l_work2_decode(const uint32_t words[GTA4L_WORK2_WORDS], uint32_t fence_lo,
                                     struct gta4l_work2_record *out)
{
    if (!words || !out) return -1;
    memset(out, 0, sizeof *out);
    if (words[0] != GTA4L_WORK2_MAGIC) return -1;
    if (words[29] != gta4l_work2_checksum(words)) return -1;
    if (fence_lo != 0u && words[2] != fence_lo) return -1;
    out->valid = 1u;
    out->sample_seq = words[1];
    out->fence_lo = words[2];
    out->fence_hi = words[3];
    out->fence = (uint64_t)words[2] | ((uint64_t)words[3] << 32);
    out->meta = words[4];
    out->pattern = words[4] & GTA4L_WORK2_META_PATTERN_MASK;
    out->sample_mode = (words[4] >> GTA4L_WORK2_META_MODE_SHIFT) & GTA4L_WORK2_META_MODE_MASK;
    out->class_id = (words[4] >> GTA4L_WORK2_META_CLASS_SHIFT) & GTA4L_WORK2_META_CLASS_MASK;
    out->flags = words[4];
    out->total_passes = gta4l_work2_lo16(words[5]);
    out->timed_passes = gta4l_work2_hi16(words[5]);
    out->body_us = words[6];
    out->timed_pass_us = words[7];
    out->full_us = words[8];
    out->mid_us = words[9];
    out->tail_us = words[10];
    out->slow_us = words[11];
    out->target_w = gta4l_work2_lo16(words[12]);
    out->target_h = gta4l_work2_hi16(words[12]);
    out->slow_flags = gta4l_work2_lo16(words[13]);
    out->slow_fmt = gta4l_work2_hi16(words[13]);
    out->target_attr = words[14] & 0xFFFFu;
    out->slow_pass_ord = words[14] >> 16;
    out->slow_draws = gta4l_work2_lo16(words[15]);
    out->slow_scissor = (words[15] >> 16) & 0xFFu;
    out->slow_mrt = (words[15] >> 24) & 0xFFu;
    out->d0_us = words[16];
    out->d1_us = words[17];
    out->pair_tail_us = words[18];
    out->n_surv = gta4l_work2_lo16(words[19]);
    out->n_geom = gta4l_work2_hi16(words[19]);
    out->n_cand = gta4l_work2_lo16(words[20]);
    out->n_opt = gta4l_work2_hi16(words[20]);
    out->n_cov = gta4l_work2_lo16(words[21]);
    out->n_union = gta4l_work2_hi16(words[21]);
    out->save_kpx = gta4l_work2_lo16(words[22]);
    out->save_opt_kpx = gta4l_work2_hi16(words[22]);
    out->cover_kpx = gta4l_work2_lo16(words[23]);
    out->n_cap = gta4l_work2_hi16(words[23]);
    out->w_strict_us = words[24];
    out->w_opt_us = words[25];
    out->top_ord = words[26] & 0xFFu;
    out->top_flags = (words[26] >> 8) & 0xFFu;
    out->top_us = words[26] >> 16;
    out->top_save_kpx = gta4l_work2_lo16(words[27]);
    out->top_region_kpx = gta4l_work2_hi16(words[27]);
    out->occ_flags = words[28] & 0xFFFFu;
    out->ts_bad = (words[28] >> 16) & 0xFFu;
    out->align_bad = words[28] >> 24;
    return 0;
}

static inline int gta4l_work2_row_decode(const uint32_t row[2u + GTA4L_WORK2_WORDS],
                                         struct gta4l_work2_record *out)
{
    if (!row || row[0] != GTA4L_WORK2_WORDS) return -1;
    return gta4l_work2_decode(&row[2], 0u, out);
}

/*
 * Newest-first bounded scan of the 512-row Note ring: validates magic/checksum/guards and a
 * stable snapshot; counts torn candidates, duplicate same-sequence rows and conflicting
 * same-fence rows with different sequences. A conflict rejects the lookup (ambiguity).
 * The counters (torn/dup/conflict) accumulate; any may be NULL.
 */
static inline int gta4l_work_scan_rows(const volatile uint32_t *rows, uint32_t count, uint32_t look,
                                       uint32_t fence_lo, struct gta4l_work_record *out,
                                       uint32_t *torn, uint32_t *dup, uint32_t *conflict)
{
    if (!rows || !out || !count || !fence_lo) return -1;
    if (look > 256u) look = 256u;
    if (look > count) look = count;
    enum { kRowWords = 2 + GTA4L_WORK_WORDS };
    int found = 0;
    int conflict_seen = 0;
    uint32_t torn_n = 0u, dup_n = 0u, conf_n = 0u;
    struct gta4l_work_record best;
    memset(&best, 0, sizeof best);
    for (uint32_t k = 0; k < look; ++k) {
        const uint32_t pos = (count - 1u - k) & (GTA4L_WORK_ROWS - 1u);
        const volatile uint32_t *row = rows + pos * kRowWords;
        const uint32_t r0 = row[0];
        uint32_t w[GTA4L_WORK_WORDS];
        for (uint32_t i = 0; i < GTA4L_WORK_WORDS; ++i) w[i] = row[2u + i];
        // Schema 4 profile samples share the ring with schema 3 census rows; never count them as torn schema 3.
        if (w[0] == GTA4L_WORK2_MAGIC) continue;
        if (w[2] != fence_lo) continue;
        const uint32_t r0b = row[0];
        const int stable = r0 == GTA4L_WORK_WORDS && r0b == r0 &&
            w[1] == row[3] && w[2] == row[4] && w[27] == row[2u + 27u] &&
            w[28] == row[2u + 28u] && w[29] == row[2u + 29u];
        struct gta4l_work_record rec;
        memset(&rec, 0, sizeof rec);
        const int ok = stable && w[3] == 0u &&
            gta4l_work_decode(w, fence_lo, &rec) == 0;
        if (!ok) {
            if (!found) torn_n += 1u;
            continue;
        }
        if (!found) {
            best = rec;
            found = 1;
        } else if (rec.seq == best.seq) {
            dup_n += 1u;
        } else {
            conflict_seen = 1;
            conf_n += 1u;
        }
    }
    if (torn && torn_n) *torn += torn_n;
    if (conflict && conf_n) *conflict += conf_n;
    if (found && conflict_seen) return -1;
    if (!found) return -1;
    if (dup && dup_n) *dup += dup_n;
    *out = best;
    return 0;
}

/* Wrap-safe comparisons for u32 ring fences. */
static inline int gta4l_fence_ge(uint32_t done, uint32_t want)
{
    return (int32_t)(done - want) >= 0;
}
static inline int gta4l_fence_before(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}
/* Slot fence % 64 is valid while `submitted` is at most 63 fences ahead of `fence`. */
static inline int gta4l_fence_slot_live(uint32_t submitted, uint32_t fence)
{
    return gta4l_fence_ge(submitted, fence) && (uint32_t)(submitted - fence) < 64u;
}

/* 19.2 MHz CP always-on counter delta to microseconds, matching NativeAdrenoSubmit.cpp. */
static inline uint64_t gta4l_work_cp_us(uint64_t start, uint64_t end)
{
    if (start == 0u || end <= start) return 0u;
    return ((end - start) * 10u) / 192u;
}

/* All conditions of one CP timeline slot read: ring 0, unchanged recovery epoch, hardware completion, submitted fence
 * <64 ahead around the read (submitted_before/after), timeline status 31, nonzero start and plausible duration. */
static inline int gta4l_work_timeline_ok(uint32_t fence, uint32_t expected_epoch,
                                         uint32_t epoch_before, uint32_t epoch_after,
                                         uint32_t done_before, uint32_t done_after,
                                         uint32_t submitted_before, uint32_t submitted_after,
                                         uint32_t status, uint64_t start, uint64_t end,
                                         uint64_t *out_us)
{
    if (!fence || epoch_before != expected_epoch || epoch_after != expected_epoch) return 0;
    if (!gta4l_fence_ge(done_before, fence) || !gta4l_fence_ge(done_after, fence)) return 0;
    if (!gta4l_fence_slot_live(submitted_before, fence) || !gta4l_fence_slot_live(submitted_after, fence)) return 0;
    if (status != 31u || start == 0u || end <= start) return 0;
    const uint64_t us = gta4l_work_cp_us(start, end);
    if (us == 0u || us > 500000u) return 0;
    if (out_us) *out_us = us;
    return 1;
}

/* CP gap buckets after the previous copyback: 0 = 0..100 us, 1 = 101..500 us, 2 = >500 us. */
static inline int gta4l_work_gap_bucket(uint64_t gap_us)
{
    if (gap_us <= 100u) return 0;
    if (gap_us <= 500u) return 1;
    return 2;
}

#endif /* GTA4L_GPU_WORK_H */
