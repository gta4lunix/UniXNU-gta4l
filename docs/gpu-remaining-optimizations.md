# GTA4L A610 performance audit and implementation plan after gpu112

25 December 2026 · iPadOS 18.7.12 (22H390) · 1200 × 2000 at 60 Hz

**The first remaining question is why the next compositor submission waits. The largest measured GPU cost is still the compositor job itself.** Code inspection across NativeMetal, `pm4-a740`, `Adreno740`, `Gta4lGpuNative.cpp` and the display generator turned up concrete root causes for both the `sa` zero-async / forced-upload behaviour (directly feeding the post-enqueue wait) and the earlier Control Center framebuffer-fetch failure, plus existing profiler machinery already built for A7XX that is only gated off on A610. Keep the visual workload unchanged while testing the driver.

This review covers the diagnostic configuration exercised in gpu112. The switches are opt-in. A stock board build does not reproduce that run. Source references use the working tree over board `61f00d7`, UniXNU `a1ccf85` and NativeMetal `7b8620c` with local changes. Component paths such as `objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm` or `cpp/pm4-a740/src/emitter.cpp` refer to the patched NativeMetal checkout; `drivers/Adreno740/...` refers to the patched UniXNU checkout. These revisions alone cannot reconstruct the images. See the [bring-up record](gpu-audit.md) for the experiment sequence. No new build, QEMU run, device test or release-kernel evaluation was performed.

## What the measurements actually cover

I recalculated loops 1–7 from the saved hardware logs, excluding loop 0 consistently. In gpu112 loop 0 had only 22 accepted requests. Each row gives the arithmetic mean of seven loop medians and the pooled share of gaps over 34 ms. The raw gaps are unavailable for calculating a pooled median.

| Run | Configuration | Requests | Mean of loop p50s | Gaps over 34 ms |
|---|---|---:|---:|---:|
| gpu100 | Earlier two-copy baseline | 441 | 54.45 ms | 357/413 (86%) |
| gpu107 | Async flip, damage, vsync and affinity | 614 | 31.14 ms | 254/586 (43%) |
| gpu110 | Repeat of gpu107 | 476 | 42.38 ms | 280/448 (63%) |
| gpu111 | Add CP page-table switches | 624 | 39.40 ms | 349/596 (59%) |
| gpu112 | Add eMMC IRQ, idle parking and thermal logging | 577 | 42.10 ms | 376/549 (68%) |

The repeat spread exceeds the apparent gain from the CP switch. The switch itself worked. Its independent effect on pacing is unresolved. Screen state varied, and the figures cannot support a precise FPS gain.

Three distinctions change the optimization priorities.

1. **Request cadence and display cadence differ.** In [Gta4lGpuNative.cpp](../package/Gta4lGpuNative.cpp) around lines 2798–2840, `presentPace(start)` records entry time for accepted async flips (`gta4l_gpu_flip_async` line 2835). The DPU latch comes later. At gpu112 monitor sample 31, 1,467 flips averaged 28.885 ms from queued swap to latch, including 20.271 ms to arm and 8.613 ms from arm to latch. Maximum latency was 82.645 ms. The 87 µs average call time measures the caller's work. It says little about visibility. The 797 “superseded” flips had a newer request waiting when retired. They were shown. There were zero async drains, GPU timeouts, latch timeouts or failures.
2. **The counters use different windows.** Touch mode 5 (`touchScript`, lines 2996–3106) resets `gActiveGaps` for each gesture and samples through 900 ms after it. GPU job totals (`native_adreno_job_owner`) span the whole loop, including four 1.6 s idle pauses (lines 3033–3095). Loop 1 contains 92 active requests and 159 compositor jobs. Dividing those job totals by active frames overstates cost. A quiet tail contributes a long gap only if another request arrives before the window closes. Long gaps need investigation individually.
3. **Load is sampled fence occupancy.** In `idleClock` (lines 998–1113), 955/1,653 active samples had outstanding work on either ring. Sampling every 20 ms aliases against 16.67 ms refreshes, misses 3–4 ms copy-back jobs and includes animation tails. The other 42% cannot be treated as recoverable GPU idle time. The CP timestamps measure job duration. Neither counter measures DDR utilization.

### Benchmark and measurement fixes (prerequisite)

All five fixes live in [Gta4lGpuNative.cpp](../package/Gta4lGpuNative.cpp) and [Gta4lGpuPresent.h](../package/Gta4lGpuPresent.h) (plus optional 3rd owner bucket in [Adreno740 patch](../patches/components/Adreno740/gta4l-a6xx-gen6.patch)):

1. **Record DPU latch cadence alongside request cadence.** In `flipAsyncVsync(uint64_t us)` (lines 2366–2380) and `flipAsyncWorker` fallback (line 2466), record `a.latchVsync = gVsyncIrqs` alongside `a.latchUs`. In `flipAsyncFinish()` (lines 2404–2448, under `gPresent.lock`, off IRQ), maintain `gActiveLatchVsyncPrev`, `gActiveLatchUsPrev`, `gActiveLatchGapsUs[1024]`, a 6-bucket refresh-count histogram `gLatchRefreshHist[6]` (`1, 2, 3, 4, 5, >=6` refreshes from `dticks = a.latchVsync - prev`, falling back to `(dtUs + 8333) / 16667` when VSync IRQ is inactive), and `newSurface = (a.slot != gActiveLastSlot)`. Emit `touch latch loop %u` with `latches`, `new_surf`, refresh-count histogram, `p50`/`p95`/`max`, and `misses = sum(dticks - 1)` during continuous motion.
2. **Measure input-to-latch latency (p50/p95).** In `touchPublish(bool down, int x, int y)` (lines 2869–2883, and optionally `gta4l_himax_publish` in [Gta4lHimaxTouch.c](../package/Gta4lHimaxTouch.c) lines 807–843), stamp `volatile uint64_t gTouchLastEventUs = naNow(nullptr)` and `gTouchEventSeq` on finger-down/motion samples. Snapshot `a.inputUs = gTouchLastEventUs` in `flipAsyncLocked()` and record `a.latchUs - a.inputUs` into `gActiveInLat[1024]` inside `flipAsyncFinish()`. Tag `gGestureFirstDownUs` at `i == 0` in `touchSwipe` to separate first-response latency from steady drag input-to-latch.
3. **Separate motion stalls from idle animation tails.** Replace binary `gActive` (`0/1`) with `gActivePhase`: `0` idle pause, `1` continuous motion (the 250–300 ms `touchSwipe` plus a short fixed active-motion tail, e.g. 250 ms), and `2` animation settle tail (remaining ~650 ms of the 900 ms post-swipe window). Report phase-1 `p50`/`p95`/`max`/`misses` separately from phase-2 settle gaps so a finished animation followed by an idle clock tick cannot masquerade as an 800 ms stall.
4. **Align GPU CP job counters with the active window.** Inside `touchScript` mode 5's `gesture()` lambda (lines 3044–3064), snapshot `native_adreno_job_owner`, `native_adreno_wait_outer` and `native_adreno_table_switches` immediately before `gActive = 1` and accumulate deltas right after `gActive = 0` (after a ~30 ms fence-drain settle inside the start of the 1,600 ms idle pause so jobs submitted near the edge retire into the active sum without perturbing the gesture), instead of spanning all four 1.6 s idle pauses.
5. **Stamp async copy-back CP time directly.** `flipBackSubmit()` (lines 2268–2309) currently passes `stamps = 0` in `backOpts`, which is why `gScanJobs == 0` and `copy=0 back=0` on the async path. `gta4l_present_job` ([Gta4lGpuPresent.h](../package/Gta4lGpuPresent.h) lines 270–308) already supports `opts->stamps != 0` for 1-copy jobs (adding 13 words to the 84-word IB, emitting `CP_REG_TO_MEM(CP_ALWAYS_ON_COUNTER)` after setup WFI, after copy-back CCU flush + WFI, and at job end). Allocate a 24-byte slot in the kernel scratch page (`kPresentBackStampOffset = 0xf60`, alongside `kPresentTsIova` at `0xf00` and `kPresentStampIova` at `0xf40`), pass it in `backOpts`, and read `(st[1] - st[0]) * 1000 / gAoKhz` on retirement in `presentRetireOne()` (lines 1359–1392) into `gFlipBackCpJobs`/`gFlipBackCpUs`/`gFlipBackCpMaxUs`. Optionally split `native_adreno_job_owner` into three buckets (`[0]` other user, `[1]` `job.is_ws`, `[2]` kernel `job.owner == 0`) in [Adreno740 patch](../patches/components/Adreno740/gta4l-a6xx-gen6.patch) lines 750–765.

