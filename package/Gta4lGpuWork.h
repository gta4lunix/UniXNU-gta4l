/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l-nm-work=1 (gpu188): 30-word compositor workload census record shared by NativeMetal
 * (rust/native-metal-v2-ffi pack_work_note) and the display path (Gta4lGpuNative.cpp).
 *
 * The record travels in NativeAdreno Method 18 kind 1 rows:
 *   row[0] = note word count (30), row[1] = pid, row[2..31] = words[0..29].
 * Validation is best-effort: magic, payload checksum, duplicate sequence/fence-low guards, and
 * count. A torn row is rejected, never allowed to affect presentation.
 */
#ifndef GTA4L_GPU_WORK_H
#define GTA4L_GPU_WORK_H

#include <stdint.h>
#include <string.h>

#define GTA4L_WORK_WORDS 30u
#define GTA4L_WORK_MAGIC 0x47574B01u /* 'GWK' schema 1 */

/* words[7] feature bitmap */
#define GTA4L_WORK_F_FULL           (1u << 0)
#define GTA4L_WORK_F_EXTRA_FULL     (1u << 1)
#define GTA4L_WORK_F_MID            (1u << 2)
#define GTA4L_WORK_F_MID_SAMPLED    (1u << 3)
#define GTA4L_WORK_F_FBF            (1u << 4)
#define GTA4L_WORK_F_FULL_BLEND_SC  (1u << 5)
#define GTA4L_WORK_F_PAIR_SC        (1u << 6)
#define GTA4L_WORK_F_BIG_COVER      (1u << 7)
#define GTA4L_WORK_F_REMOVED_FULL   (1u << 8)
#define GTA4L_WORK_F_REJ_FULL39     (1u << 9)
#define GTA4L_WORK_F_TARGET_EXT     (1u << 10)
#define GTA4L_WORK_F_TARGET_UBWC    (1u << 11)
#define GTA4L_WORK_F_UNKNOWN_DRAW   (1u << 12)
#define GTA4L_WORK_F_MID_UNRESOLVED (1u << 13)
#define GTA4L_WORK_F_OVERFLOW       (1u << 14)

/* words[8] low byte: primary workload class (mutually exclusive). */
enum gta4l_work_class {
    GTA4L_WORK_CLS_UNKNOWN = 0,
    GTA4L_WORK_CLS_MAIN = 1,       /* one full-panel main pass, no extra/mid */
    GTA4L_WORK_CLS_EXTRA = 2,      /* extra full-panel pass(es), no mid */
    GTA4L_WORK_CLS_MID = 3,        /* mid-size pass(es), no extra full pass */
    GTA4L_WORK_CLS_EXTRA_MID = 4,  /* both extra full-panel and mid */
    GTA4L_WORK_CLS_OTHER = 5,      /* no full-panel or mid pass */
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
    uint32_t overflow_mask;
    uint32_t total_passes;
    uint32_t total_draws;
    uint32_t full_main_passes;
    uint32_t full_small_passes;
    uint32_t full_main_draws;
    uint32_t full_small_draws;
    uint32_t large_blend_draws;
    uint32_t large_opaque_draws;
    uint32_t large_fbf_draws;
    uint32_t large_unknown_draws;
    uint32_t full_sc_blend_draws;
    uint32_t full_sc_opaque_draws;
    uint32_t full_pair_passes;
    uint32_t proven_big_covers;
    uint32_t mid_passes;
    uint32_t mid_draws;
    uint32_t mid_sampled;
    uint32_t mid_unresolved;
    uint32_t target_layout[4];
    uint32_t target_format[4];
    uint32_t target_ubwc[4];
    uint32_t occ_draws_full;
    uint32_t occ_occluders_full;
    uint32_t occ_removed_full;
    uint32_t occ_rej_full39;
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
    out->overflow_mask = words[24];
    out->total_passes = gta4l_work_lo16(words[9]);
    out->total_draws = gta4l_work_hi16(words[9]);
    out->full_main_passes = gta4l_work_lo16(words[10]);
    out->full_small_passes = gta4l_work_hi16(words[10]);
    out->full_main_draws = gta4l_work_lo16(words[11]);
    out->full_small_draws = gta4l_work_hi16(words[11]);
    out->large_blend_draws = gta4l_work_lo16(words[12]);
    out->large_opaque_draws = gta4l_work_hi16(words[12]);
    out->large_fbf_draws = gta4l_work_lo16(words[13]);
    out->large_unknown_draws = gta4l_work_hi16(words[13]);
    out->full_sc_blend_draws = gta4l_work_lo16(words[14]);
    out->full_sc_opaque_draws = gta4l_work_hi16(words[14]);
    out->full_pair_passes = gta4l_work_lo16(words[15]);
    out->proven_big_covers = gta4l_work_hi16(words[15]);
    out->mid_passes = gta4l_work_lo16(words[16]);
    out->mid_draws = gta4l_work_hi16(words[16]);
    out->mid_sampled = gta4l_work_lo16(words[17]);
    out->mid_unresolved = gta4l_work_hi16(words[17]);
    for (unsigned i = 0; i < 4u; ++i) {
        out->target_layout[i] = (words[18] >> (8u * i)) & 0xFFu;
        out->target_format[i] = (words[19] >> (8u * i)) & 0xFFu;
        out->target_ubwc[i] = (words[20] >> (8u * i)) & 0xFFu;
    }
    out->occ_draws_full = gta4l_work_lo16(words[21]);
    out->occ_occluders_full = gta4l_work_hi16(words[21]);
    out->occ_removed_full = gta4l_work_lo16(words[22]);
    out->occ_rej_full39 = gta4l_work_hi16(words[22]);
    out->large_area_kpx = gta4l_work_lo16(words[23]);
    out->blend_area_kpx = gta4l_work_hi16(words[23]);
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
