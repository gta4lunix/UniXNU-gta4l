# GTA4L A610 performance audit after gpu115

25 December 2026 · iPadOS 18.7.12 (22H390) · NativeMetal a3d44 · 1200 × 2000 at 60 Hz

**There is work left before changing blur.** First separate diagnostic overhead from normal display retirement. Then tackle the copy-back dependency and the time spent inside NativeMetal submission. Both can delay a frame even after the submit queue stops blocking. The data support targeting more frames within two refreshes (33.33 ms). They do not support a promise of 60 fps or a claim that blur accounts for most of the remaining GPU time.

This follows the [implementation audit](gpu-remaining-optimizations.md) and [hardware record](gpu-audit.md). It reviews existing diagnostics only. No source, settings, build, release test or device operation was involved.

## What reaches the display

I pooled the hardware latch histograms from loops 1–7, excluding startup loop 0 consistently. Each number counts intervals between latches during a swipe and the next 250 ms. The last two columns use job-count-weighted CP means, including the additional 650 ms settle window and 30 ms retirement allowance. They describe GPU work in a wider interval than the latch histogram.

| Run | 1 refresh | 2 | 3 | 4 or more | Compositor per job | Copy-back per job |
|---|---:|---:|---:|---:|---:|---:|
| gpu113 | 0 | 32 | 124 | 33 | 30.30 ms | 4.82 ms |
| gpu114c | 0 | 38 | 117 | 35 | 30.85 ms | 4.45 ms |
| gpu115 | 0 | 49 | 117 | 27 | 29.09 ms | 4.35 ms |

In gpu115, **117 of 193 intervals took three refreshes**. All seven loop medians were near 50 ms. The 17.07 ms mean swap-to-latch latency starts after the compositor has already done part of its work. It cannot stand in for either frame cadence or touch response. No recorded interval in these loops reached one refresh. The tests changed several switches together, with different screen states and different diagnostic overhead. The larger two-refresh share in gpu115 is worth reproducing.

One representative compositor job and one back copy in gpu115 cost about 33.44 ms of GPU time together, just over two refreshes. This is a budget estimate using 485 compositor jobs and 475 copies, not a matched frame trace. Removing one millisecond could matter near a deadline. Removing the entire copy still leaves the mean compositor job above 16.67 ms. CPU wall times below can overlap the GPU and must not be summed into this estimate.

## Ranked opportunities

### 1. Establish how much time the test itself adds