---

## Ranked work remaining and implementation designs

### 1. Find and remove what blocks the compositor before kernel submission

The last gpu112 `pt` sample covered 904 commits. Mean wall time was 16.957 ms, with 1.020 ms through the queue call and **15.936 ms after it**. The corresponding latter averages were 9.894 ms in gpu110 and 14.399 ms in gpu111. CP table switching removed most CPU table switches while this delay persisted. The 17.519 ms between commits in gpu112 is elapsed time on the calling thread, including sleeps and excluding gaps of 200 ms or more.

#### Root cause found in NativeMetal

Inspection of `objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm` (in the [NativeMetal patch](../patches/components/NativeMetal/gta4l-a610-gen6.patch)) explains both why `pt[3]` is ~15.9 ms and why `sa` recorded `s693 a0 i0` in gpu108:

1. **Combined `pt` counter conflates two APIs.** `-commit` (lines 29403–29568) waits on `waitUntilScheduled` (`_scheduledHandlersDone`) via `iosCompositorSync` (lines 29536–29541); `-commitAndWaitUntilSubmitted` (lines 29576–29653) waits on `_submitDone` (lines 29635–29651). Both accumulate into `g_nm_v2_pt[3]` (`pt` post-`_commitBuffer:` time), and `-commit` starts `ptStartNs` after `_waitForActiveEncodersBeforeCommit` while `-commitAndWaitUntilSubmitted` starts before it.
2. **Serial submit-worker stall behind `needSyncRetire`.** In `_executeCommitOnSubmitQueueWithCoalesced:` (lines 27839–28827), after kernel submit (`_commitBatchWithDirectLease:` -> `nm_v2_batch_commit_with_seeds` -> Method 21 `SUBMIT_MANIFEST_FLEX`) and after `_markScheduledHandlersDoneWithQueue:` wakes CB #1's caller, **`needSyncRetire` (`tailReservationsHeld || hasShadowedPresent`, line 28518) blocks inside `nm_v2_wait_fence` (line 28622) while still holding `q->_submitExecuting = YES` on `_rtSubmitExecutor`**.
3. **Why almost every compositor shadow CB hits `needSyncRetire` (linked to Item 4).** Both `_shadowReadOnlyAtCommit` (line 25453) and `tailShadowReadOnly` (line 28507) reject any CB with `cb->_committedDirectWriteId != 0ULL`. Because `_registerCommittedShadowWritesIfNeeded` (lines 26815–26825) assigns a non-zero `_committedDirectWriteId` whenever a CB writes to **any** direct IOSurface — including the normal display framebuffer — every compositor frame that reads a shadow while drawing to its direct scanout target is forced off inline submission and into `needSyncRetire`. When CoreAnimation immediately encodes CB #2 and calls `commitAndWaitUntilSubmitted`, CB #2 sees `_submitExecuting == YES`, queues onto `_readyToSubmit`, and sleeps on `_waitCond` (`pt[3]`) for the remainder of CB #1's GPU execution plus shadow finalization.

#### Implementation design

**Part A — Per-stage timeline instrumentation (gate behind `gta4l-nm-timing=` / `gta4l-nm-pt2=1`)**

- **Constraint (gpu83/gpu86):** Use only `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)` and relaxed atomics — never `CLOCK_THREAD_CPUTIME_ID` on `backboardd`'s render thread.
- **Per-CB fields** on `NMV2CommandBuffer` (`NativeAdrenoMetalV2.mm:13580`), active only when `isWs && nm_v2_timing_enabled()`:
  - Timestamps: `_ptApiEnterNs`, `_ptEnqueuedNs` (after push to `_readyToSubmit`), `_ptWorkerStartNs` (`_executeCommitOnSubmitQueueWithCoalesced:` entry), `_ptResAcqStartNs`/`_ptResAcqEndNs` (around `_acquireShadowReservationsForEntries:`), `_ptUploadEndNs` (after `_prepareShadowEntriesForSubmit:`), `_ptKsubStartNs`/`_ptKsubEndNs` (around `_commitBatchWithDirectLease:`), `_ptSubmitDoneNs` (after `_markSubmitDone`/`_markScheduledHandlersDone`), `_ptOwnFenceStartNs`/`_ptOwnFenceEndNs` (around `needSyncRetire` `nm_v2_wait_fence`), `_ptWorkerReleaseNs` (after `_finalizeShadowEntriesAfterRetire:` + `_finishCommittedShadowWrites:`).
  - Metadata: `_ptFlags` (`isCaw`, `runInline`, `prevBusyAtEnqueue`, `syncRetire`, `shadowRO`), `_ptRejectMask` (reason inline was refused: `!preferInline`, `_submitExecuting`, `shadowBlock`, `waitOrSegBlock`, `notReady`, `lateOverlap`), `_ptQueueDepthAtEnq`.
- **Queue-wait vs wakeup separation:** Add `std::atomic<uint64_t> _ptLastWorkerExitNs{0}` on `NMV2CommandQueue` (line 13158), stamped right after clearing `_submitExecuting = NO` (lines 25607, 25761). At `_ptWorkerStartNs` for an offloaded CB, if `prevBusyAtEnqueue` and `_ptEnqueuedNs < prevExitNs <= workerStartNs`, attribute `prevExitNs - _ptEnqueuedNs` to `behindPrevBatchNs` and `workerStartNs - prevExitNs` to `workerWakeupNs`.
- **Reporting within the 63-byte / 16 s `nm_v2_kernel_text` budget:** Keep existing `pt` intact; add a 16-entry relaxed atomic array `g_nm_v2_pt_stage[16]` and emit a compact `p2` line (`p2 k<commit>/<caw> q<behindPrev>/<wakeup> r<resAcq>/<upload>/<ksub> f<ownFence>/<finalize> b<rejBusy>/<rejShadow>`) by stretching the tick cycle to 70 s (`t+0s pt`, `t+17s p2`, `t+34s ps`, `t+51s sa` — every interval > 16 s channel cooldown). Also call the tick helper from `_executeCommitOnSubmitQueueWithCoalesced:` (like `nm_v2_shadow_async_tick()` at line 28523) so steady scenes with cached texture descriptors cannot starve `nm_v2_timing_tick()`.

