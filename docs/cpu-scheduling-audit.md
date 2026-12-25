# Samsung Galaxy Tab A7 10.4 (`gta4l`) CPU Scheduling & SMP Audit

- **Target:** Samsung Galaxy Tab A7 10.4 LTE (`gta4l`, SM-T505N, Qualcomm SM6115 / Snapdragon 662) running iPadOS 17.7.11 (`21H461`) on UniXNU
- **Evidence markers** (matching repository convention):
  - `[S]` Verified in checked-in source, patch, device tree, config, build artifact (`kernel.macho`), or UniXNU documentation
  - `[C]` Conclusion derived directly from `[S]`
  - `[H]` Hardware-observed measurement quoted from `porting.toml` / existing logs
  - `[U]` Unresolved without an additional hardware run or patch experiment

---

## 1. Audited Baseline & Inputs

- `[S]` **Repositories & build artifact:**
  - `UniXNU-gta4l` on branch `cpu/scheduling-audit` at `6e23724` (merge of the `display/audit-fixes` PR #11); the display release arguments are committed in `86dcc35`.
  - `UniXNU` core at `46dfb8c`; `drivers/ArmCpu` (`ArmCpu.cpp`) at `7912f68`.
  - Release kernel `c19ff54d` (`53,198,848` bytes), payload `c75c5b4a`, BOOT `a5afa428`; 52 boot-args tokens/936 bytes.
  - **Revision 2026-12-06:** the `[S]` citations in Findings 1–6 were re-checked against this tree. Corrections: the idle-core picker is `choose_processor()` (`sched_prim.c:5110`), not `choose_idle_processor()`; the eMMC wait runs on the caller thread, not a priority-81 thread; the backlight timer is dead code; `armcpu_ipi_selftest()` has no callers.
- `[S]` **Active hardware / DT topology (`dts/gta4l.dts`, `sm6115.dtsi`):**
  - 4× Kryo 260 Silver (ARMv8.0 Cortex-A53): `cpu0..3`, `reg = <0 0>..<0 3>`, `1804.8 MHz` peak OPP.
  - 4× Kryo 260 Gold (ARMv8.0 Cortex-A73): `cpu4..7`, `reg = <0 0x100>..<0 0x103>`, `2016 MHz` peak OPP.
  - `[H]` At `initCPU` the S5z34 line read `mhz=1305/1305/1305/1305/300/300/299/300`: the A53s were at 1305 MHz and the A73s at the bootloader's 300 MHz. After `gta4l-cpufreq=1`, `mhz2=1804/1804/1804/1804/2015/2015/2015/2015`.
  - Generic timer `timebase-frequency = <19200000>`, `enable-method = "psci"`.
  - Neither `gta4l.dts` nor `sm6115.dtsi` sets `unixnu,cluster-type` on CPU nodes; `scripts/unixnu/devicetree.py:368–421` only emits the ADT `cluster-type` property (`'E'` / `'P'`) when `unixnu,cluster-type` is present.
- `[S]` **Kernel config & boot arguments (`configs/gta4l_defconfig`, `board.toml`):**
  - `CONFIG_XNU_ARMCPU=y`, `CONFIG_XNU_NATIVE_ARCH_TIMER=y`, `CONFIG_XNU_NATIVE_PAN=n` (ARMv8.0 lacks PAN).
  - `board.toml` boot-args: `armcpu-timer-intid=19 sheng-smp=1 cpus=8 armcpu-self-ipi=1 armcpu-spi-ipi=1 armcpu-spi-ipi-base=536 armcpu-clock-probe=1 gta4l-cpufreq=1`, `gta4l-touch-poll=1`, plus release args `gta4l-backlight=1 gta4l-buttons-hid=1 gta4l-panel-power=1`.

---

## 2. Current Port Scheduler & SMP Architecture

- `[S]` **Uniform Clutch scheduler without AMP/Edge:**
  - `pexpert/pexpert/arm64/board_config.h:133–141, 167–169` configures `BCM2837` with `MAX_L2_CLINE 6`, `MAX_CPUS 8`, and `MAX_CPU_CLUSTERS 1`, triggering `#if MAX_CPU_CLUSTERS == 1` -> `#undef __ARM_AMP__`.
  - `osfmk/arm/smp.h:34` defines `#define __AMP__ __ARM_AMP__`.
  - `osfmk/kern/sched.h:195–207` enables `CONFIG_SCHED_CLUTCH 1`, while `CONFIG_SCHED_EDGE` is gated on `#if __AMP__`.
  - Symbol inspection of the release `kernel.macho` (`c19ff54d`) confirms `_sched_clutch_dispatch`, `_ml_parse_cpu_topology`, `_cpu_idle`, `_machine_idle`, and `_cpu_machine_idle_init`, with **zero** `_sched_edge_*` symbols compiled in.
- `[C]` **Effective runtime model:** XNU treats SM6115 as a single homogeneous 8-CPU SMP cluster (`MAX_CPU_CLUSTERS == 1`) running standard `sched_clutch`, with zero architectural distinction between Cortex-A53 (`cpu0..3`) and Cortex-A73 (`cpu4..7`) cores in the scheduler, `recount`, `vm_compressor`, `ArmCpu`, or sysctl perflevel reporting.

---

## 3. Audit Findings

### Finding 1 (High): Inverted big.LITTLE Core Selection & Homogeneous Topology Blind Spots

- `[S]` `osfmk/kern/processor.c:614` initializes `pset->perfcontrol_cpu_preferred_bitmask = 0;`.
- `[S]` `choose_processor()` (`osfmk/kern/sched_prim.c:5110`) checks `preferred_idle_primary_map` first (`:5335–5345`) and otherwise falls back to `cpuid = lsb_first(idle_primary_map);` (`:5372`). There is no `choose_idle_processor()` in this tree.
- `[C]` Because `cpu0..cpu3` are the four lowest-numbered CPUs (`0..3`, Cortex-A53) and `cpu4..cpu7` are `4..7` (Cortex-A73, higher IPC), `lsb_first(idle_primary_map)` prefers A53 for interactive/foreground/single-threaded work whenever fewer than 5 CPUs are simultaneously busy. Only bursty concurrency (`>= 5` runnable threads) or core-to-core overflow spills onto A73.
- `[H]` The H7 panic line read `s5z34: c=67610/39382/27585/20189/17495/13730/13468` (per-core timer interrupts, cpu1..7; cpu0 is not printed). The monotonic fall with CPU index is consistent with the low-index bias. Timer interrupts are a proxy for residency, not a scheduler trace, so this supports the finding without proving the dispatch order.
- `[H]` Rung 3 (2026-12-06): setting the preferred mask to `0xF0` before launchd reversed the distribution. The same line read `c=15701/13185/11425/49627/51315/44638/53299`; the A73s take the majority, and `ready=111` versus 130 on the v3 baseline. Image BOOT `8446635b`, kernel `f5b6aca4`, payload `436d9f0c`. The slider worked (`req=1`); this boot did not exercise lock/wake (`slp=0/0/0/0`, `pp=0/1/0/1/0/0`).
- `[H]` Owner report (2026-12-07) on the release image `2387f50d`: the UI feels the same and the temperature is the same as usual. The mask is applied and has no power or stability regression, but it does not change perceived UI speed. The `ready=111` improvement is not enough to call a user-visible win; the GPU-less CPU renderer/copy, not core selection, is the remaining UI bottleneck.
- `[S]` Related homogeneous-build side effects verified in source:
  1. **SPI IRQ affinity:** `ArmCpu.cpp:1126` (`armcpu_spi_attach()`) routes external SPIs to `gBootAffinity` (`cpu0`, Cortex-A53).
  2. **Userspace/UI topology reporting:** `bsd/kern/kern_mib.c:938` declares `hw.nperflevels`; the non-AMP build reports one performance level.
  3. **Memory compressor placement:** `osfmk/vm/vm_pageout.c:4585–4591` wraps `thread_bind_cluster_type(self, 'E', true)` in `#if __AMP__`, so `vm_compressor` threads are unbound and freely steal A73 capacity.
  4. **Accounting:** `osfmk/kern/recount.c:1308, 1329` collapses `RCT_TOPO_CPU_KIND` to a single track.

---

### Finding 2 (High): Six Mandatory XNU 23.6 AMP/Edge Prerequisites (Do Not Simply Flip `__ARM_AMP__`)

Enabling `MAX_CPU_CLUSTERS = 2` (`__ARM_AMP__` / `CONFIG_SCHED_EDGE`) without fixing all six prerequisites below will cause broken cluster accounting, E-core lock-in for UI/RT threads, or deterministic kernel hangs.

- **2A — `ArmCpu::start()` misregisters cluster type (`[S]` `ArmCpu.cpp:588, 640`):**
  - Both the boot-CPU and secondary-CPU registration paths assign `info.cluster_type = ml_get_boot_cluster_type();` for every CPU object.
  - Because `cpu0` is Cortex-A53 (`E`), `cpu4..cpu7` would be registered as `CLUSTER_TYPE_E` even if the ADT declares `cluster-type = 'P'`.
  - **Required fix:** Populate `info.cluster_type` from `ml_get_topology_info()->cpus[logicalId].cluster_type`.

- **2B — Missing `ml_cpu_init_completed()` leaves Edge edges unbuilt (`[S]` `AppleARMSMP.cpp:236`, `machine_routines.c:711–714`, `sched_clutch.c:4849`):**
  - `ArmCpu` never calls `ml_cpu_init_completed()` after secondary CPU bring-up, whereas `AppleARMSMP.cpp:236` invokes it once SMP registration completes.
  - Without `ml_cpu_init_completed()`, `sched_edge_cpu_init_completed()` (`sched_clutch.c:4849`) never runs, leaving `foreign_psets`, `native_psets`, and `sched_edges` uninitialized (`0`).

- **2C — Default Clutch bucket preferred cluster pins everything to cluster `0` (`E`) (`[S]` `sched_clutch.c:1138, 4471–4474, 4539–4555`):**
  - `scbg_preferred_cluster` initializes to `pset0.pset_cluster_id`, which on `gta4l` (`cpu0..3` = A53) is the **E-cluster** (`0`).
  - Without an explicit QoS/bucket preference policy (`FIXPRI` / `FG` / `IN` -> P-cluster; `UT` / `BG` -> E-cluster, plus `RT` steering to P), both normal UI threads and real-time threads stay pinned to E-cores (`cpu0..3`).

- **2D — Default `E -> P` Edge disables migration and stealing (`[S]` `sched_clutch.c:4873–4877`, `docs/platforms/sheng-ks114514.md:228`):**
  - XNU 23.6 defaults the `E -> P` Edge to `{sce_migration_weight = 0, sce_migration_allowed = 0, sce_steal_allowed = 0}`.
  - With default edges, background/utility threads queued on `E` can neither migrate nor be stolen by idle P-cores when `E` saturates.
  - **Required fix:** Open `E -> P` (for example `sce_migration_weight = 16..32`, `sce_migration_allowed = 1`, `sce_steal_allowed = 1`) while retaining `P -> E` spillover (`weight = 64, migrate = 1, steal = 1`).

- **2E — `cpus < 8` or `sheng-smp=0` with `CLUSTER_TYPE_P` in ADT hangs `sysctl hw.perflevel0.*` (`[S]` `osfmk/arm/cpuid.c:298–303, 429–448`, `osfmk/arm64/cpu.c:713`):**
  - If `topology_info` advertises `CLUSTER_TYPE_P` from ADT while no P-core actually comes online and executes `do_cacheid()` (such as booting with `sheng-smp=0` or `cpus=4`), `cache_info_type(CLUSTER_TYPE_P)` blocks forever in `THREAD_UNINT` waiting for P-cluster cache identification (`sysctl hw.perflevel0.*`).
  - Safe under `sheng-smp=1 cpus=8`, or if P-cores are stripped from DT/topology when `sheng-smp=0` / `cpus <= 4`.

- **2F — Keep `HAS_CLUSTER` OFF (`[S]` `osfmk/arm64/machine_routines.c:1094–1173`, `osfmk/arm64/start.s:148–152, 806`):**
  - Under `!HAS_CLUSTER`, `machine_routines.c` already computes `phys_cluster_id = (cpu->cluster_type == CLUSTER_TYPE_P)` and resolves `cluster_id` via `ml_get_cluster_number()`.
  - `start.s:148–152` already masks `MPIDR_EL1` with `and x0, x15, #0xFFFF` under `#if HAS_CLUSTER || defined(BCM2837)`. Do not turn on `HAS_CLUSTER` (which pulls in Apple SoC cluster MSR/CPM register paths that fault on Kryo/SM6115).

- `[C]` **Immediate interim option (before full `__ARM_AMP__`):** Even on the current homogeneous kernel, ordering P-cores ahead of E-cores in `perfcontrol_cpu_preferred_bitmask` / `preferred_idle_primary_map` (or routing `perfcontrol_cpu_preferred_bitmask` to `0xF0` for `cpu4..7`) immediately removes the Finding 1 A53-first bias with minimal risk, while full `CONFIG_SCHED_EDGE` remains the proper long-term architecture once 2A–2E + DTS `unixnu,cluster-type` are landed together.

---

### Finding 3 (High): Boot-Time Low-Clock Starvation (`1305/300 MHz` Until IOKit Autoconf)

- `[S]` `patches/xnu/gta4l-s5z35-cpufreq.patch` now calls `gta4l_cpufreq_init()` after `bsd_autoconf()` in `bsd/kern/bsd_init.c`, before the root-mount loop. The eMMC delay guard in `Gta4lEmmcPlatform.c` detects a non-changing counter instead of a fixed iteration budget.
- `[H]` `porting.toml:50` records that the bootloader leaves the Cortex-A73 cluster (`cpu4..7`) at `300 MHz`, whereas `gta4l-cpufreq=1` raises clusters to `1804.8 MHz` / `2016 MHz` and reduces time-to-first-frame from `453 s` to `348 s`.
- `[C]` Kernel bootstrap, SMP secondary bring-up, the IOKit probe, eMMC initialization and the VerifiedRoot SHA-256 verification still run before the write; the root mount and launchd run after it. At `initCPU` the A53s are at 1305 MHz and the A73s at 300 MHz `[H]`; the A53s carry most early work (Finding 1). The old "`6.72x`" figure assumed all early work ran on A73 and is withdrawn.
- `[H]` Rung 1 attempt (2026-12-06): the first early placements (`133c2376`, `581cb0b7`) hit a false "generic counter stalled" panic. The guard counted loop iterations, so the faster post-write cores exhausted the fixed budget before the 10 ms counter interval. After the guard fix, the pre-autoconf image `8d26014f` booted but left the A73 EPSS domain disabled (`cf=7/2995,-3/0`), kept the A73s at 300 MHz and raised `ready=` to 250.
- `[H]` Final placement (`c8974b2`, image `4693fd07`): after `bsd_autoconf()`, both domains are enabled (`cf=7/2995,8/2995`), `mhz2=1804/1804/1804/1804/2015/2015/2015/2015` and `ready=107` versus the 111-130 baseline. `cp=` stayed 87 ms in Zoomed mode. The A73 300 MHz window is closed for the root mount and launchd; the earlier phases still start low because their drivers are not up yet.

---

### Finding 4 (High): Board Driver Polling, Busy-Spins, & Kernel Thread/Object Leaks

- **4a — `Gta4lEmmcPlatform` busy-spin waits on the calling thread (`[S]` `package/Gta4lEmmcPlatform.c:174–200`, `Gta4lEmmc.h:306`, `Gta4lEmmc.c`):**
  - `gta4l_emmc_platform_delay_us()` polls `cntvct_el0` and executes `yield` in `GTA4L_EMMC_POLL_STEP_US` (`10u`) steps. The SDHCI poll loops call it from the thread that issued the block request (`Gta4lEmmc.c:646` and the other poll sites); no dedicated priority-81 thread is created in this driver.
  - `yield` does not sleep, so the issuing thread stays runnable across each transfer window. Each 10 µs step is a real spin; a multi-millisecond write can spin for hundreds of steps.
  - `[C]` The earlier "`~96–333 s` cumulative across `~300,000` calls" figure was an estimate, not a measurement, and is withdrawn until a timing run exists.
  - **Recommended fix:** Add an interrupt-driven SDHCI completion wait (`msleep` / `IOLockSleep` woken from the SDHCI IRQ handler) or back off with `IOSleep` for multi-millisecond transfers, instead of a pure counter spin.
  - `[C]` This is not a local change: the CMD3/CMD7 timeline and the 2,134-line core host suite pin the 10 us poll step and iteration counts. A back-off must update those timing tests and re-qualify storage on hardware; it belongs in a separate storage branch, not the current CPU branch.

- **4b — `175 Hz` continuous idle polling (`[S]` `package/Gta4lHimaxTouch.c:98, 986–1005`, `package/Gta4lHandoffAudit.c:204–266`, `package/Gta4lHandoffAudit.h:100`):**
  - `Gta4lHimaxTouch.c` polls touch at `GTA4L_TOUCH_POLL_MS = 8u` (`125 Hz`) when `gta4l-touch-poll=1` is active, and performs a full idle SPI packet read every `~96 ms` (`10.4 Hz`).
  - `Gta4lHandoffAudit.c:204–266` polls buttons at `GTA4L_BUTTONS_POLL_MS = 20u` (`50 Hz`) when `gta4l-buttons-hid=1` is set. The 10u/100 Hz value was the pre-Rung-2 baseline.
  - Combined steady-state idle wakeup rate on CPU/timer subsystem is **`175 Hz`** after Rung 2 (125 + 50; the idle SPI read is inside the 125 Hz loop, not an extra rate); the pre-Rung-2 baseline was 225 Hz.
  - `[H]` Rung 2 button image `4475a193` (kernel `5157c4e9`, payload `01d8fc16`) booted: `up=508 ready=126`, `c=26391/14239/11560/46253/42257/43915/44368`, and the panel did two lock/wake cycles (`pp=2/3/1/1/4/1`). The slider (`req=5`), touch and chords worked; TSENS read 34.5/34.2/34.8 C. No regression, but no UI-speed change is claimed.
  - `[S]` Rung 1 releases the button poll thread with `thread_deallocate` after `kernel_thread_start`; the pre-fix `thread_t` leak is closed.

- **4c — Dead backlight timer (resolved):**
  - The work-loop `timerFired` never ran: the H5 deadline report read `req=59 set=0`, and the fix was to call the DCS setter directly from `setProperties`. Rung 1 deleted the unused timer/work loop and released the one-shot stage `OSNumber`; the service now only keeps the direct path.

---

### Finding 5 (Medium): `ArmCpu.cpp` SMP Contention, Unsynchronized GIC RMWs, & Broken Self-Test Helper

- **5a — Runtime `OSDynamicCast` on every IPI (`[S]` `ArmCpu.cpp:872`):**
  - `ArmCpu::signalCPU(IOCPU *target)` performs `OSDynamicCast(ArmCpu, target)` on the hot scheduler/TLB-shootdown path instead of keeping a typed/cached peer table (`gArmCpus[logicalId]`).

- **5b — 8-core false sharing and hot-path global atomics (`[S]` `ArmCpu.cpp:25–34, 51, 808–861, 877`):**
  - `armcpu_core_timer[8]` and `armcpu_core_sgi[8]` are 8 × `uint32_t` (`32` bytes each), so all 8 cores' per-CPU counters sit in half a 64-byte cache line and ping-pong across clusters on every timer tick and IPI.
  - `armcpu_irq_phase` / `armcpu_irq_id` are shared globals written racily across cores, and `armcpu_timer_interrupts`, `armcpu_ipi_interrupts`, and `armcpu_ipi_sent` perform global atomic RMWs across all 8 cores on every interrupt/IPI.

- **5c — Unsynchronized GICD RMWs outside `gSpiIpiLock` (`[S]` `ArmCpu.cpp:503, 1116, 1120`):**
  - While `spiIpiConfigure()` synchronizes `GICD` mutations with `gSpiIpiLock`, `enableGic()` (`:503`) and `armcpu_spi_attach()` (`:1116, 1120`) perform RMWs on `GICD_CTLR`, `GICD_IGROUPR`, and `GICD_ICFGR` without holding `gSpiIpiLock`.

- **5d — Broken cluster-aware MPIDR decode in dead code (`[S]` `ArmCpu.cpp:1019–1029`):**
  - `armcpu_ipi_selftest()` computes the SPI-IPI target as `(aff >> 8) & 7`. On SM6115, `MPIDR_EL1` uses `Aff0` (`0..3`) for core-in-cluster and `Aff1` (`0`/`1`) for cluster ID, so `(aff >> 8) & 7` maps `cpu0..3` -> `0` and `cpu4..7` -> `1`.
  - `armcpu_ipi_selftest()` has no callers in this tree, so the decode cannot currently run. Delete it or fix it before adding a caller.
  - `ArmCpu::signalCPU()` (`:893`) uses `peer->logicalId & 7` and is **not** affected by this bug.

- **5e — Deferred IPI fallback (`[S]` `IOCPU.cpp:469–474`, `sched_clutch.c:4911–4927`):**
  - `IOCPU::signalCPUDeferred()` calls `signalCPU()`. `sched_edge_ipi_policy()` uses deferred IPIs only when `CONFIG_SCHED_DEFERRED_AST` is defined and otherwise takes the normal IPI path. **No bug here.**

---

### Finding 6 (Medium): Thermal Governance, DCVS, and the `sleep-disabled` Guard

- `[S]` **Static max-OPP clocks:** `gta4l-cpufreq=1` locks both clusters at their top OPPs (`1804.8 MHz` / `2016 MHz`), with no load-based frequency scaling (unlike the `sheng` reference port using `cpufreq=4` + `zzye-sheng-cpu-idle.patch`). The A53s start at 1305 MHz and the A73s at 300 MHz `[H]`.
- `[S]` **Passive-only thermal reads (`patches/xnu/gta4l-s5z36-timing.patch:42–61`, `porting.toml`):** `gta4l_tsens_decic()` reads 3 TSENS sensors (`~35 °C` idle/bring-up baseline `[H]`; the H7 panic read `t=351/348/358`), but only emits diagnostics on panic/summary rather than feeding thermal throttling or OPP step-down under sustained load.
- `[S]` **`sleep-disabled` guard (resolved):** Rung 1 adds `[adt.defaults.u32] sleep-disabled = 1`; the release ADT contains it. `ArmCpu::initCPU(false)` on wake/re-init still panics (`ArmCpu.cpp:751, 774`), so suspend/resume remains unimplemented.

---

### Finding 7 (Verified Non-Issues)

- `[S]` **Idle `WFI` entry:** `cpu_idle()` (`osfmk/arm64/cpu.c:602–606, 1177`) checks `idle_enable = TRUE` / `wfi = 1` and executes `dsb sy; wfi` when cores have no runnable work. (Core utilization power is therefore dominated by Finding 4's `225 Hz` board polling rather than busy idle loops.)
- `[S]` **`19.2 MHz` timebase & Clutch quantums:** `osfmk/arm/rtclock.c:106–142` (`timebase_callback`) divides/reduces `19,200,000 Hz` cleanly (`rtclock_sec_divisor`), preserving accurate iPadOS Clutch quantums (`10 / 10 / 8 / 6 / 4 / 2 ms` across tiers).
- `[S]` **`start.s` MPIDR affinity mask:** `osfmk/arm64/start.s:148–152` already masks `and x0, x15, #0xFFFF` under `defined(BCM2837)`, cleanly covering SM6115's two-cluster `Aff1:Aff0` space (`0x000..0x103`).
- `[S]` **SPI-IPI re-arm & clock probe safety:** `spiIpiConfigure()` edge-triggered SPI re-arming, clamping `armcpu_spi_ipi_base` before `drainPending()`, and one-shot `measureCoreClockAfterWrite()` after clock step changes do not introduce scheduling hazards.

---

## 4. Prioritized Remediation Roadmap

1. **Rung 1 — Immediate Zero-Risk Kernel Hygiene (No topology ABI change):**
   - Stop `Gta4lHandoffAudit.c:261–266` `thread_t` leak (`thread_deallocate(thread)`); delete the dead `Gta4lBacklight` timer and release its one `OSNumber` at `:166`.
   - Add `[adt.defaults] sleep-disabled = 1` in board DT/config.
   - Move `gta4l_cpufreq_init()` after IOKit autoconf and before the root mount so both clusters run at their top OPPs for APFS and launchd (done: `c8974b2`, `ready=107`, A53 1804/A73 2015). The earlier phases still start low because their drivers are not up yet.
   - Fix `ArmCpu.cpp` non-functional contention/races: replace `OSDynamicCast(ArmCpu, target)` with indexed peer lookup, pad/align per-CPU timer/SGI counters to 64-byte cache lines, move GICD RMWs under `gSpiIpiLock`, and either delete the dead `armcpu_ipi_selftest()` or fix its MPIDR extraction before adding a caller.

2. **Rung 2 — Eliminate Background `225 Hz` Polling and the SDHCI Spin Wait (Finding 4):**
   - Convert the `Gta4lEmmcPlatform` SDHCI waits from caller-thread `cntvct_el0` + `yield` loops to interrupt-driven sleeps for multi-ms transfers (`0.55–129 ms` writes and `~300,000` boot reads).
   - Gate/replace `125 Hz` (`8 ms`) Himax touch polling and `100 Hz` (`10 ms`) button polling with GPIO/IRQ wakeups (or lengthen idle/suspend backoff intervals when display/input is quiescent).

3. **Rung 3 — Big-Core Preference on Homogeneous Clutch (mechanism verified, perceived gain neutral):**
   - `gta4l-pcore-preference.patch` makes the non-Edge `sched_perfcontrol_edge_cpu_rotation_bitmasks_set()` stub write the pset masks and calls it with `0xF0` before launchd. Image `8446635b` (`0176c57`) moved the timer-interrupt majority to cpu4..7 (`c=15701/13185/11425/49627/51315/44638/53299`) and `ready=` from 130 to 111. The owner reports the UI feel and temperature unchanged on the release image. Keep the patch only as a no-regression boot-time improvement; do not pursue further CPU scheduling for UI speed.
   - `choose_processor()` (`sched_prim.c:5110`) then picks an A73 for `1..4`-thread interactive bursts instead of `lsb_first` (`cpu0`, A53). Compare against the H7 baseline with `ready=`, the `c=` spread and UI responsiveness before changing cluster compilation flags.

4. **Rung 4 — Full XNU `CONFIG_SCHED_EDGE` (`__ARM_AMP__`) Bring-Up (Finding 2A–2F):**
   - Land **all six items atomically** in a dedicated branch/PR:
     1. Add `unixnu,cluster-type = "E"` on `cpu0..3` and `"P"` on `cpu4..7` in `gta4l.dts` / `sm6115.dtsi`.
     2. Flip `MAX_CPU_CLUSTERS` from `1` to `2` in `board_config.h` (enabling `__ARM_AMP__` / `CONFIG_SCHED_EDGE`) while keeping `HAS_CLUSTER` OFF.
     3. Fix `ArmCpu.cpp:588` and `:640` to read `ml_get_topology_info()->cpus[logicalId].cluster_type`.
     4. Call `ml_cpu_init_completed()` from `ArmCpu` after SMP secondary online completion.
     5. Set Clutch QoS default cluster preferences (`FIXPRI`/`FG`/`IN` -> P, `UT`/`BG` -> E; RT -> P) and open `E -> P` Edge migration/steal (`weight = 16..32, migrate = 1, steal = 1`).
     6. Ensure DT/boot guard prevents advertising `CLUSTER_TYPE_P` when booted with `sheng-smp=0` or `cpus < 5` (avoiding `cpuid.c` `THREAD_UNINT` hang on `sysctl hw.perflevel0.*`).
   - Optionally steer external SPI IRQ affinity (`ArmCpu.cpp:1126`) intentionally once P/E split is active.
   - `[S]` **22H390 implementation (2026-12-24, host only):** `patches/xnu-11417/gta4l-amp-topology.patch` and `gta4l-edge-policy.patch`, with the tags in `dts/gta4l-amp.dts` (the 22H390 `device_tree` override). They differ from items 1-6 in three places. Items 3 and 4 are done in XNU, not ArmCpu: `ml_processor_register()` takes the cluster type and ID from the ADT topology, and a kernel thread calls `ml_cpu_init_completed()` once all eight CPUs are booted and up. In xnu-11417 `CONFIG_SCHED_EDGE` follows `__AMP__`, and edges are per cluster pair, so the bucket rules (FIXPRI/FG/IN stay on P, an idle P core steals E work) are in `sched_edge_migration_check()` and `sched_edge_steal_possible()`. Item 6 becomes `gta4l-amp=0`, which `sheng-smp=0` implies: one E cluster. The 17.7.11 tree stays untagged, because its one-cluster kernel asserts on a CPU tagged P. Boot arguments: [boot-arguments.md](boot-arguments.md#cpu-clusters-and-the-edge-scheduler-18712).

5. **Rung 5 — Thermal Mitigation & DCVS (Finding 6):**
   - Wire periodic `gta4l_tsens_decic()` monitoring into OPP throttling (above thermal thresholds) and evaluate load-driven DCVS / `cpufreq` stepping once idle wakeups (`225 Hz`) are resolved so power savings are measurable (`[U]`).