**All three runs wait for copy-back.** In [Gta4lGpuNative.cpp](../package/Gta4lGpuNative.cpp#L1541), enabling the damage checker forces the back-wait flag to 1, even if explicitly set to 0. In [flipAsyncFinish](../package/Gta4lGpuNative.cpp#L2564), the driver holds the presentation lock, maps the surfaces, runs verification, queues a copy and waits for its fence before returning the surface to the display work loop. Neither the call timer nor the latch timer includes that entire post-latch path.

The [damage checker](../scripts/build-gta4l-legacy-display-22H390.py#L1241) reads every eighth row outside the rectangle from two write-combined mappings. For a tiny rectangle that can approach 600,000 pixel reads (2.4 MB). The [frame audit](../scripts/build-gta4l-legacy-display-22H390.py#L2271) adds 76,000 sampled pixel reads and hashes per full frame. These are diagnostic costs. No elapsed time was recorded for them.

**First comparison.** Use the same scene, kernel and bundle as gpu114c. Keep the explicit back wait on in both arms. Toggle only the damage checker and frame audit together, with pass profiling off. Measure latch-to-copy-submit, copy-submit-to-retire and retire-to-next-submit. Keep a separate correctness run. Faster timing without verification does not establish that the image is correct.

### 2. Overlap or avoid the 4.35 ms copy without recycling stale pixels

The gpu115 copy ran on 1,078 of 1,079 flips. Its whole-run mean was 3.95 ms versus 4.35 ms in the gesture windows. At the last damage summary, 65% of the full-frame area was still being copied. A zero reuse-warning count under forced waiting cannot validate an early release. The warning checks the next presentation of a source, which can occur well after its first write.

**Correctness comes first.** At the common 768-swap checkpoint the checker found differences outside the proposed copy on 25/767 checks in gpu113, 17/767 in gpu114c and 26/767 in gpu115. The last gpu115 snapshot reached 36/1,023. The checker samples only some rows and logs the first mismatch on each failing frame for at most 16 frames. These are neither confirmed panel artifacts nor evidence that damage is safe. A 100% producer-table hit rate establishes lookup coverage only.

There is a reproducible lead. In gpu115 checks 205 and 206 the first differing pixel was (916,176), far from the tiny dirty regions near (352,40). Checks 335 and 336 both reported (614,1896) while the copy ended near row 1150. Both locations recur in gpu114c. A small alignment pad cannot cover these cases efficiently.

1. Compare the same transitions under full copy and history-based copy. Track surface generation, previous destination, producer completion, first destination write and changed tile coordinates. Compare visible RGB separately from alpha and distinguish stable alternating contents from new modifications. A full-copy control needs independent comparisons because the existing checker requires a cut.
2. If the divergence is real, repair the affected tiles or force a full copy on uncertain history. Check the next reuse against a full-copy reference. Avoid hard-coded screen coordinates.
3. Once equivalent, move the dependency to the first conflicting access. Allow unrelated CPU work and independent surfaces to proceed. Order GPU writers behind the destination fence and keep CPU access, mapping eviction and unknown producers conservative. The existing [slot check](../package/Gta4lGpuNative.cpp#L2650) alone cannot enforce first-write ordering.
4. Measure change in two-refresh share and post-latch idle time. A fence dependency can hide latency but still consumes GPU bandwidth. Skip a copy only when buffer age and redraw coverage prove it redundant.

### 3. Reduce the cost of inline submission

The earlier 12.48 ms wait largely moved inside the call. At the last backboardd timing sample, gpu113 spent 0.43 ms inside the queue call and 12.48 ms afterward. In gpu115 the figures were **9.40 ms inside and 0.081 ms afterward**. Total measured commit wall time fell from 12.91 to 9.48 ms, about 3.42 ms across these runs. The async change eliminated worker queuing in the sample. Claiming a 12 ms end-to-end saving would overstate the result.

The [NativeMetal patch](../patches/components/NativeMetal/gta4l-a610-gen6.patch) contains two places to investigate before touching shaders.

- **Batch preparation and submission.** The last gpu115 `p2` record reports 5.762 ms around `_commitBatchWithDirectLease`. The kernel `ksub tot` average is 138 µs across a different population. The larger interval includes direct-lease ordering, live seed handling and userspace batch construction. Measure the direct-commit lock and CPU-hold waits separately. Rust already stores plan, two preparation stages, deduplication, serialization, PM4 emission, cache clean and submit timings in `ProfPendingRecord.cpu_us`. Export their aggregates through the existing text channel. If emission dominates, reuse immutable state and suppress repeated binds within compatible batches. If cleaning dominates, coalesce overlapping dirty spans while preserving CPU/GPU ownership transitions.
- **Shadow preparation.** The three gpu115 `p2 r` means were 0.143 ms for reservation, 3.114 ms for preparation after acquisition, and the 5.762 ms above. The middle figure was 4.703 ms in gpu114c. It includes acquiring direct leases, waiting for overlapping writers, cache preparation and IOSurface locking. Time these separately. In `_beginDirectCpuCacheScopeForRanges`, each distinct matched token calls `nm_v2_resource_prepare_cpu_read`, which takes the device mutex and drains pending CPU writes. If many tokens match, batch preparation under one lock and deduplicate actual backing roots where cache state permits. Check lock ordering and retain all live leases until the read ends.

**Do not prioritize the raw shadow memcpy.** The gpu115 `sr` sample recorded 102 MiB in 59 ms total across all successful uploads, with 379 fresh-seed decisions involving unverified host imports. Even assigning all that time to those 379 decisions gives roughly 0.16 ms each. The counters have different sampling times from `p2`. They cannot explain several milliseconds of preparation by copy time alone. Count initial VM identity lookup failures separately from post-pin identity changes, then cache only verified ranges for their valid lifetime. Unknown mappings must continue to block unsafe reuse.

### 4. Recover useful pass data and target non-blur rendering

The gpu115 `pp` summary averages 23.3 ms per profiled commit, 23.2 ms in system-memory render passes. Its 1200 × 2000 entry at 31.5 ms is **the largest single pass observed**, per `format_pass_profile_report`. It is not the average cost of full-screen rendering. The summary spans a different workload from the active CP measurements. It identifies neither the shader nor the visual effect.

The asynchronous profiler formats a detailed report for each reaped record while the device state is locked. It attempts periodic file writes to two locations. The gpu115 log contains 136 dump-name occurrences in sandbox denials. Avoid report formatting on ordinary samples, aggregate numeric data in memory and publish a rotating summary through the existing kernel-text slot. Keep profiling off for timing controls.

Rank pass groups by cumulative GPU time during motion, grouped by stable pipeline signature, target size, scissor coverage, fetch count, cache flushes and waits. Then test these candidates independently.

- **Framebuffer fetch.** Separate the rectangle-barrier switch from store elision and profiling. Count real flushes and waits saved per frame. Preserve dependencies across overlapping draws and validate Control Center, glyphs and keyboard shadows against the conservative path.
- **Redundant full-screen work.** Identify adjacent passes on the same backing with no intervening read or ownership change. Merge only compatible passes, or narrow draw coverage where opacity and clipping prove invisible work. Changing Load to DontCare alone produces no A610 direct-render saving.
- **Repeated intermediate work.** Count identical mip chains, resolves and texture conversions by input generation and region. Reuse only when producer completion, format, sampling state and lifetime match. Pursue this only if those groups consume meaningful cumulative time.

## Decision rule

Use interleaved repeats with matched screen states. Report motion-only latch histograms, p95 gaps, paired GPU work and first-write safety. Compare against the repeat spread. Keep fallbacks for missing history or unknown writers. Reconsider blur when clean runs show which expensive passes actually sample a backdrop and how much time they consume. A transparency toggle changes multiple effects and cannot provide that attribution by itself.

## Evidence

Read-only host analysis used `rg`, `sed`, `sha256sum` and in-memory parsing of archived `gpuNNN/log.log` files. Sum the six `rf` bins from `touch latch loop` lines 1–7. For each of `act_cp` and `back_cp` on matching `touch gpu loop` lines, divide the sum of count × mean by total count. Exclude loop 0 consistently. The counters are rounded to integer microseconds. Whole-run figures use the last available sample for each tag. No new hardware or QEMU results are claimed.

Log SHA-256 prefixes are `7268fd5c510e62a4` (gpu113), `12262d73c994f364` (gpu114c) and `7e52c08c393c003f` (gpu115). The reviewed working tree was based on board `61f00d7` and NativeMetal `7b8620c`. Local content SHA-256 prefixes were `23045c0171b43caa` for Gta4lGpuNative.cpp, `f9aec6e722559a26` for the display generator and `d2aed0a182d36b72` for the NativeMetal patch.