**Part B — Deferring final release of eligible reservations off `_rtSubmitExecutor`**

Respect the strict NativeMetal lock hierarchy DAG:
- `_directCommitLock` -> `_shadowCond` (never hold `_directCommitLock` across `[_shadowCond wait]`, lines 9855–9878).
- `_directCommitLock` -> `_ioSurfaceRootCond` (never inverted).
- `_queueCond` -> `NMV2_LOCK(cb)` (never acquire `_shadowCond` under `_queueCond`).
- **`st->_rtCompletionExecutor` must never call `[_shadowCond wait]`** (because `_inFlightDirectLeases` retire on that single serial executor, so waiting on `_shadowCond` there can deadlock against a lease queued behind it).

Two tiers of deferral:

1. **Tier 1 (primary, zero deadlock risk — under `gta4l-nm-shadow-async=1`):** Decouple read-only shadow reservations from unrelated direct writes (see Item 4 below). When a CB only reads shadows and its direct writes do not overlap any live shadow root:
   - `_deferShadowReadReservationsForEntries:mergedTailShadowSyncs fence:tailOwnFence` (line 10001) clears `r->_reserved = NO` immediately after kernel submit and increments `r->_asyncReaders` / raises `r->_asyncReadFence`.
   - `tailReservationsHeld` becomes `NO`, so `_rtSubmitExecutor` exits immediately without waiting on `nm_v2_wait_fence`, and dispatches completion to `st->_rtCompletionExecutor` (`lines 28708–28769`).
   - On `_rtCompletionExecutor`, `_completeWithWaitCode:` (lines 27449–27621) already performs all three lock-only, wait-free retirements after `nm_v2_wait_fence`: `_retireOrDeferDirectLease:tailDirectLeaseId` (line 27483), `_retireShadowReadReservationsForEntries:asyncReads` (line 27498), and `_finishCommittedShadowWrites:committedWrites committedDirectWriteId:committedDirectWriteId` (line 27529).
   - **Ordering preserved (no gpu56 regression):** `backboardd`'s `waitUntilScheduled` / `commitAndWaitUntilSubmitted` still blocks until `nm_v2_batch_commit_with_seeds` has queued the IB on the FIFO ring. Subsequent shadow uploads/writes wait on `r->_asyncReadFence` (line 10098).
   - **Tighten `_prepareShadowEntriesForSubmit:` (lines 10080–10108):** Wait on `r->_asyncReadFence` before taking `IOSurfaceLock(RO)` / `NMV2CpuPrepHold` (or drop/reacquire on wait), and clear `r->_asyncReadFence = 0` under `_shadowCond` once `r->_asyncReaders == 0`.
2. **Tier 2 (optional, only if `p2` shows genuine shadow-write CBs still stalling `_rtSubmitExecutor` — gate behind `gta4l-nm-shadow-retire-async=1`, default `0`):**
   - Add a **separate** serial executor `st->_shadowRetireExecutor` (never `_rtCompletionExecutor`, avoiding the `_shadowCond` wait deadlock in `_finalizeShadowEntriesAfterRetire:` line 10288 and `_beginDirectCpuCacheScopeForRanges:` line 8722).
   - Eligible only when `!hasShadowedPresent && !hasDirectCaptureWrite && !hasAnyPresent && tailCommitOk && allSubmittedFencesRetired && tailOwnFence != 0 && _pendingEventSignals.count == 0`.
   - Keep `r->_reserved = YES` and `r->_pendingWriteback = YES` until `_shadowRetireExecutor` finishes `nm_v2_wait_fence` + `_finalizeShadowEntriesAfterRetire:` + `_finishCommittedShadowWrites:`, so any CB touching the same shadow root blocks in `_acquireShadowReservationsForEntries:` while unrelated CBs proceed unblocked on `_rtSubmitExecutor`.

**Decision rule:** If `p2` shows `behindPrevBatchNs` accounts for most of the 15.9 ms post-enqueue wait and drops sharply once Tier 1 + Item 4 unlock `tailShadowReadOnly`, measure pacing before adding Tier 2. If `p2` shows GPU execution itself fills the timeline throughout the delay, prioritize Item 2 immediately. The 15.936 ms overlaps other stages and cannot be added to GPU time as potential savings.

---

### 2. Attribute GPU time by pass before changing visual quality

