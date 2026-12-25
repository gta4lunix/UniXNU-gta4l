# Is blur limiting the A610 after gpu121?

GTA4L · iPadOS 18.7.12 (22H390) · 25 December 2026

**The leading cost is compositor rendering. Blur is a credible contributor, but its share is unknown.** Keep the damage-limited copy-back for now. The next useful comparison is the same backdrop moving under a translucent panel and under an opaque one, followed by timing the specific draws that disappear. Start with app scrolling as well as system overlays. The owner saw the original flicker mainly in apps.

## What the tablet measured

I rechecked the archived logs against the [earlier audit](gpu-post-115-audit.md) and [run record](gpu-audit.md). These are diagnostic builds, not board defaults. The timing comparison excludes startup loop 0 and all runs with the frame audit enabled.

| Loops 1–7 | gpu118, early release with copy | gpu121, copy disabled |
|---|---:|---:|
| Mean compositor GPU job | 27.27 ms | 24.9 ms |
| Mean GPU back copy | 4.27 ms | 0 |
| Motion intervals within two refreshes | 201/270 (74%) | 350/381 (92%) |
| Motion intervals taking at least three refreshes | 69 | 31 |
| Median interval in each loop | About 33 ms | About 33 ms |

The [touch script](../package/Gta4lGpuNative.cpp#L3593) swipes to widgets, back, into search and home. Its latch histogram covers the gesture plus 250 ms. Job counters include another 650 ms of settling and 30 ms for retirements. The rows describe different windows. A 33 ms median does not guarantee steady 30 fps. The benchmark does not measure navigation inside apps, video or a sustained Control Center animation.

**The immediate target is fewer missed two-refresh deadlines.** A representative gpu118 job pair takes 31.54 ms, leaving only 1.79 ms before 33.33 ms. Loop 3 averaged 29.13 + 4.56 = 33.69 ms, while loop 7 averaged 23.84 + 3.86 = 27.70 ms. Investigate which passes change between those workloads. These are job averages, not paired critical-path traces.

For 60 Hz with one copy and one compositor job per frame, the compositor would need to average at most **12.40 ms** before other GPU work. That requires saving about **14.87 ms**, or 55% of the current job. Even halving an 8 ms blur would save only 4 ms. That would be valuable for pacing but insufficient for 60 Hz. The 8 ms example is hypothetical.

### What changed since gpu115

- **Shadow uploads are no longer a priority.** In gpu118 the sampled shadow report showed 591 async retirements, 576 skips and one forced upload. The later upload sample totaled 3 MiB and 1 ms. The last commit report averaged 6.59 ms wall time with 73 µs after the queue call. CPU work can still affect deadlines, but adding it to the GPU means would double-count overlap.
- **Keep copy-back while investigating app correctness.** gpu121 saved a real copy job. The additional improvement in compositor time comes from one comparison with variable scenes. In separate verification runs, gpu120 without the copy showed seven sustained tile reversals versus two in gpu119 with it, over unequal run lengths. The longest runs were nine and three frames. This is a risk signal, not a measurement of app flicker. Neither test established correct app redraws. The copy also leaves some out-of-rectangle RGB differences unresolved.
- **The older clock and tiling experiments have low priority.** Raising the measured core clock did little in gpu99. That alone cannot distinguish bandwidth from cache stalls or synchronization. Broad GMEM replay and binning were slower and had VM faults. Earlier UBWC coverage was small. Revisit compression only if the expensive intermediate allocations are eligible and account for substantial traffic.

## Why the current evidence cannot assign a blur percentage

1. **A blur exists.** The [earlier shader investigation](gpu-audit.md#L1458) identified a multi-tap sampling draw in a captured batch. It did not measure that draw in gpu118. Texture filtering, shadows, masks, colour transforms and backdrop blur can all use similar sampling instructions.
2. **The old pass result is often misread.** gpu115 logged `pp n1049 tot23.3 s23.2 c0.0 b0.0 t1200x2000:31.5`. System-memory rendering dominated that sample. The 31.5 ms value was the largest single pass observed. It says nothing about the mean blur cost. The `c` field counts clears, not compute. Compute is accumulated separately and omitted from that header. No ranked backboardd pass lines appeared in the reviewed gpu116–121 logs.
3. **Check both render and compute paths.** In NativeMetal's `NativeAdrenoMetalV2.mm`, `nm_v2_is_compositor_name` includes backboardd. The Apple4 branch of `supportsFamily:` normally returns true there, while `supportsTileShaders` returns false. Comments describe a possible compute path for backdrop capture and variable blur on other systems. They do not establish which path 22H390 selects. Trace actual render pipelines and compute dispatches. Changing the advertised GPU family would also change unrelated rendering decisions.
4. **One pass can contain several effects.** In the [NativeMetal patch](../patches/components/NativeMetal/gta4l-a610-gen6.patch), `emitter.cpp` chooses a fragment shader candidate by draw-count voting. A cheap repeated glyph can outvote an expensive full-screen filter. Rust's `prof_group_sig` also uses the shader GPU address and buckets for scissor, fetch and waits. Addresses can move across boots and the bucket can change under optimization. Neither a short group ID nor a target size identifies an effect.
5. **Profiling perturbs the pipeline.** Each `emit_prof_ts` emits `CP_WAIT_FOR_IDLE` before reading the counter. Extra waits can exaggerate the cost of many short passes. The current profiler rotates up to 13 lines, but `nm_v2_timing_schedule` allocates four profiler messages per cycle at 18-second spacing. A complete ranking can require four cycles. The first header freezes the group ranking while subsequent totals continue accumulating. A short run may omit the savings and repeats lines entirely.

## Recommended experiment order

These are proposals. No setting was changed or test run for this audit.

1. **Keep gpu118 as the control.** Preserve copy-back and the same submission, display, clock and thermal settings. Keep expensive verification and profiling off for speed runs. Run separate correctness passes with identical gestures. Use warmed, interleaved A–B–B–A blocks and repeat them with the order reversed. Verify screen state, scroll distance, frame content and temperature. Reject runs with GPU restarts, dropped batches or CPU fallback.
2. **Measure material sensitivity.** Compare Reduce Transparency off and on in the same Settings list, a Photos grid with a translucent toolbar, search over a fixed wallpaper, and Control Center opening over identical static and moving backgrounds. Include an opaque scrolling view as a control. Separate opening, continuous motion and settling. Keep Reduce Motion and other accessibility choices unchanged. The transparency setting can alter blending, tint, layer count and contrast as well as blur. Treat the difference as the cost of the changed visual workload. If the scene barely changes, it is a weak test.
3. **Identify the actual work.** In separate diagnostic runs enable the existing `gta4l-nm-pass-prof=1` and timing channel. Collect `pp#`, `pp sv` and `pp rp` as well as the header. Record one scene per aggregation window. For mixed passes, extend attribution in a future build using the function names already read by `nm_v2_band_class`, compiled shader identity and specialization, input/output resource generations, texture levels and dispatch dimensions. Assign stable local labels to capture, downsample, horizontal/vertical filter, variable blur, shadow, upsample, final blend and unknown. Confirm each chain by following its output to the consumer. Do not infer a chain from a name alone.
4. **Quantify the difference.** Sample one suspected group at a time, rotating across equivalent frames. Compare whole-job CP time with profiling off and on. Report per-scene cumulative GPU milliseconds per displayed frame, invocation count, covered pixels, one/two/three-plus refresh shares and p95. Count each shared capture once. Report unknown and mixed work separately. For app scenes separate the app producer from backboardd and the kernel copy. If a scene changes appearance but its identified filter cost stays flat, investigate composition and synchronization instead.
5. **Accept an optimization only on clean runs.** Require a repeatable reduction beyond control variation in unprofiled job time or missed deadlines. Compare sharp text, glass edges, colour, shadow shape, scrolling and transitions. Check static and moving backgrounds across all three rotating surfaces, with panel observation for app flicker. A faster run with missing effects is a failed result.

## What to optimize once attribution is available

| Measured pattern | First implementation candidate | Constraint |
|---|---|---|
| Repeated capture or blur of an unchanged backdrop | Reuse the intermediate while only foreground text, icons or panel opacity animate. Share identical results across consumers within a frame first. | Match source generation, transform, crop, radius, edge mode, colour space, format and sampling state. Invalidate on uncertain writers or surface reuse. Never trust the reported dirty rectangle alone. |
| Small panel, large filter target | Limit capture and intermediate draws to the visible region plus the complete filter footprint. Propagate bounds backwards through downsample and upsample levels. | Include transformed sample offsets, bilinear footprint and edge handling. Fall back to full coverage for unknown or variable support. Check seams while scrolling. |
| Many repeated linear filter taps | For a verified fixed, separable kernel, check whether the shader already uses two axes and paired bilinear taps. Combine adjacent same-sign weights only when sampling is equivalent. | Preserve normalization, LOD, coordinate precision, premultiplied alpha and colour conversion. A new intermediate pass can cost more than saved taps. Benchmark the full chain. |
| Full-resolution, large-radius filter dominates | Test a smaller intermediate for the backdrop alone, then composite sharp foreground at native resolution. Reuse an existing mip level if suitable. | This can change quality. Evaluate it separately from equivalent optimizations. Avoid global resolution changes and preserve material edges. |
| Cost follows final blending or framebuffer fetch | Test the existing adjacent-pass merge mode 2 first, which excludes fetch passes. Separately measure rectangle-aware barriers and store elision against conservative settings. | Count actual merges, waits and flushes. Preserve dependencies and recheck Control Center glyphs, keyboard shadows and partial redraws. |
| Expensive app frames persist with an opaque backdrop | Trace app submissions, producer fences, texture uploads and redraw coverage. Compare against identical compositor-only transitions. | A compositor shader change cannot recover time spent waiting for the app to produce its frame. |

**Priority decision.** Start with the transparency comparison and the conservative merge experiment as independent tests. Pursue backdrop reuse or tighter filter bounds first if capture and blur dominate. If the largest groups are ordinary full-screen composites, prioritize pass merging, overdraw and cache barriers. Leave reduced-quality filters and global copy removal out of the baseline.

## Reproduction and scope

Host-only review used read-only source searches and archived hardware log parsing. For each `touch latch loop` 1–7, sum the six refresh bins. For `touch gpu loop`, weight each `act_cp` and `back_cp` mean by its own job count. Inspect the backboardd `pt`, `sa`, `sr` and `pp` records independently because they are staggered. No new QEMU, hardware or release-build result is claimed.

Board base `61f00d7` with local edits. Reviewed NativeMetal patch SHA-256 prefix `0bb24bffc4751e45`. Archived log SHA-256 prefixes are `7e52c08c393c003f` (gpu115), `2595d3eeb7d89f5f` (gpu118), `7d3c810849017f8e` (gpu119), `7e245ddd609c198c` (gpu120) and `be30ad15910bfa0c` (gpu121).
