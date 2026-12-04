# ios-on-switch-lmao storage reference (Nintendo Switch OLED)

Status: host-only read of the pinned sources `[S]`. No code was imported,
built or run, and nothing here was measured on this board `[S]`. This is a
design reference for the gta4l storage paths; it does not change the current
step order (boot `72a5cfb2`, read `hs`/`clk`, latch audit, then DDR52) `[S]`.

Markers: `[S]` read in the pinned source, `[C]` conclusion from that source,
`[U]` unverified or not applicable to this board.

## 1. Source identity

| Item | Value |
| --- | --- |
| Repository | `https://github.com/brunostjohn/ios-on-switch-lmao` |
| Maintainer | Bruno St John (`brunostjohn`) |
| Pinned commit | `fdf962b83277981e396fad572423a623714017f6` (2026-12-01) |
| Repository license | GPL-2.0-only, stated in `NOTICE` `[S]` |
| Driver license | `SPDX-License-Identifier: BSD-2-Clause-Patent` in the `drivers/NativeSwitchBlock` sources `[S]` |
| Files inspected | `README.md`, `drivers/NativeSwitchBlock/README.md`, `NativeSwitchBlock.cpp`, `SwitchAdma.h`, `SwitchSdBus.h`, `SwitchSdPipeline.h`, `SwitchSdWriteFence.h`, `SwitchSdCard.h`, `SwitchSdTrim.h`, `SwitchCryptex.h`, `boot/storage/sd_reference.c`, repository tree |

The repository license and the per-file SPDX headers disagree, as with
`Dracen-W/NativeEmmc`. That is recorded as a reuse blocker, not a claim about
the maintainer's intent `[S]`. Any later code reuse needs the question
resolved and a separate integration decision `[U]`.

The tree has 25,087 paths and no eMMC driver `[S]`. The iPadOS volume lives on
the microSD card; the Switch OLED's eMMC is not the storage path in this port
`[S]`.

## 2. Scope and applicability

- Their target is the Tegra X1 SDMMC1 host driving an SD card: SDHCI v4, 64-bit
  ADMA2, a 48 MHz 3.3 V baseline raised to UHS-I 1.8 V, SD 6.00 DDR200 at
  199.68 MHz, and a 128-tap manual tuning sweep `[S]`.
- The gta4l eMMC is a Qualcomm `qcom,sdhci-msm-v5` host with a separate CQHCI
  range and an 8-bit bus, clocked from GCC and switched through EXT_CSD `CMD6`
  `[S]`. Their clock tree, DLL/tuning, SD function groups, `CMD49` flush and
  SD 6.00 power-off notification have no gta4l counterpart `[C]`.
- Their README rules out SD command queueing because the Tegra host has no
  CQHCI. That reasoning does not transfer: the tablet device tree declares a
  CQHCI at `0x04745000` `[S]`, so queueing is still an option here later `[U]`.
- What does transfer is host-agnostic: ADMA2 scatter-gather policy, cache-line
  hazards, request merging, completion pipelining and flush barriers `[C]`.

## 3. Reusable design patterns

These are design references, not imported code `[S]`.

- **ADMA2 direct-or-bounce with a refusal reason.** A segment goes straight to
  the card only when it starts and ends on a 64-byte cache line, the pages are
  managed cacheable RAM, it is below the engine's address limit, and the table
  has room. Everything else takes a 1 MiB bounce buffer, and each refusal is
  counted in an enum (`kAdmaAlign`, `kAdmaMemory`, `kAdmaHigh`, `kAdmaFull`,
  `kAdmaMissing`) `[S]`. This is the shape for the planned ADMA `CMD25` slot
  writes: the alignment rule is exactly why our own DMA cache trim had to end
  on a cache-line boundary, and a refusal counter would make a regression
  visible in the stats rows `[C]`.
- **Refused segments do not fall back to PIO.** A read whose segments cannot
  go direct is staged through the bounce buffer inside ADMA2; only chain-level
  cases fall back to whole-chain SDMA `[S]`. For the store path this argues for
  one bounce path for unaligned `CMD25` payloads instead of mixing PIO back in
  `[C]`.
- **Window cache for small reads.** `SwitchCryptex` caches 32 KiB windows in
  8 MiB for reads up to 16 KiB and sends larger misses straight to the card
  `[S]`. Our root reads average 15.0 KiB per call, so this design sits right at
  that split; it is the alternative to revive the parked 64 KiB read work
  (§0g of the performance plan), which needs three bug fixes and 25 fixture
  repairs `[C]`.
- **Flush barriers.** `SwitchSdWriteFence` counts submitted and completed
  writes and gives each `synchronize` a target; a failure marks every barrier
  whose target is still outstanding, and a failure that no waiter covers is
  kept in `unreportedFailure` `[S]`. This is a compact checklist for the parked
  write-back decision: any eMMC volatile-cache enable needs the same
  "which earlier writes does this flush cover, and who is told when it fails"
  accounting `[C]`.
- **Two-slot prepared pipeline.** One command is active while a second ADMA
  slot is prepared; the primary interrupt filter rotates the completed slot and
  issues the prepared command from the ISR, and only a clean direct completion
  takes that fast path `[S]`. Our P4 already picks up CMD23+CMD25 and releases
  the gate per block, so this is a long-term step, not the next one `[C]`.
- **Tiered dispatch with anti-starvation.** Requests leave the queue in tier
  order, reads before writes within a tier, a request that may not pass an
  older write lends it its rank, and a request passed over for 100 ms goes
  first once `[S]`. Their rationale for ranking page-ins above background
  writes is the same problem our RamBlock lock windows address with a different
  mechanism `[C]`.

## 4. Safety observations

- A write command must not start while the card is still programming; the
  driver refuses a data command when `DAT0` is low or the previous command
  held the card busy `[S]`. This matches the `wait_tran`/CMD13 discipline already
  required by the write-phase wedge audit `[C]`.
- Descriptor length semantics are host-specific: Tegra treats a zero length as
  zero, not 64 KiB, so the driver caps descriptors below 64 KiB `[S]`. Our
  controller must be checked against the SDHCI spec before the write path
  relies on any length convention `[U]`.
- The `End` attribute belongs on the last transfer descriptor, not a separate
  NOP descriptor `[S]`.
- Cache maintenance is only valid on whole lines the client owns; that is why
  their direct path refuses unaligned segments `[S]`. Our DMA trim made the
  same assumption and should keep it when writes move to ADMA `[C]`.

## 5. What must not be copied

- Any code, until the GPL/BSD header mismatch is resolved `[S]`.
- The PLL and clock values, the SD tuning sweep, SD function-group arguments,
  `CMD49` and the SD 6.00 power-off sequence; none exist on this eMMC host `[C]`.
- Their timings. They are SD cards on Tegra and say nothing about the
  Samsung DX68MB eMMC 5.1 in this tablet `[U]`.

## 6. Reuse decision

Reference only; no integration. Concrete uses when the matching step comes up:

1. ADMA `CMD25` slot writes: copy the refusal-reason accounting and the
   cache-line/address-limit gate, not the code.
2. Read path: compare a small-read window cache against the parked 64 KiB read
   branch before repairing that branch.
3. Write-back: use the barrier accounting as the review checklist for any
   eMMC cache or flush change.

## 7. Credit

The port and its storage driver are Bruno St John's work
(`brunostjohn/ios-on-switch-lmao`, GPL-2.0-only repository, BSD-2-Clause-Patent
driver sources). This document records only what may be reusable for gta4l and
what must not be copied, at the pinned commit above.