In gpu112 loops 1–7 the CP-stamped compositor job means span **18.69–27.39 ms**. The other submitters average 2.85–4.43 ms per job and include kernel presentation. The async path prints zero for the old scan-copy counters (fixed by Benchmark Fix #5 above).

A steady 60 Hz stream has 16.67 ms per refresh. With one compositor job per refresh, even the lightest loop mean exceeds that budget by 2.02 ms before any other GPU work. At 30 Hz the budget is 33.33 ms. In loop 4 a representative pair takes 27.389 + 4.262 = 31.651 ms, leaving 1.68 ms on a single ring. This is a throughput estimate. It does not predict latch time or prove one job pair for every frame.

The gpu100 census found roughly 12 passes per frame, three full-screen passes with about 18 draws each, and a 98% colour-load rate among the full-screen passes. The gpu99 clock comparison weakens the case for core frequency. It does not isolate bandwidth, texture sampling, blending or synchronization.

#### Key architectural discoveries from `pm4-a740`

1. **Userspace pass-level CP timestamp profiling already exists — it is only gated off by `!a610`.**
   - `CP_ALWAYS_ON_COUNTER` (`0x0980..0x0981`, 19.2 MHz XO) sits inside `CP_PROTECT` `PROT(9, RDONLY(0x008de, 0x00ae))` ([Gta4lGpuHw.c](../package/Gta4lGpuHw.c) lines 386–393), so user IB1/IB2 streams can read it directly via `CP_REG_TO_MEM` with **zero kernel ABI changes**.
   - `rust/native-metal-v2-ffi/src/lib.rs` (lines 565–567, 11257–11305, 11757, 11839) already allocates a 16 KiB client scratch BO (`g.profile_ts_bo`, 2,048 × 8-byte slots), cleans/invalidates it for non-IO-coherent SM6115 (`make_gpu_visible` / `make_cpu_visible`), and bridges to `nm_pm4_a740_profile_arm()` / `nm_pm4_a740_profile_take()` (`cpp/pm4-a740/include/pm4_a740/pm4_a740_cabi.h:216-235`).
   - `cpp/pm4-a740/src/emitter.cpp` already brackets SYSMEM 3D passes (`lines 7966, 8049, 8340–8352, 8382`), but gates off batch start (`3868`), blits (`3994`), compute (`8714`), barrier counting (`11388`), and batch end (`11693`) with `!a610`, and omits bracketing on the A610 drawless clear-only pass (`4040–4138`).
2. **Correction on SYSMEM load/store costs (`cpp/pm4-a740/src/sysmem_3d.cpp`).**
   - On A610 SYSMEM (`RM6_DIRECT_RENDER`), **`MTLLoadActionLoad` vs `MTLLoadActionDontCare` emits zero PM4 difference** — `emit_sysmem_render_pass_begin_mrt()` (lines 784–1600) emits no tile load blit for `LOAD`. The 98% colour-load rate from gpu100 matters for GMEM, not SYSMEM pass entry; SYSMEM memory reads come from blending (RMW), depth/stencil test, partial `colorWriteMask`, and framebuffer fetch.
   - Real SYSMEM load/store levers are **`MTLLoadActionClear`** (emits a full-target A2D solid-color `CP_BLIT`, lines 1134–1370) and **`MTLStoreActionDontCare`** (`emit_sysmem_render_pass_end()` lines 2096–2140 unconditionally calls `emit_a610_pass_end_ccu_flush()` even when `store_action == NM_STORE_ACTION_DONT_CARE`).
3. **Exact root cause of why boundary-only framebuffer-fetch barriers broke Control Center (gpu74–gpu76).**
   - **Bug 1 (`emitter.cpp:11371–11386`):** In `case NM_CMD_BARRIER:` on A610, any barrier while `writer.in_pass()` is true fell into `else { st = writer.drain_a610_cp_writes(); }` — silently **dropping** every in-pass `fb_fetch_only=1` barrier (`NM_V2_DRAW_BUNDLE_FB_FETCH_BARRIER`) emitted by `NativeAdrenoMetalV2.mm` (lines 38840–38929)!
   - **Bug 2 (`emitter.cpp:8223`):** `need_sys_pre_fb_barrier` called `writer.emit_a740_fb_fetch_barrier()` (`ib_writer.cpp:2447–2481`), which on non-A750 emits `PC_CCU_FLUSH_COLOR_TS` -> **`CACHE_INVALIDATE` BEFORE `CP_WAIT_FOR_IDLE`**, invalidating UCHE before the CCU flush finishes draining.
   - Because `NativeAdrenoMetalV2.mm:38840–38929` **already tracks per-draw 64×32-tile-aligned `_fbDirtyRects` (up to 16 rects) and `_fbDirtyMask`**, fixing those two emitter bugs lets us replace the blanket per-draw `a610_draw_barrier_ = 2` (`ib_writer.hpp:401–412`, 8 dwords: `PC_CCU_FLUSH_COLOR_TS + WFI + CACHE_INVALIDATE` before every fb-fetch draw) with exact dirty-rect barriers!

#### Implementation design

1. **Enable A610 pass-level CP timestamp profiler (`gta4l-nm-pass-prof=1`, zero kernel ABI change):**
   - In `cpp/pm4-a740/src/emitter.cpp`: remove `!a610` on `prof_is_armed()` at lines `3868`, `3994`, `8714`, `11693`, move `if (prof_is_armed()) t_prof.cur_barriers++;` above the A610 early `break` at `11372`, and bracket the A610 drawless clear-only pass (`4040–4138`) with `emit_prof_ts`. **Keep `!a610` on `emit_prof_ctr_select()` / `emit_prof_ctr_snapshot()`** (`3869`, etc.) because those touch A7XX perfctr registers!
   - Extend `NmPm4PassProfileEntry` (`pm4_a740_cabi.h:216–235` + matching Rust `#[repr(C)]` struct in `rust/native-metal-v2-ffi/src/lib.rs`) using data already in scope inside `emitter.cpp` (zero schema changes):
     - From `NmRenderPassBeginPayload`: `pixel_format`, `render_width`, `render_height`, `sample_count`, `c0_load`/`c0_store`/`ds_load`/`ds_store`, `color_count`, `target_va` (`rp.colors[0].va`).
     - From `NM_CMD_SET_VIEWPORT_SCISSOR` (`emitter.cpp:2832–2860`): union scissor bounding box and summed scissor pixel coverage (`scissor_pct`).
     - From `NM_CMD_BIND_RENDER_PIPELINE` (`2459`) & draw loop (`8382`): `fb_fetch_draws` (`IbWriter::a610_fb_pipe_`) and fragment shader VA/hash (`rp_pl.fs_va`) to identify blur vs backdrop vs blend shaders.
     - From `IbWriter` counters: per-pass deltas for `emitted_wfis`, `emitted_ccu_flushes`, `emitted_uche_invals`, `emitted_fb_barriers`.
   - In `rust/native-metal-v2-ffi/src/lib.rs`:
     - Replace the synchronous `nm_v2_wait_fence` at lines `12807–12810` with a small ring of 4–8 scratch BOs reaped asynchronously on later commits (matching `g.linear_fb_adapt.pending` at lines `11314–11326, 12798–12804`), or 1-in-N sparse sampling, so profiling does not stall pacing.
     - Trigger via `gta4l-nm-pass-prof=1` (read via `sysctlbyname("kern.bootargs")`), write full per-pass tables to `/tmp/nm_prof_dump_<pid>.txt`, and emit a compact top-bucket summary over `nm_v2_kernel_text()`.
   - Run a two-phase measurement: (a) bracket all passes/blits with `CP_WAIT_FOR_IDLE + CP_REG_TO_MEM(0x0980)` (5 dwords, proven on A610) and compare total CP duration against an uninstrumented `gpu-timeline=1` baseline to quantify WFI overhead; (b) if needed, re-bracket only the top expensive groups (or evaluate pipelined `CP_EVENT_WRITE(RB_DONE_TS | TIMESTAMP)` for RB-only passes).
2. **Safe framebuffer-fetch barrier reduction (`gta4l-nm-fbf-rect=1`, off by default):**
   - Fix `emitter.cpp:11372`: when `a610 && writer.in_pass()`, route `inline_args[0] == 1 && inline_args[1] == 0` (`fb_fetch_only`) to `writer.emit_a610_fb_fetch_barrier()`, and general in-pass barriers to `writer.emit_a610_dirty_barrier()` / `emit_a610_full_barrier()`.
   - Fix `emitter.cpp:8223` (`need_sys_pre_fb_barrier`): call `a610 ? writer.emit_a610_fb_fetch_barrier() : writer.emit_a740_fb_fetch_barrier()` so Draw #0 always gets `PC_CCU_FLUSH_COLOR_TS -> WFI -> CACHE_INVALIDATE` in valid A6XX order.
   - Under `gta4l-nm-fbf-rect=1`, set `IbWriter::a610_draw_barrier_ = 0` so only the frontend's 64×32-tile-aligned dirty-rect + MRT-mask barriers (`NativeAdrenoMetalV2.mm:38840–38929`) and `need_sys_pre_fb_barrier` fire. Gate on Control Center (`cc black == 0`), keyboard shadows, widgets and Safari.
3. **Conditional pass-profile-driven optimizations (implement only if pass timestamps prove material savings):**
   - **`MTLStoreActionDontCare` flush elision:** Track `pass_color_store_needed_` and `pass_depth_store_needed_` on `IbWriter` from `rp.colors[*].store_action` / `rp.depth_stencil.store_action`; skip `PC_CCU_FLUSH_{COLOR,DEPTH}_TS` in `emit_sysmem_render_pass_end()` (`sysmem_3d.cpp:2096–2140`) for `DONT_CARE` attachments (primarily saves depth/small-target tail flushes).
   - **SYSMEM adjacent same-target pass merging:** Existing pass fusion (`rust/metal-plan/src/batch_builder.rs:10985–11140`) exits on `d2.render_mode != RenderMode::Gmem`. If pass profiles show frequent consecutive SYSMEM passes on the same `target_va` with `P2 LoadActionLoad` and no intervening read/blit/CS, merge them to remove `emit_a610_pass_end_ccu_flush()`, inter-pass `emit_a610_dirty_barrier()` WFI + UCHE invalidate, and `CP_SET_DRAW_STATE(disable_all_groups)`.
   - **Full-overwrite `MTLLoadActionClear` elision:** Only if drawless/pass-begin A2D clears show significant ms and the pass is provably opaque over full `render_width × render_height` (no blend, no fb-fetch, full write mask, no discard).
   - **Repeated intermediate / mip reuse:** Group pass profiles by `(target_va, fs_va, width, height)` to spot repeated intermediate builds with identical inputs and valid lifetime before touching sampling/blurs.
4. **UBWC eligibility & byte-volume census (diagnostic, zero layout change):**
   - `nm_v2_a610_ubwc_note()` (`NativeAdrenoMetalV2.mm:42072`) is currently only called on standalone `newTextureWithDescriptor:` (`area >= 16384`), not on `MTLHeap` (`nm_v2_heap_color_layout_for_desc()`, `area >= 32768`, lines 18910–18978). Meanwhile `nm_v2_a610_ubwc_private_rt()` (lines 1270–1279) rejects `IOSurface`, `Shared`, `MTLTextureUsagePixelFormatView`, `MTLTextureUsageShaderWrite`, `mips > 1`, and formats outside the 5-format allowlist (`ubwc_a740.cpp:412–422`), explaining why only 39 small `124×204` textures qualified in gpu109.
   - Add an atomic 10-bucket census `g_nm_v2_ubwc_census` (count + bytes for qualified standalone, qualified heap, and first-match rejection reasons: IOSurface, Shared, `PixelFormatView`, `ShaderWrite`, `mips/layers/non-2D`, unsupported format, small area, MSAA/depth) logged over `nm_v2_kernel_text()`. Expand UBWC (e.g. `BGRA8`/`sRGB`-safe `PixelFormatView` or `mips > 1`) only if the census shows large private RT byte volume blocked by a safe-to-relax gate.
5. **Host tests (`cpp/pm4-a740/tests/pm4_a740_test.cpp`, via `tools/run_cpp_tests.py` with ASan/UBSan):**
   - `test_a610_pass_profile_timestamps`: verify `a610_assert_a6xx_only()` passes (zero A7XX perfctr packets), `WFI + CP_REG_TO_MEM(0x0980)` brackets batch/SYSMEM/drawless-clear/blit/CS, and extended metadata fields populate accurately.
   - `test_a610_inpass_fb_fetch_barrier_routing`: verify in-pass `NM_CMD_BARRIER(fb_fetch_only=1)` and `need_sys_pre_fb_barrier` emit `PC_CCU_FLUSH_COLOR_TS -> WFI -> CACHE_INVALIDATE` (never `CACHE_INVALIDATE` before `WFI`), and verify non-overlapping vs overlapping draws with `a610_draw_barrier_ = 0`.
   - `test_a610_dont_care_store_flush_elision`: verify `DONT_CARE` skips pass-end CCU flush while `STORE` preserves it.

---

### 3. Make the async display path verifiable, then revisit copy-back

The [display generator](../scripts/build-gta4l-legacy-display-22H390.py) returns early on successful async submission at line 1855, bypassing `gta4lDamageCheck` (lines 1888–1890) and `gta4lFrameAudit` (line 1953). `finishAsyncFlip` (lines 1997–2024) calls `damageCommit(false)` without ever running either check, so the gpu112 damage summary at 1,280 swaps reports 65% copied, 1,279 cuts and **zero checks**. A zero error count here provides no stale-region evidence.

#### Four concrete hazards found in `Gta4lGpuNative.cpp`

1. **Coarse & fail-open fence snapshot (`flipAsyncLocked` lines 2511–2529, `flipAsyncFencesDone` lines 2337–2342):** Snapshots ring-global `f[0]`/`f[2]` (`native_adreno_both_rings_fences`). A late producer still on NativeMetal's `_submitQueue` escapes the snapshot (only masked today by `iosCompositorSync` `waitUntilScheduled`), unrelated SpringBoard/app jobs behind `backboardd`'s render delay the flip arm, and if `native_adreno_both_rings_fences()` returns `false`, `flipAsyncFencesDone()` returns **`true`** (fail-open!) and arms blindly. `flipAsyncWorker` (line 2459) also arms unconditionally after 100 ms.
2. **Copy-back retirement races in `flipAsyncFinish()` (lines 2404–2448):**
   - `flipBackSubmit()` (lines 2268–2309) queues copy-back `A -> B` and returns `1` immediately, then `flipAsyncFinish()` calls `done(ctx, 1)` -> `retireSwap` before `p.pendingFence` retires. While ring-0 GPU writes by `backboardd` into `B` are FIFO-ordered after `A -> B` (A610 has a single ring, [Adreno740 patch](../patches/components/Adreno740/gta4l-a6xx-gen6.patch) line 417), any **CPU write** to `B` after unpin races directly with the in-flight A2D copy-back on non-IO-coherent DRAM.
   - If `flipBackSubmit()` fails after 5 retries (line 2303), it still returns `1` and retires the swap without running copy-back or invalidating `damageSeq`.
   - `presentRetire()` at line 2431 is gated on `if (a.dst)` — if a frame has `a.dst == nullptr` (`gNoBack=1` or geometry change), `p.pendingFence` is never retired.
   - Unlike `presentLocked()` (line 2538), `flipAsyncLocked()` (lines 2494–2500) calls `presentSurface()` before retiring `p.pendingFence`, risking `kIOReturnBusy` if a 3rd/4th surface triggers slot eviction.
3. **No bridge to per-layer IOMFB event/value waits:** QuartzCore populates user request `+0x50 + 8*layer` (`uint64_t waitValue`) and `+0x2a8 + 4*layer` (`uint32_t eventPort`, `IOMobileFramebufferSwapSetEventWait`), alongside dirty rect `+0x298`/`+0x2cc` -> kernel `+0x1a1`/`+0x228` ([gpu-audit.md](gpu-audit.md) lines 2088–2091). `OriginalLegacySwapRequest`'s kernel offsets for the translated layer event object and `waitValue` have not yet been extracted from 22H390 `IOMobileFramebufferLegacy::swap_submit` (`0xfffffff004c20588`), and `Adreno740` has no bridge to them.
4. **2-buffer assumption in `damagePrev`:** `Gta4lLegacyDisplay` ([display generator](../scripts/build-gta4l-legacy-display-22H390.py) lines 760–764) tracks only one `damagePrev[4]`, assuming strict 2-buffer alternation, whereas gpu106 observed three-surface windows ([gpu-audit.md](gpu-audit.md) line 2063).

#### Implementation design

1. **Async damage-check & frame-audit verification hook (opt-in under `gta4l-fb-damage-check=1` / `gta4l-frame-audit=1`):**
   - **Safe hook point:** Inside `flipAsyncFinish()` ([Gta4lGpuNative.cpp](../package/Gta4lGpuNative.cpp) line 2432), strictly **after** `presentRetire()` (confirming frame N−1's copy-back retired) and **before** `flipBackSubmit(a.src, a.dst, &a.back)` and `done(ctx, 1)`. At this point `a.src` has completed producer GPU rendering, `a.dst` is off screen and has not yet been overwritten by Frame N's copy-back or returned to `backboardd`, and running on `flipAsyncWorker` never blocks the display work loop.
   - **Cache-coherent surface reads on non-IO-coherent A610:** Map `a.src->desc` and `a.dst->desc` lazily per `PresentSurface` slot (`gPresent.surf[4]`, evicted with the slot) using **`kIOMapAnywhere | kIOMapReadOnly | kIOMapWriteCombineCache`** (uncached/WC RO reads DRAM directly with zero risk of dirty D-cache writeback corrupting GPU memory; sampling every 8th row × 8th pixel for frame audit or strided outside-damage rows takes ~0.5–1.5 ms on `flipAsyncWorker` only when enabled). Alternatively, use a strictly read-only cached mapping with `FlushPoC_DcacheRegion` per sampled row before reading (never reuse writable cached `backMaps`).
   - Pass an optional pre-copy-back verification callback (plus `surface` cookie, `damageCut`, `backRect[4]`) into `gta4l_gpu_flip_async` so `gta4lDamageCheck` and `gta4lFrameAudit` run identically on async flips and log real `checks` and `bad` counts.
2. **Close the `flipAsyncFinish()` copy-back retirement races:**
   - Unconditionally call `presentRetire()` in `flipAsyncFinish()` whenever `p.pendingFence != 0` (outside `if (a.dst)`), and retire `p.pendingFence` in `flipAsyncLocked()` before any `presentSurface()` eviction.
   - Track `uint64_t writeFence` on `PresentSurface` (`dst->writeFence = reply.fence` in `flipBackSubmit()`) and log `gBackStillRunningOnReuse` if a surface is re-submitted while its `writeFence` is unretired.
   - On `flipBackSubmit()` failure, return an error flag to `finishAsyncFlip` that resets `damageSeq = 0` (forcing full-frame copy-back next swap) rather than silently trusting `B`.
   - Add `gta4l-fb-flip-back-wait=1` (enabled automatically under verification mode `gta4l-fb-damage-check=1`) to wait on `presentWaitFence(reply.fence, gFbGpuTimeoutUs)` on `flipAsyncWorker` before calling `done(ctx, 1)`, guaranteeing zero CPU-write vs A2D-copy-back overlap.
3. **Exact producer-surface readiness (two complementary layers):**
   - **Layer A — Physical-backing producer table in `Adreno740` (zero ABI/NativeMetal change):** Maintain a 64-entry LRU table keyed by `(uint64_t phys0, uint64_t bytes)` (first physical page `spans_[0].physical` + length, matching `desc->getPhysicalSegment(0, &len, kIOMemoryMapperNone)`) protected by an IRQ-safe `IOSimpleLock`. On every write-access BO import in `NativeAdrenoSubmit::submit` (excluding the kernel presentation client), record `{ring, fenceNumber, ++writeGen, recoveryEpoch}`. Export `native_adreno_surface_fence(phys0, bytes, &ring, &fence, &gen, &hwDone)` to `Gta4lGpuNative.cpp` so `flipAsyncLocked()` waits only for `source`'s exact `(ring, writeFence)` instead of ring-global `f[0]`. Fall back to ring snapshot if untracked, and make `flipAsyncFencesDone()` **fail-closed** (`return false` when fence state is unavailable; return `0` from `flipAsyncLocked()` to take the sync path).
   - **Layer B — Per-layer IOMFB event/value waits:** Offline on the 22H390 kernelcache, disassemble `IOMobileFramebufferLegacy::swap_submit` (`0xfffffff004c20588`) and its selector-5 user-client wrapper to extract the kernel offsets in `OriginalLegacySwapRequest` for layer 0's `IOSurfaceSharedEvent *` and `uint64_t waitValue` (from user `+0x2a8` and `+0x50`). Add a diagnostic logger (`gta4l-fb-event-log=N`) correlating `(event, waitValue, signaledValue)` against the producer table's `(writeFence, writeGen)` at `validateSwap` and `kickOnce`. Once confirmed, require both event submission/readiness and matched producer fence retirement so late producers cannot escape even if `iosCompositorSync` is relaxed; match `(eventId, waitValue) -> producerFence` at submit time so arming still fires on GPU IRQ without waiting for a userspace completion-queue hop.
4. **Per-surface damage history & phased copy-back elimination:**
   - Replace single `damagePrev[4]` in [display generator](../scripts/build-gta4l-legacy-display-22H390.py) with a 4-entry `SurfaceDamageState { desc, lastSeq, accRect[4], fullNeeded }` table. On each swap `(seq q, rect R, surface A)`, union `R` into `accRect` of every other tracked surface (`desc != A`) and clear `A`'s `accRect` once presented; on any gap, blank swap, missing rect, or failed copy-back, set `fullNeeded = true` on all other surfaces. When copying `A -> B`, copy `B.accRect` (16 px aligned), skip copy-back if `!B.fullNeeded && B.accRect[2] == 0`, or copy full frame if `B.fullNeeded`.
   - **Phased elimination test (after async verification confirms `bad=0` and exact producer readiness is live):** Run matched A/B with `gta4l-fb-copyback=0` + async `gta4l-frame-audit=1` + panel inspection. If sustained tile flips stay `0`, the earlier gpu62 stale regions were missed producer waits and copy-back can be eliminated entirely (removing the 3–4 ms copy-back job and half the TTBR switches). If sustained flips reappear (QuartzCore partial-damage omission), keep per-surface damage-cut copy-back.
   - Note on rectangle splitting: replaying gpu107's first 300 damage records (299 consecutive cuts, 16-pixel aligned) showed bounding boxes covered 477,455,792 pixels vs 477,298,864 for exact two-rectangle unions — only two cuts improved (**0.033%** saved before extra command overhead). Per-surface damage history and producer-readiness gating are far higher leverage than rectangle splitting. The older gpu94 wide-texel test also gave a modest difference (4.84–5.02 ms vs 5.16–6.03 ms on the full-frame path).

---

### 4. Resolve the shadow alias and eligibility questions

In gpu108, `sa s693 a0 i0 k91 u7 f594 w0/0` meant 693 synchronous retirements, zero async releases or inline read-only submissions, 91 skipped uploads, seven invalid/changed-seed uploads, and 594 forced uploads with a fresh seed and direct alias. Code inspection of `objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm` uncovered the exact code responsible for both `a0 i0` and `f594`.

#### Smoking Gun #1: Why `a0 i0` happened (100% read-only shadow rejection)

Both read-only predicates — commit-time `_shadowReadOnlyAtCommit` (lines 25451–25475) and submit-time `tailShadowReadOnly` (lines 28494–28517) — check `cb->_committedDirectWriteId == 0ULL` (line 25453 and line 28507). However, `_registerCommittedShadowWritesIfNeeded` (lines 26815–26825) -> `_registerCommittedShadowWritesForExplicitRoots:` (lines 8875–8881) allocates a non-zero `_committedDirectWriteId` for **any** direct write in the CB (such as `backboardd` rendering to its direct IOSurface framebuffer), even when zero live shadow roots overlap that write! Additionally, commit-time `hasDirectShadowOverlap` (line 25379) rejects direct **read** overlaps and unverified `bytesNoCopy` host buffers (`vmObjectId == 0`), and line 25457 rejects `kNMV2ShadowAccessDirectRead`.

#### Smoking Gun #2: Why `f594` happened (excessive forced shadow uploads)

In `_prepareShadowEntriesForSubmit:` (lines 10064–10095), `g_nm_v2_sa[4]` (`f`) increments whenever `seedFresh == YES && hasDirectAlias == YES`, where `hasDirectAlias = hasLeasedAlias || ((e->_accessFlags & (kNMV2ShadowAccessDirectRead | kNMV2ShadowAccessDirectWrite)) != 0u)`. Four over-broad triggers force uploads on unchanged seeds:

1. **Unverified `NMV2HostImportLeaseAnchor` wildcard (`nm_v2_phys_ranges_may_overlap`, lines 3709, 3782–3788):** If `backboardd` holds **even one** live `newBufferWithBytesNoCopy:` buffer whose `nm_v2_query_vm_object_identity` returned `vmObjectId == 0` (e.g. multi-region buffer or submap), `nm_v2_phys_ranges_may_overlap` returns `YES` against **every single shadow root on every single frame**, forcing `hasLeasedAlias = YES` globally (and also forcing `hasDirectShadowOverlap = YES` at commit time!).
2. **Active RO direct `NMV2IoSurfaceRoot` (`_acquireLiveDirectLeasesOverlappingRanges:`, lines 8459–8483):** Matches any active direct root regardless of `_gpuAccessMask` (`(dr->_gpuAccessMask & 2u) == 0u` cannot be GPU-written) and regardless of `!dr->_cpuMappedDirectly`.
3. **Whole-surface span & unwritten RW direct roots:** `rRange` (lines 8467–8468) spans `[0, dr->_totalPinBytes)`, so on a mixed bi-planar IOSurface (plane 0 direct, plane 1 shadow), plane 0's root always overlaps plane 1's shadow. Furthermore, direct GPU writes already invalidate live shadow roots in `_finalizeShadowEntriesAfterRetire:` (line 10261) and CPU paths already call `_invalidateShadowRootsOverlappingRange:` (line 9254), yet `NMV2IoSurfaceRoot` has no `_gpuWriteGen` counter to tell whether an active RW root was actually written since the shadow's last sync.
4. **Same-batch `kNMV2ShadowAccessDirectRead` (line 10077):** A read-only direct access in the same batch cannot mutate the IOSurface, yet forces a full CPU upload.

#### Implementation design

1. **Per-branch eligibility & forced-upload diagnostic counters (first run, under `gta4l-nm-timing=`):**
   - Split rejection counts for `tailShadowReadOnly` (`rDirectWriteId`, `rShadowWrite`, `rDirectOverlap`, `rShadowPresent`, `rSeg/Ubo`) and forced-upload `f` sub-causes (`fRoRoot`, `fRwRoot`, `fHostVerified`, `fHostUnverified`, `fDirectRead`, `fDirectWrite`), plus total uploaded bytes and upload wall µs (`clock_gettime_nsec_np(CLOCK_UPTIME_RAW)` around the `memcpy`/convert loop in `_prepareShadowEntriesForSubmit:`). Emit as a compact `sr` line on `nm_v2_kernel_text()`.
2. **Fix Smoking Gun #1 (read-only eligibility & unrelated direct writes, under `gta4l-nm-shadow-async=1`):**
   - In `_commitBuffer:preferInline:` (lines 25451–25475) and `_executeCommitOnSubmitQueueWithCoalesced:` (lines 28494–28517): **remove the `_committedDirectWriteId == 0ULL` / `!= 0ULL` check** while keeping `_committedShadowWriteRoots.count == 0`.
   - Why this is safe against late shadow root creation between commit and submit: `_acquireShadowReservationsForEntries:` (lines 9500–9524) dynamically matches `tailDirectAccesses` against current `_liveShadowRoots` under `_shadowCond` and attaches `kNMV2ShadowAccessDirectWrite` to `mergedTailShadowSyncs` (which already rejects `tailShadowReadOnly` at line 28500); and if no shadow root overlaps, `_completeWithWaitCode:` (lines 27521–27531) already retires `committedDirectWriteId` on `_rtCompletionExecutor` after the GPU fence completes.
   - Narrow `hasDirectShadowOverlap` (lines 25379 and inline re-check at line 25583) to check only overlapping direct **writes** (not reads), and change line 25457 to reject `(e->_accessFlags & (kNMV2ShadowAccessShadowWrite | kNMV2ShadowAccessDirectWrite)) != 0u` (matching line 28500).
   - **Per-resource reservation splitting:** If telemetry shows mixed CBs (e.g. multiple read-only shadows + one shadow write), partition `mergedTailShadowSyncs` at line 28494 into `roEntries` (immediately deferred via `_deferShadowReadReservationsForEntries:fence:` and retired on `_rtCompletionExecutor`) and `rwEntries` (kept in `needSyncRetire`), unblocking other CBs that only need the read-only shadows.
3. **Fix Smoking Gun #2 (precise `hasDirectAlias` dirty tracking, gated behind `gta4l-nm-shadow-alias=1`):**
   - **Line 10077:** Remove `kNMV2ShadowAccessDirectRead` from `hasDirectAlias` (keep only `kNMV2ShadowAccessDirectWrite`).
   - **Unverified `NMV2HostImportLeaseAnchor`:** Carry multi-region `std::vector<NMV2VmSubrange> _vmSubranges` (already implemented on `NMV2NoCopyImportRoot` at line 2320 with `nm_v2_vm_subranges_overlap_ios_obj` at line 2339) onto `NMV2HostImportLeaseAnchor` so multi-region `bytesNoCopy` buffers resolve exact VM-object identity instead of wildcard-aliasing every shadow root.
   - **Direct `NMV2IoSurfaceRoot` tracking:** Add `std::atomic<uint64_t> _gpuWriteGen{0}` on `NMV2IoSurfaceRoot` (bumped on write submissions matching that root) and track per-plane ranges for bi-planar surfaces. In `_beginDirectCpuCacheScopeForRanges:` (lines 8681–8684), set `outHasDirtyAlias = YES` only if a leased direct root has `_cpuMappedDirectly == true`, or has `(_gpuAccessMask & 2u) != 0u` AND `_gpuWriteGen` advanced since `r`'s last sync (keeping `doPrepareCpuRead` when needed), or if a genuinely overlapping writable host import anchor exists. Retain forced upload whenever a direct writer could mutate memory without bumping the IOSurface seed (`_cpuMappedDirectly` or `bytesNoCopy` with `contents` accessed).
   - Defer shadow ping-pong double buffering until `w` (`_asyncReadFence` reader-wait counter) shows non-zero contention after `a` (async releases) becomes active.
4. **Unlock host test coverage (`objc/NativeAdrenoMetalV2/tests/`):**
   - `g_nm_v2_shadow_async` is currently hardcoded `false` under `NM_V2_HOST_TEST` (line 1674), leaving zero unit tests on the shadow-async and alias-skip paths. Add `#ifdef NM_V2_HOST_TEST` `nm_v2_host_test_set_shadow_async(BOOL)` + `nm_v2_host_test_get_sa_stats(uint64_t out[8])` and add host tests in `nmv2_objc_runtime_test.mm` / `nmv2_round2_perf_host_test.mm` covering: (a) read-only shadow CB + unrelated direct render target taking inline/async path (`_committedDirectWriteId != 0`), (b) active RO direct root and multi-region `bytesNoCopy` buffer not forcing `f` upload, (c) genuine direct GPU write invalidating shadow (`u` increments), and (d) per-resource RO/RW split.

---

## Recommended implementation order and verification matrix

| Step | Scope | Primary files | Boot-arg / gate (off by default) | Host test / verification gate |
|---|---|---|---|---|
| **A** | Benchmark & measurement fixes (latch cadence, input-to-latch, motion/tail split, active-window GPU counters, async copy-back CP stamps) | [Gta4lGpuNative.cpp](../package/Gta4lGpuNative.cpp), [Gta4lGpuPresent.h](../package/Gta4lGpuPresent.h) | Active under touch mode 5 / `gta4l-fb-flip-async=1` | `scripts/test-gta4l-gpu-present.c` (1-copy stamped IB), `scripts/test-gta4l-gpu.py` |
| **B** | Stage-split `p2` + `sr` shadow telemetry + A610 pass-level CP profiler + UBWC census | `NativeAdrenoMetalV2.mm`, `emitter.cpp`, `pm4_a740_cabi.h`, `rust/native-metal-v2-ffi/src/lib.rs` | `gta4l-nm-timing=`, `gta4l-nm-pt2=1`, `gta4l-nm-pass-prof=1` | `test_a610_pass_profile_timestamps` (`run_cpp_tests.py` ASan/UBSan); compare profiled vs unprofiled `gpu-timeline=1` |
| **C** | Fix Shadow Smoking Guns #1 & #2 (`_committedDirectWriteId` decoupling + precise `hasDirectAlias` + Tier 1 async shadow release) | `NativeAdrenoMetalV2.mm` | `gta4l-nm-shadow-async=1`, `gta4l-nm-shadow-alias=1` | New `NM_V2_HOST_TEST` cases; hardware verify `sa` `a>0`, `f` collapse, `pt[3]`/`p2 behindPrev` drop, zero visual corruption |
| **D** | Async display verification hook + copy-back race fixes + `(phys0, bytes)` producer fence table + 22H390 `swap_submit` event-wait extraction | [Gta4lGpuNative.cpp](../package/Gta4lGpuNative.cpp), [display generator](../scripts/build-gta4l-legacy-display-22H390.py), [Adreno740 patch](../patches/components/Adreno740/gta4l-a6xx-gen6.patch) | `gta4l-fb-damage-check=1`, `gta4l-frame-audit=1`, `gta4l-fb-flip-back-wait=1`, `gta4l-fb-event-log=` | Async `checks>0, bad=0`, `0` sustained flips, fail-closed fence check, panel check |
| **E** | Pass-profile-driven A610 GPU optimizations: dirty-rect fb-fetch barriers (fixing `emitter.cpp:11372` & `:8223`), `DONT_CARE` store flush elision, conditional SYSMEM pass merging / clear elision | `emitter.cpp`, `sysmem_3d.cpp`, `ib_writer.cpp`, `batch_builder.rs` | `gta4l-nm-fbf-rect=1` (+ per-feature opt-in flags) | `test_a610_inpass_fb_fetch_barrier_routing`, `test_a610_dont_care_store_flush_elision`; Control Center `cc black == 0`, keyboard, Safari |
| **F** | Per-surface damage history + phased copy-back elimination test (only after Step D passes) | [display generator](../scripts/build-gta4l-legacy-display-22H390.py), [Gta4lGpuNative.cpp](../package/Gta4lGpuNative.cpp) | `gta4l-fb-copyback=0` (A/B) | Async `gta4l-frame-audit=1` (`0` sustained flips) + panel observation across 2- and 3-surface transitions |

## Lower-priority work and exit criteria

- Keep broad GMEM and VSC experiments off the performance path. gpu103 and gpu104 were slower and recorded 44 and 46 VM faults. Resolve the faulting access before any selective retest. The 128 KiB tile store requires 76 tiles for a full-screen pass.
- UBWC reached small private targets in gpu108–109. Run the Step B UBWC byte-volume and rejection census (including `MTLHeap`) before expanding coverage. Scanout and shared surfaces require independent layout and coherency validation.
- Affinity, interrupt-driven storage and idle parking already operated in the diagnostic runs. Investigate them further only with evidence of delayed wakeups, I/O stalls or power regressions. The 465 MHz run exercised temperature logging alone. High-clock thermal step-down remains unverified.
- Compare interleaved repeats of the same scene and gesture with one variable changed. Report new-surface latch intervals in refresh counts, input-to-latch p50/p95, misses during continuous motion, and stalls separately from idle periods. Require an improvement beyond repeat variation, no new VM faults, timeouts or fallbacks, and matching output through surface reuse. Keep the visual workload fixed throughout driver tests.

## Evidence and reproduction

Host review used `git rev-parse --short HEAD`, source searches with `rg -n`, `sha256sum` and read-only parsing of archived `gpuNNN/log.log` files outside the repository. For the table, sum `frames`, `gaps` and `over34` from `touch active loop` lines 1–7 and average their `p50` fields in microseconds. Read the two `cp` fields in `touch gpu loop` as count and mean duration by submitter. Compare the final `metal flip async`, `metal flip`, `metal present` and backboardd `pt` records separately. For damage replay, subtract the aligned rectangles' intersection from their summed area and compare with the logged `back` area on chained cuts.

| Archived log | SHA-256 prefix |
|---|---|
| gpu107 | `d3a97bcd490dd98b` |
| gpu108 | `55cd0628e8fd3f04` |
| gpu111 | `15ec8a0e50f51313` |
| gpu112 | `4c0d82d2aef5fa25` |

This audit and implementation plan is the only output. No source code, boot arguments, builds, commits or device operations were modified.
