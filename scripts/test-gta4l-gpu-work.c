// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the schema 2 30-word workload Note validation in package/Gta4lGpuWork.h.
#include <stdio.h>
#include <string.h>

#include "Gta4lGpuWork.h"

static int failures, checks;
#define CHECK(cond) do { ++checks; if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static uint32_t lo16(uint32_t a, uint32_t b) { return (a & 0xFFFFu) | ((b & 0xFFFFu) << 16); }
static uint32_t b4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    return (a & 0xFFu) | ((b & 0xFFu) << 8) | ((c & 0xFFu) << 16) | ((d & 0xFFu) << 24);
}

static void pack(uint32_t w[GTA4L_WORK_WORDS], uint32_t seq, uint32_t fence_lo)
{
    memset(w, 0, GTA4L_WORK_WORDS * sizeof(uint32_t));
    w[0] = GTA4L_WORK_MAGIC;
    w[1] = seq;
    w[2] = fence_lo;
    w[3] = 0u;
    w[4] = 0x12345678u;
    w[5] = 0x9au;
    w[6] = 42u;
    w[7] = GTA4L_WORK_F_FULL | GTA4L_WORK_F_EXTRA_FULL | GTA4L_WORK_F_MID |
           GTA4L_WORK_F_MID_SAMPLED_GFX | GTA4L_WORK_F_MID_SAMPLED_COMP |
           GTA4L_WORK_F_CAND_FULL_BLEND | GTA4L_WORK_F_FBF | GTA4L_WORK_F_PAIR |
           GTA4L_WORK_F_REUSE_HITS | GTA4L_WORK_F_REUSE_REJECT |
           GTA4L_WORK_F_MID_PRIVATE | GTA4L_WORK_F_COMPUTE_SCANNED |
           GTA4L_WORK_F_CAND_AMBIG | GTA4L_WORK_F_MID_CHAIN;
    // class 4 | valid bit 8 | upper half of 67,200 kpx = 0x0001_0000
    w[8] = GTA4L_WORK_CLS_FULL_MID | (1u << 8) | 0x00010000u;
    w[9] = lo16(12u, 58u);
    w[10] = lo16(2u, 0u);
    w[11] = lo16(28u, 0u);
    w[12] = lo16(4u, 3u);
    w[13] = b4(3u, 7u, 1u, 1u);
    w[14] = lo16(2u, 5u);
    w[15] = lo16(2u, 0u);
    w[16] = lo16(1u, 1u);
    w[17] = lo16(2u, 0u);
    w[18] = lo16(777u, 2400u);
    w[19] = lo16(483u, 803u);
    w[20] = lo16(483u, 803u);
    w[21] = lo16(1200u, 2000u);
    w[22] = GTA4L_WORK_MID_F_LOAD_CLEAR | GTA4L_WORK_MID_F_STORE_STORE |
            GTA4L_WORK_MID_F_PRIVATE | GTA4L_WORK_MID_F_CONSUMED_FULL_BLEND |
            GTA4L_WORK_MID_F_SAMPLED_GFX | GTA4L_WORK_MID_F_CHAIN |
            GTA4L_WORK_MID_F_CAND_STRICT;
    w[23] = b4(1u, 2u, 1u, 1u);
    w[24] = b4(4u, 1u, 2u, 1u);
    w[25] = b4(3u, 2u, 1u, 4u);
    w[26] = lo16(4800u, 67200u & 0xFFFFu);
    w[27] = gta4l_work_checksum(w);
    w[28] = w[1];
    w[29] = w[2];
}

