// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the gpu188 30-word workload Note validation in package/Gta4lGpuWork.h.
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
    w[7] = GTA4L_WORK_F_FULL | GTA4L_WORK_F_MID | GTA4L_WORK_F_PAIR_SC | GTA4L_WORK_F_BIG_COVER;
    w[8] = GTA4L_WORK_CLS_EXTRA_MID | (1u << 8);
    w[9] = lo16(12u, 58u);
    w[10] = lo16(1u, 0u);
    w[11] = lo16(28u, 0u);
    w[12] = lo16(3u, 4u);
    w[13] = lo16(10u, 0u);
    w[14] = lo16(1u, 1u);
    w[15] = lo16(1u, 1u);
    w[16] = lo16(2u, 5u);
    w[17] = lo16(1u, 0u);
    w[18] = b4(5u, 0u, 0u, 0u);
    w[19] = b4(5u, 0u, 0u, 0u);
    w[20] = b4(0u, 3u, 2u, 0u);
    w[21] = lo16(30u, 1u);
    w[22] = lo16(2u, 1u);
    w[23] = lo16(4800u, 2244u);
    w[24] = 0u;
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
    CHECK(r.primary_class == GTA4L_WORK_CLS_EXTRA_MID);
    CHECK((r.features & GTA4L_WORK_F_PAIR_SC) != 0u);
    CHECK(r.total_passes == 12u && r.total_draws == 58u);
    CHECK(r.full_main_passes == 1u && r.full_small_passes == 0u);
    CHECK(r.large_blend_draws == 3u && r.large_opaque_draws == 4u);
    CHECK(r.large_fbf_draws == 10u && r.large_unknown_draws == 0u);
    CHECK(r.full_sc_blend_draws == 1u && r.full_sc_opaque_draws == 1u);
    CHECK(r.full_pair_passes == 1u && r.proven_big_covers == 1u);
    CHECK(r.mid_passes == 2u && r.mid_draws == 5u && r.mid_sampled == 1u);
    CHECK(r.target_layout[0] == 5u && r.target_format[0] == 5u);
    CHECK(r.target_ubwc[1] == 3u && r.target_ubwc[2] == 2u);
    CHECK(r.occ_draws_full == 30u && r.occ_occluders_full == 1u);
    CHECK(r.occ_removed_full == 2u && r.occ_rej_full39 == 1u);
    CHECK(r.large_area_kpx == 4800u && r.blend_area_kpx == 2244u);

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

    // Row snapshot decode (count, pid, 30 words) refuses a missing/zero count and torn guard.
    uint32_t row[2u + GTA4L_WORK_WORDS];
    pack(w, 9u, 0x50u);
    row[0] = GTA4L_WORK_WORDS;
    row[1] = 1234u;
    memcpy(&row[2], w, sizeof w);
    CHECK(gta4l_work_row_decode(row, 0x50u, &r) == 0 && r.seq == 9u);
    row[0] = 29u;
    CHECK(gta4l_work_row_decode(row, 0x50u, &r) != 0);
    row[0] = GTA4L_WORK_WORDS;
    row[2 + 28] ^= 1u;
    CHECK(gta4l_work_row_decode(row, 0x50u, &r) != 0);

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

    if (failures) return 1;
    printf("PASS gta4l gpu work (%d checks)\n", checks);
    return 0;
}