int main(void)
{
    uint32_t w[GTA4L_WORK_WORDS];
    struct gta4l_work_record r;
    pack(w, 7u, 0x1234u);
    CHECK(gta4l_work_decode(w, 0x1234u, &r) == 0);
    CHECK(r.valid == 1u && r.magic == GTA4L_WORK_MAGIC && r.seq == 7u);
    CHECK(r.fence == 0x1234ull && r.fence_lo == 0x1234u && r.fence_hi == 0u);
    CHECK(r.submit_time_us == 0x9a12345678ull && r.submit_dur_us == 42u);
    CHECK(r.primary_class == GTA4L_WORK_CLS_FULL_MID);
    CHECK((r.features & GTA4L_WORK_F_CAND_FULL_BLEND) != 0u);
    CHECK(r.total_passes == 12u && r.total_draws == 58u);
    CHECK(r.full_main_passes == 2u && r.full_small_passes == 0u);
    CHECK(r.large_opaque_draws == 4u && r.large_blend_draws == 3u);
    CHECK(r.mid_passes == 2u && r.mid_draws == 5u);
    CHECK(r.mid_targets == 2u && r.mid_unresolved == 0u);
    CHECK(r.mid_sampled_gfx == 1u && r.mid_sampled_compute == 1u);
    CHECK(r.mid_private == 2u && r.mid_external == 0u);
    CHECK(r.mid_area_kpx == 777u && r.mid_max_w == 483u && r.mid_max_h == 803u);
    CHECK((r.features & GTA4L_WORK_F_CAND_AMBIG) != 0u && (r.features & GTA4L_WORK_F_MID_CHAIN) != 0u);
    CHECK(r.mid_flags == (GTA4L_WORK_MID_F_LOAD_CLEAR | GTA4L_WORK_MID_F_STORE_STORE |
                          GTA4L_WORK_MID_F_PRIVATE | GTA4L_WORK_MID_F_CONSUMED_FULL_BLEND |
                          GTA4L_WORK_MID_F_SAMPLED_GFX | GTA4L_WORK_MID_F_CHAIN |
                          GTA4L_WORK_MID_F_CAND_STRICT));
    CHECK(r.cand_passes == 1u && r.cand_draws == 2u);
    CHECK(r.cand_strict_draws == 1u && r.cand_ambig_draws == 1u);
    CHECK(r.cand_src_w == 483u && r.cand_src_h == 803u);
    CHECK(r.cand_dst_w == 1200u && r.cand_dst_h == 2000u);
    CHECK(r.cand_area_kpx == 2400u);
    CHECK(r.reuse_checked == 4u && r.reuse_hits == 1u);
    CHECK(r.reuse_miss_sig == 2u && r.reuse_miss_gen == 1u);
    CHECK(r.reuse_rej_external == 3u && r.reuse_rej_load == 2u);
    CHECK(r.reuse_rej_body == 1u && r.reuse_rej_untracked == 4u);
    CHECK(r.reuse_hits_draws == 3u && r.reuse_hits_kpx == 28u);
    CHECK(r.reuse_hit_mid_passes == 1u && r.reuse_hit_full_passes == 1u);
    CHECK(r.large_area_kpx == 4800u && r.blend_area_kpx == 67200u);
    CHECK(r.overflow == 0u);

    // Overflow flag from features/word 8 bit 9 and independent cause bits.
    w[7] |= GTA4L_WORK_F_OVERFLOW | GTA4L_WORK_F_OVF_SAT16;
    w[27] = gta4l_work_checksum(w);
    CHECK(gta4l_work_decode(w, 0x1234u, &r) == 0 && r.overflow == 1u);
    CHECK((r.features & GTA4L_WORK_F_OVF_SAT16) != 0u);
    CHECK((r.features & GTA4L_WORK_F_OVF_SAT8) == 0u);
    pack(w, 7u, 0x1234u);

    // Wrong expected fence is refused only when one is supplied.
    CHECK(gta4l_work_decode(w, 0x1235u, &r) != 0);
    for (unsigned i = 0; i < GTA4L_WORK_WORDS; ++i) {
        uint32_t b[GTA4L_WORK_WORDS];
        memcpy(b, w, sizeof b);
        b[i] ^= 1u;
        // Every word is covered by the checksum, duplicate guards or validity checks.
        CHECK(gta4l_work_decode(b, 0x1234u, &r) != 0);
    }

    // Invalid class or missing validity bit is refused even with a valid checksum.
    w[8] = 9u | (1u << 8);
    w[27] = gta4l_work_checksum(w);
    CHECK(gta4l_work_decode(w, 0x1234u, &r) != 0);
    w[8] = 1u; // no validity bit
    w[27] = gta4l_work_checksum(w);
    CHECK(gta4l_work_decode(w, 0x1234u, &r) != 0);

    // Row scan: valid, duplicate same-seq, torn newest with older valid, conflict different seq, wrap.
    static uint32_t ring[GTA4L_WORK_ROWS * (2u + GTA4L_WORK_WORDS)];
    memset(ring, 0, sizeof ring);
    const uint32_t row_words = 2u + GTA4L_WORK_WORDS;
    uint32_t row[2u + GTA4L_WORK_WORDS];
    uint32_t torn = 0u, dup = 0u, conf = 0u;

    // One valid row at count=1 (slot 0).
    pack(w, 9u, 0x50u);
    row[0] = GTA4L_WORK_WORDS; row[1] = 1234u;
    memcpy(&row[2], w, sizeof w);
    memcpy(&ring[0], row, sizeof row);
    CHECK(gta4l_work_scan_rows(ring, 1u, 256u, 0x50u, &r, &torn, &dup, &conf) == 0 && r.seq == 9u);
    CHECK(torn == 0u && dup == 0u && conf == 0u);

    // Same fence, same seq in slot 1: duplicate counted, still accepted.
    memcpy(&ring[row_words], row, sizeof row);
    CHECK(gta4l_work_scan_rows(ring, 2u, 256u, 0x50u, &r, &torn, &dup, &conf) == 0 && r.seq == 9u);
    CHECK(dup == 1u && conf == 0u);

    // Same fence, different seq at newest slot: ambiguity rejects the lookup.
    memset(ring, 0, sizeof ring);
    pack(w, 9u, 0x50u);
    row[0] = GTA4L_WORK_WORDS; row[1] = 1234u;
    memcpy(&row[2], w, sizeof w);
    memcpy(&ring[0], row, sizeof row);
    pack(w, 10u, 0x50u);
    memcpy(&row[2], w, sizeof w);
    memcpy(&ring[row_words], row, sizeof row);
    torn = dup = conf = 0u;
    CHECK(gta4l_work_scan_rows(ring, 2u, 256u, 0x50u, &r, &torn, &dup, &conf) != 0);
    CHECK(conf == 1u);

    // Torn newest row with an older valid row below: older is used and torn counted.
    memset(ring, 0, sizeof ring);
    pack(w, 11u, 0x60u);
    row[0] = GTA4L_WORK_WORDS; row[1] = 1234u;
    memcpy(&row[2], w, sizeof w);
    memcpy(&ring[0], row, sizeof row);
    pack(w, 12u, 0x60u);
    memcpy(&row[2], w, sizeof w);
    row[0] = 29u; // torn count
    memcpy(&ring[row_words], row, sizeof row);
    torn = dup = conf = 0u;
    CHECK(gta4l_work_scan_rows(ring, 2u, 256u, 0x60u, &r, &torn, &dup, &conf) == 0 && r.seq == 11u);
    CHECK(torn == 1u && conf == 0u);

    // Slot wrap: count=514 places the newest row at slot 1 and looks back across slot 511.
    memset(ring, 0, sizeof ring);
    pack(w, 20u, 0x70u);
    memcpy(&row[2], w, sizeof w);
    row[0] = GTA4L_WORK_WORDS; row[1] = 1234u;
    memcpy(&ring[1u * row_words], row, sizeof row);
    pack(w, 19u, 0x6fu);
    memcpy(&row[2], w, sizeof w);
    memcpy(&ring[(GTA4L_WORK_ROWS - 1u) * row_words], row, sizeof row);
    torn = dup = conf = 0u;
    CHECK(gta4l_work_scan_rows(ring, 514u, 256u, 0x70u, &r, &torn, &dup, &conf) == 0 && r.seq == 20u);
    // Mismatching fence is not found.
    CHECK(gta4l_work_scan_rows(ring, 514u, 256u, 0x71u, &r, &torn, &dup, &conf) != 0);

    // Row snapshot decode (count, pid, 30 words) refuses a missing/zero count and torn guard.
    pack(w, 20u, 0x70u);
    memcpy(&row[2], w, sizeof w);
    row[0] = GTA4L_WORK_WORDS; row[1] = 1234u;
    CHECK(gta4l_work_row_decode(row, 0x70u, &r) == 0);
    row[0] = 29u;
    CHECK(gta4l_work_row_decode(row, 0x70u, &r) != 0);
    row[0] = GTA4L_WORK_WORDS;
    row[2 + 28] ^= 1u;
    CHECK(gta4l_work_row_decode(row, 0x70u, &r) != 0);

    // Wrap-safe fence and slot helpers.
    CHECK(gta4l_fence_ge(10u, 10u) && gta4l_fence_ge(11u, 10u));
    CHECK(!gta4l_fence_ge(9u, 10u));
    CHECK(gta4l_fence_ge(0x80000000u, 0x7fffffffu));
    CHECK(!gta4l_fence_ge(0x7fffffffu, 0x80000000u));
    CHECK(gta4l_fence_before(5u, 6u) && !gta4l_fence_before(6u, 5u));
    CHECK(gta4l_fence_slot_live(100u, 100u) && gta4l_fence_slot_live(163u, 100u));
    CHECK(!gta4l_fence_slot_live(164u, 100u) && !gta4l_fence_slot_live(99u, 100u));

    // CP counter conversion and gap buckets.
    CHECK(gta4l_work_cp_us(0u, 1920u) == 0u);
    CHECK(gta4l_work_cp_us(100u, 100u) == 0u);
    CHECK(gta4l_work_cp_us(100u, 100u + 1920u) == 100u);
    CHECK(gta4l_work_cp_us(100u, 100u + 19200u) == 1000u);
    CHECK(gta4l_work_gap_bucket(0u) == 0 && gta4l_work_gap_bucket(100u) == 0);
    CHECK(gta4l_work_gap_bucket(101u) == 1 && gta4l_work_gap_bucket(500u) == 1);
    CHECK(gta4l_work_gap_bucket(501u) == 2);

    // Timeline validation: status 31, completion, <64 slots around the read, epoch unchanged, plausible duration.
    uint64_t us = 0;
    CHECK(gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 100u, 101u, 110u, 163u, 31u, 1000u, 2920u, &us) && us == 100u);
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 4u, 100u, 101u, 110u, 120u, 31u, 1000u, 2920u, &us)); // epoch changed
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 99u, 101u, 110u, 120u, 31u, 1000u, 2920u, &us));  // not complete
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 100u, 101u, 164u, 164u, 31u, 1000u, 2920u, &us)); // slot overwritten
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 100u, 101u, 110u, 164u, 31u, 1000u, 2920u, &us)); // overwritten after read
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 100u, 101u, 110u, 120u, 16u, 1000u, 2920u, &us)); // bad status
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 100u, 101u, 110u, 120u, 31u, 0u, 2920u, &us));    // no start
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 100u, 101u, 110u, 120u, 31u, 2000u, 2000u, &us)); // empty interval
    CHECK(!gta4l_work_timeline_ok(100u, 3u, 3u, 3u, 100u, 101u, 110u, 120u, 31u, 1000u, 1000u + 192u * 500001u, &us)); // too long
    // Wrap-around fence 0xfffffffe -> 2: submitted 1, completion 2, slot live.
    CHECK(gta4l_work_timeline_ok(0xfffffffeu, 7u, 7u, 7u, 2u, 2u, 1u, 2u, 31u, 1000u, 1920u + 1000u, &us));
    CHECK(!gta4l_work_timeline_ok(0xfffffffeu, 7u, 7u, 7u, 2u, 2u, 0xfffffffeu + 64u, 0xfffffffeu + 64u, 31u, 1000u, 2920u, &us));

    // gpu194 schema 4 (GWP4) shares the pass Note ring with schema 3: a newer GWP4 row with the
    // same fence is skipped by the schema 3 lookup (never counted torn or shadowing GWK3).
    memset(ring, 0, sizeof ring);
    pack(w, 21u, 0x80u);
    row[0] = GTA4L_WORK_WORDS; row[1] = 1234u;
    memcpy(&row[2], w, sizeof w);
    memcpy(&ring[0], row, sizeof row);
    uint32_t p4[GTA4L_WORK2_WORDS];
    memset(p4, 0, sizeof p4);
    const uint32_t tattr = 1u | (80u << 1) | (1u << 13);
    p4[0] = GTA4L_WORK2_MAGIC;
    p4[1] = 7u;
    p4[2] = 0x2au;
    p4[3] = 1u;
    p4[4] = 1u | (1u << 3) | GTA4L_WORK2_META_DETAIL_VALID | GTA4L_WORK2_META_SECOND_DRAW |
            GTA4L_WORK2_META_D0_TS_VALID | GTA4L_WORK2_META_D1_TS_VALID | GTA4L_WORK2_META_TIMING_OK |
            GTA4L_WORK2_META_TARGET_ATTR | GTA4L_WORK2_META_OCC_VALID | GTA4L_WORK2_META_OCC_CAND |
            GTA4L_WORK2_META_OCC_OPT | GTA4L_WORK2_META_OCC_GEOM | (4u << GTA4L_WORK2_META_CLASS_SHIFT) |
            (15u << GTA4L_WORK2_META_SEL_SHIFT);
    p4[5] = 1u | (1u << 16);
    p4[6] = 10200u;
    p4[7] = 10000u;
    p4[8] = 10000u;
    p4[9] = 0u;
    p4[10] = 200u;
    p4[11] = 10000u;
    p4[12] = 1200u | (2000u << 16);
    p4[13] = 0x300u | (80u << 16);
    p4[14] = (tattr & 0xFFFFu);
    p4[15] = 2u | (100u << 16) | (1u << 24);
    p4[16] = 2200u;
    p4[17] = 6400u;
    p4[18] = 1400u;
    p4[19] = 2u | (2u << 16);
    p4[20] = 1u | (1u << 16);
    p4[21] = 1u;
    p4[22] = 1200u | (1200u << 16);
    p4[23] = 1200u | (2u << 16);
    p4[24] = 1100u;
    p4[25] = 1100u;
    const uint32_t top_flags = GTA4L_WORK2_TOP_GEOM | GTA4L_WORK2_TOP_REMOVABLE | GTA4L_WORK2_TOP_OPT |
                               GTA4L_WORK2_TOP_BLEND | GTA4L_WORK2_TOP_PREMUL;
    p4[26] = 0u | (top_flags << 8) | (2200u << 16);
    p4[27] = 1200u | (2400u << 16);
    p4[28] = GTA4L_WORK2_OCC_VALID;
    p4[29] = gta4l_work2_checksum(p4);
    row[0] = GTA4L_WORK2_WORDS;
    memcpy(&row[2], p4, sizeof p4);
    memcpy(&ring[row_words], row, sizeof row);
    torn = dup = conf = 0u;
    CHECK(gta4l_work_scan_rows(ring, 2u, 256u, 0x80u, &r, &torn, &dup, &conf) == 0 && r.seq == 21u);
    CHECK(torn == 0u && dup == 0u && conf == 0u);

    // GWP6 record decode, guards, checksum and partial-occlusion fields.
    struct gta4l_work2_record w2;
    CHECK(gta4l_work2_row_decode(row, &w2) == 0 && w2.valid == 1u);
    CHECK(w2.sample_seq == 7u && w2.fence == 0x10000002aull);
    CHECK(w2.pattern == 1u && w2.sample_mode == 1u && w2.class_id == 4u);
    CHECK((w2.meta & GTA4L_WORK2_META_DETAIL_VALID) != 0u &&
          (w2.meta & GTA4L_WORK2_META_SECOND_DRAW) != 0u &&
          (w2.meta & GTA4L_WORK2_META_D0_TS_VALID) != 0u &&
          (w2.meta & GTA4L_WORK2_META_D1_TS_VALID) != 0u &&
          (w2.meta & GTA4L_WORK2_META_TIMING_OK) != 0u &&
          (w2.meta & GTA4L_WORK2_META_TARGET_ATTR) != 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_VALID) != 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_CAND) != 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_OPT) != 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_GEOM) != 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_UNPROV) == 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_UNION) == 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_OVF) == 0u &&
          (w2.meta & GTA4L_WORK2_META_OCC_TS_GAP) == 0u &&
          (w2.meta & GTA4L_WORK2_META_CENSUS_OVF) == 0u);
    CHECK(w2.total_passes == 1u && w2.timed_passes == 1u);
    CHECK(w2.body_us == 10200u && w2.timed_pass_us == 10000u && w2.full_us == 10000u && w2.mid_us == 0u);
    CHECK(w2.tail_us == 200u && w2.slow_us == 10000u);
    CHECK(w2.target_w == 1200u && w2.target_h == 2000u && w2.slow_flags == 0x300u && w2.slow_fmt == 80u);
    CHECK(w2.target_attr == tattr && (w2.target_attr & GTA4L_WORK2_ATTR_RESOLVED) != 0u &&
          (w2.target_attr & GTA4L_WORK2_ATTR_SCANOUT_CAP) != 0u);
    CHECK(w2.slow_draws == 2u && w2.slow_scissor == 100u && w2.slow_mrt == 1u);
    CHECK(w2.d0_us == 2200u && w2.d1_us == 6400u && w2.pair_tail_us == 1400u);
    CHECK(w2.n_surv == 2u && w2.n_geom == 2u && w2.n_cand == 1u && w2.n_opt == 1u);
    CHECK(w2.n_cov == 1u && w2.n_union == 0u && w2.n_cap == 2u);
    CHECK(w2.save_kpx == 1200u && w2.save_opt_kpx == 1200u && w2.cover_kpx == 1200u);
    CHECK(w2.w_strict_us == 1100u && w2.w_opt_us == 1100u);
    CHECK(w2.top_ord == 0u && w2.top_flags == top_flags && w2.top_us == 2200u);
    CHECK(w2.top_save_kpx == 1200u && w2.top_region_kpx == 2400u);
    CHECK(w2.occ_flags == GTA4L_WORK2_OCC_VALID && w2.ts_bad == 0u && w2.align_bad == 0u);
    CHECK(w2.slow_pass_ord == 0u);
    // Every word is covered by checksum/guards.
    for (unsigned i = 0; i < GTA4L_WORK2_WORDS; ++i) {
        uint32_t b4w[GTA4L_WORK2_WORDS];
        memcpy(b4w, p4, sizeof b4w);
        b4w[i] ^= 1u;
        CHECK(gta4l_work2_decode(b4w, 0x2au, &w2) != 0);
        CHECK(gta4l_work2_decode(b4w, 0u, &w2) != 0);
    }
    CHECK(gta4l_work2_row_decode(row, &w2) == 0);
    row[0] = 29u;
    CHECK(gta4l_work2_row_decode(row, &w2) != 0);
    row[0] = GTA4L_WORK2_WORDS;
    CHECK(gta4l_work2_decode(p4, 0x81u, &w2) != 0);
    CHECK(gta4l_work2_decode(p4, 0u, &w2) == 0);
    CHECK(GTA4L_WORK2_MAGIC == 0x47575036u && GTA4L_WORK2_WORDS == 30u);

    if (failures) return 1;
    printf("PASS gta4l gpu work (%d checks)\n", checks);
    return 0;
}
