# eMMC storage

The port reads iPadOS from the tablet's eMMC with a native SDHCI v5 driver.
The default block device is read-only and Data lives in a RAM seed. Persistent
A write mode clears the eMMC's reliable-write setting (`EXT_CSD` WR_REL_SET) before
the first commit. The boot chain leaves it enabled for every partition with a
one-sector reliable unit, which turns each 4 KiB page slot into eight
read-modify-writes; `gta4l-store-wrrel=1` keeps it on. The overlay's dual records
and CRCs already cover a torn slot, which is the failure reliable write would
protect against.

Data is opt-in: `gta4l-data-persist=3` resumes a private overlay store inside
userdata, and only the store backend may write. The port never issues CMD25,
never discards and never switches partitions. The store is hardware-qualified
for durability at both 1 GiB and 6 GiB; **its performance is not qualified**
and is currently far below the volatile RAM seed (see
[performance](#performance-and-limits)).

## Stack

| Layer | Files | Role |
| --- | --- | --- |
| Portable core | `package/Gta4lEmmc.c/.h` | Controller reset, GCC SDCC1 clocks, power handshake with the retained rails, identification (CMD0/1/2/3/9/7), EXT_CSD, bus-width switch with a verified fallback, CMD17/CMD18 reads by PIO or 32-bit ADMA2 |
| Platform | `package/Gta4lEmmcPlatform.c/.h` | MMIO mapping, barriers and the 19.2 MHz counter delay for XNU |
| Block policy | `package/Gta4lEmmcBlockCore.c/.h`, `package/Gta4lEmmcBlock.c/.h` | Boot-argument selection, geometry checks, request validation, SHNGROOT manifest parser, counters and the diagnostic line |
| IOKit adapter | `package/Gta4lEmmcBlock.cpp` | Read-only `IOBlockStorageDevice` for the userdata windows, verified reads and the root hand-off |
| Diagnostics | `package/Gta4lEmmcProbe.c`, `package/Gta4lSdhci{Snapshot,HandoffAudit,HostInit}.c` | Staged probe and SDHCI register captures used during bring-up |

`scripts/build-gta4l-emmc-probe.py` and `scripts/build-gta4l-emmc-block.py`
build the archives. The adapter's 190-slot vtable is bound to the original
`IOBlockStorageDevice` ABI from a QEMU storage-ABI audit of the kernel
(`scripts/audit-gta4l-storage-interface.py`; see
[building.md](building.md#4-kernel)).

The core sends data to the card only through the opt-in store's
single-sector CMD24/PIO writes, and the JEDEC CMD19 bus-test pattern during a
width switch. The CMD19 pattern goes to the card's test buffer, not to the
media; nothing else is sent.

## Root path

1. `gta4l-emmc-block=3` starts the driver on SDHC1 and finds the userdata
   partition by the exact LBA range in `board.toml`.
2. `gta4l-emmc-windows=1` reads the 4 KiB SHNGROOT manifest and publishes the
   `OS` and `SystemOS` windows as read-only block devices; APFS mounts them.
3. `gta4l-emmc-verify=1` loads the `OS.vroot` and `SystemOS.vroot` tables
   from userdata. Their header and signature are embedded in the kernel
   (`out/gta4l/s5-policies/Gta4lEmmcBlockPolicies.h`, VerifiedRoot kit).
   Every 4 KiB block is hashed and compared before it is returned.
4. `gta4l-emmc-dma=1` moves bulk reads to ADMA2 after a fixed comparison
   against PIO.
5. `gta4l-emmc-root=1` hands the verified OS volume to the owner-root kernel
   patches as the root device. A root read failure while the mount is being
   established panics with the storage summary.

## Performance and limits

- The verified window read moves about 5.6 GB in 207 s (≈27 MB/s) through
  about 425,000 requests. The cost is per request: at most nine 4 KiB spans
  per call, about 0.49 ms each. Hashing takes about 11 s and copying 4 s.
- A four-slot run cache (`gta4l-emmc-runcache=1`) served sequential requests
  from RAM but measured slower on hardware (first frame 349 → 372 s); it is
  off by default.
- **Persistence was unusably slow; the first fixes are in.** The first 6 GiB
  resume boot (`7b02ca8d`, 2026-12-01) reached SpringBoard, but the UI updated
  about once every few seconds; the same regression appeared with the first
  1 GiB write-enabled boot. One boot committed 78,044 writes to 41,055
  distinct pages. Each update wrote the page slot, re-read and rewrote a whole
  4 KiB record block, and every 512-byte sector was a separate CMD24/PIO
  transfer followed by a fixed 1 ms CMD13 poll. The RamBlock lock was held
  across the whole request and the shared controller gate across each store
  call, so root reads queued behind Data writes.
  - Phase 1 (`518e8bc6`): `wait_tran` backoff under an elapsed-time budget,
    clock-gated 40 µs settle, CMD/DAT recovery, per-block gate release,
    retired scratch writer, no record re-read. Boot 7 min 35 s; UI still slow,
    then faster after about 8 min.
  - L5 (`9c8d28cb`): record commits write only the 512-byte sector holding the
    changed record. An overwrite costs 9 CMD24 instead of 16, a new page 10
    instead of 24. At `t=900`: 5.08 ms of write-call time per commit (about
    8.7 ms before), 0.551 ms per CMD24, longest RamBlock hold 8.5 s instead of
    20.2 s.
  - A Display Zoom setting later blocked scanout entirely (see
    [Display Zoom](#display-zoom-not-l5-blocked-the-ui)); after it was removed,
    the same L5 image reached the lock screen in 5 min 50 s, against 5 min 30 s
    with volatile Data.
  - L3 (`c44bc65` in RamBlock, board image `c384d64d`): the record area is read
    in 8-block runs at open and adjacent slots merge, and `storeRead` uses
    CMD18 in 32 KiB batches. At `t=90`: `sr=1,669` calls for `sb=12,421`
    blocks instead of one call per block.
  - P3 (`5981335` in RamBlock, board image `ecd3c80c`): one Data page is
    committed per lock hold. The longest hold fell from 10.22 s to 442 ms;
    the owner saw a smoother UI but intermittent hangs, and the higher
    cumulative lock wait does not show reads usually waited less.
  - Still to come: `CMD23 + CMD25` for page slots, larger requests, then
    DDR52. The remaining L5 durability gates (host crash model at every
    sector boundary and the two hardware store-cut images) and the next steps
    are recorded in the porting record.
- No HS200 tuning is implemented. eMMC HS200 tuning uses CMD21 (a read), not
  the CMD19 bus test; the missing pieces are the DLL/CDR setup and the tuning
  loop. CMD19 has no CRC status token by design and is unrelated to HS200
  completion.
- Writes exist only through the opt-in store: single-sector CMD24/PIO for
  4 KiB page slots and 512-byte record sectors. No flush, TRIM, RPMB, CQE,
  ICE, boot-partition access, CMD25 or partition switching.

## Data store plan

The writable Data volume will stay on the existing RamBlock design: an
immutable packed seed plus a private store window inside userdata. Only the
store backend may write, and only to its fixed interval. The OS and SystemOS
windows, the SHNGROOT manifest, both VerifiedRoot objects and the whole padded
root image stay read-only.

`package/Gta4lEmmcStore.c` owns the layout and authorization policy. It is a
pure helper with no controller access: it places one 4096-byte v2 header, two
16-byte commit records per page in separate halves of a record area, and two
4 KiB page slots per page below a 1024 MiB tail reserve, keeps a 4 MiB guard
after the root image, and converts a relative store request into absolute
sectors only when the complete request is inside the plan and the store is
explicitly open. For the installed 6 GiB geometry the interval is 3,158,017
4 KiB blocks at LBA 33,710,032–58,974,167 (12.05 GiB): a 4 KiB header, a
48 MiB record area and 12 GiB of page slots for 1,572,864 pages. The earlier
1 GiB extent (526,337 blocks at LBA 54,763,472–58,974,167) lies inside the new
store and is no longer a valid fallback. The scratch page at LBA `0x03000000`
is also inside the 6 GiB slot area, so the scratch diagnostic must not run on
this layout; retiring it is part of the performance work.

`scripts/audit-gta4l-emmc-data-store.py` checks `board.toml [userdata]` and a
`userdata-root.json` report, prints the interval and refuses inconsistent
capacity, manifest or window/object extents. It never opens the image and
never authorizes a media write; the live extent still needs the owner's
confirmation.

`gta4l_emmc_write_sector()` adds one 512-byte CMD24/PIO media write with a
clean R1 check and a CMD13 `TRAN` + `READY_FOR_DATA` confirmation. The CMD19
bus-test timeout exception does not apply to it.

A commit writes the page slot first, then the 512-byte sector that holds its
16-byte record. Earlier commits rewrote the whole 4 KiB record block; the
format is unchanged and the other 255 records in that block are untouched.
This is implemented and host-tested but not yet booted.

The RamBlock persistence callbacks are implemented in the block adapter:
`native_ufs_store_open` builds the same plan from the verified manifest and
the requested window size, and the read/write/sync hooks run through the
controller lock. The modes are distinct:

- `gta4l-data-persist=1` opens the window read-only for a survey.
- `gta4l-data-persist=2` is explicit first initialization and accepts only a
  fully zero 4 KiB header block. A valid, damaged, other-seed or foreign
  (non-zero, no magic) header is refused; it never overwrites metadata it did
  not create.
- `gta4l-data-persist=3` is resume-only and accepts only a header valid for
  the exact seed digest and page count. Blank, damaged or other-seed metadata
  is refused and never recreated. Resume also refuses `sheng-data-reset`, so
  RamBlock's discard path cannot turn a valid overlay into a fresh one.

Both write modes read and classify the 4 KiB overlay header before arming and
require `EXT_CSD` to report the card write cache disabled. The default is `0`,
so the Data volume stays volatile unless the argument is present. Mode 2 is
hardware-qualified for the 1 GiB extent; mode 3 is qualified for both the
1 GiB and the installed 6 GiB extent. A failed write latches the store closed
for the rest of the boot, and a failed attach leaves Data unpublished.

Before either mode opens, the adapter reads and validates both GPT copies
(protective MBR, header and entry-array CRCs, matching geometry) and requires
exactly one `userdata` entry with the board's exact LBA range. A failed check
refuses with `gpt`.

A survey image adds `gta4l-data-persist=1` to the `emmc-block-3-root-data`
personality and a deadline. It must log
`GTA4L-EMMC STORE: mode=1 ram=1 open=1 blocks=... lba=... cache=.../...` and
report `st=1 cc=...` in the root summary; `cc` is the card cache-control bit
and the size field follows it. A refusal names its reason (`off`, `no verified
layout`, `geometry`, `gpt`, `size`, `ext_csd`, `cache enabled`, `header read`,
`already initialized`, `not initialized`, `damaged metadata`, `other seed`,
`reset not allowed`). The survey opens the window read-only, so a failed or
blank header leaves the Data volume volatile.

A scratch-only diagnostic (`gta4l-emmc-scratch=1`) exercises the write path
without mounting Data: it validates both GPT copies, requires the card cache
control bit clear, saves the 4 KiB page at absolute LBA `0x03000000`, fills
all eight sectors with distinct contents, writes the pattern, verifies it,
restores the saved page, verifies it again, and checks the neighbouring pages.
The page is in the unused userdata gap beyond the padded root image and below
the fixed store. The result is a `GTA4L-EMMC SCRATCH: rc=... st=... ph=...
fed=... c13a=... c13t=... t13a=... t13t=... lba=... sok=... flba=...
err=... r1=... ps=... ni=... ei=... pw=... pr=... rw=... rr=... gd=...
cc=...` panic. `sok` counts writes that returned a clean R1 and transfer
completion, `flba` is the first failed sector, `ph` is the failed phase
(0 command, 1 buffer feed, 2 completion wait, 3 card-status wait), `fed` is
the number of buffer words queued for that sector, `c13a`/`c13t` are the
failed write's CMD13 attempts and command timeouts, `t13a`/`t13t` are the
same totals across the whole scratch run, and `err`/`r1`/`ps`/`ni`/`ei` are
the mapped result and raw card/host status. A failed write may
still have reached media; the close-out read, not the panic, decides. Any
reported failure stops the run; no automatic repair.

The CMD24 transport is stricter than the CMD19 bus-test pattern. The card's
R1 is checked before the first buffer word is queued, and every word waits for
the controller's live Buffer Write Enable (SDHCI present-state bit 10). The
outer post-transfer R1 check and the CMD13 `TRAN` + `READY_FOR_DATA`
confirmation remain; the CMD19 timeout exception never applies.

A status read may miss its own command completion without the write being in
doubt. `wait_tran` therefore retries only consecutive CMD13 command timeouts,
up to three, inside the existing status-poll budget. Other CMD13 errors stay
terminal, and CMD24 is never retried. A persistent CMD13 timeout still fails
the write and latches the store closed.

A third scratch run confirmed the distinction: four sectors persisted, while
the fourth write's CMD13 timed out (`ph=3`, `err=-7`). The fourth sector matched
the intended pattern exactly; only the status command was lost.

The follow-up candidate passed the whole round trip on hardware: eight pattern
writes and eight restore writes returned success (`sok=16`), and the
independent TWRP close-out found the page and both guard pages zero with BOOT,
RECOVERY, EFS, sec_efs and both vroots unchanged. The status retry recovered
three CMD13 timeouts (`t13a=19`, `t13t=3`) without replaying CMD24. This
qualifies the one-page transport only; persistent Data, 4 KiB atomicity and
power-loss durability remain open.

### Torn overwrite status

The pinned v1 RamBlock overlay could not detect a torn overwrite: a host
simulation allowed four of eight sectors, reopened read-only and loaded a
half-new/half-old page with the presence bit still set.

The v2 overlay in the `gta4lunix/RamBlock` fork `persist/v2-double-buffer`
(at `63f56f5`) replaces the bitmap with two 16-byte commit records per page in
separate halves of a record area and two 4 KiB page slots. A write goes to the
alternate slot, then the record copy that does not hold the current record; a
new page gets both copies. Host tests pass for torn page writes, torn record
blocks and cross-page record rollback; no case reloads a mixed page.

The v2 kernel `54d0e512` built with RamBlock `ce85921` and passed the final
QEMU storage-ABI audit (`out/gta4l/storage-abi-v2-final`). Its first
write-enabled initialization boot is described below.

### Initialization attempt and stack fix

The first initialization image (`e16f3035`, kernel `54d0e512`) reached XNU and
panicked with `Invalid kernel stack pointer (probable overflow)` in the
exception entry. The backtrace resolves to
`storeVerifyGpt -> storeOpen -> native_ufs_store_open -> attachStore`. In that
kernel `attachStore` held 8,336 bytes (the inlined v2 open buffers), `storeOpen`
4,848 and `storeVerifyGpt` 1,168: 14,544 bytes of the 16 KiB kernel stack. The
pre-flight stack gate had parsed `sub sp, sp, #0x2, lsl #12` as 2 bytes and so
missed the frame; it now applies the shift and bounds the whole Data mount
chain.

The read-only close-out, with userdata unmounted, hashed the complete 2.008 GiB
extent as all zero (`9d0905e9...`), with the v2 header and every record block
zero. BOOT and its tail, both GPT copies, RECOVERY, EFS, sec_efs, the manifest,
both VerifiedRoot objects and the scratch page and guards all matched. The
panic wrote nothing to the store.

RamBlock `614b4ff` keeps the page buffers off the stack and makes attach fail
closed: a requested mode that cannot open or restore its store leaves Data
unpublished. Mode 3 resumes through the direct store path. The v2 kernel
`42687547` (RamBlock `614b4ff`, local UniXNU pin `a6e330c`) passes the stack gate
and the storage-ABI audit `out/gta4l/storage-abi-v2-stackfix`; it is not booted.
The extent is owner-approved. The initialization image `0d25c914` (payload
`633a52c9`) was written once to BOOT; full p69 `45be512f` matched the image
plus unchanged tail and the protected partitions, manifest and vroots matched.
It is not booted; the owner starts the single boot. The initialization left
56,049 committed pages at epoch 1, including the persisted APFS container and
volume superblock pages. The separate resume-only image `819fa659` (payload
`76ce66f2`, mode 3) was written once; full p69 `06e11606` matched and the same
protected regions matched. It is not booted. A private pre-canary baseline
holds all 89,563 committed pages and 94,640 nonzero slot blocks, with no
nonzero slot for an uncommitted page. An opt-in canary patch writes one fixed
4 KiB file under `/private/var/db` after the Data mount and before launchd
(`gta4l-data-canary=1`), or reads it (`=2`), and reports `cn=` in the summary
only when armed. Kernel `12d2f583` passes the stack gate and the storage-ABI
audit; the canary-write image `7ab3f840` (payload `a6e37605`) was written once
with full p69 `18569d0b` and the same protected hashes. It is not booted.
The write boot reported `cn=1/0`; the close-out found the exact 4 KiB canary
content (`0ce24788...`) in page slot 19, kept all 89,563 baseline pages, grew
to 136,481 committed pages with none missing, and matched the full padded
SHNGROOT. The verifier hashes all 4,096 bytes, has a 300-second fallback and
cannot create the file; image `c4356257` (payload `95227448`) was written once
with full p69 `d90e60fa` and the same protected hashes. It is not booted;
The verifier reported `cn=2/0`. The final audit matched the canary page in
its selected slot and kept all 89,563 pre-canary pages. The store had 140,578
committed pages; page 145,742 had only record copy 0 (sequence 1, slot 0),
the other 140,577 had both, and no invalid records or conflicting ties were
found. A fresh private backup of the extent holds the 140,578 pages. RamBlock
`8235d2c` restores an in-memory record when its media write fails, so a live
open cannot serve an uncommitted page; host cases cover a failed overwrite and
a new page whose second record write fails. `f0ac855` repairs a single valid
record copy on a read-write open before serving reads and fails the open if the
repair write fails; read-only opens make no writes. Kernel `6bf11cf9` passes the
stack gate and the storage-ABI audit. Page 145,742 had one record copy on media before the
repair boot. Repair image `da3e9502` (payload `00e1f617`, kernel `6bf11cf9`) was written once
with full p69 `91019e33` and the same protected hashes. The boot reported `cn=2/0`. Close-out found 140,648 committed pages with both
copies for every page, including 145,742, and no missing or rolled-back page
among the 140,578 pre-repair pages. The canary, BOOT and tail, protected
partitions, scratch guards and padded SHNGROOT matched. A fresh private
post-repair backup holds 140,648 pages. No physical power-loss test has run. The deterministic first cut image e0df6952b87503a7ed8cad90ef969fd52780785d1daada4f0e2eef4fe93afade (payload a57dfa13, kernel a13f42d4, mode 3, canary write, gta4l-store-cut=1) was written once to BOOT; full p69 acae25f6dcfea920f2710ce5f44f46e477fbeeb838516ed50c6886257d4561a8 matched the image plus unchanged tail, and the same protected regions matched. Its first boot aborted in the hook after the page-slot write because two
StoreOps instances had no owner. The read-only audit found page 9’s record
unchanged, the selected slot matching the post-repair backup, the inactive slot
holding exactly the canary content, and all 140,648 pages retained. This is the
intended page-boundary state but not a clean planned test. RamBlock `63f56f5`
makes the owner mandatory; kernel `e68dd0ce` passes the stack gate and the
storage-ABI audit. The fixed page-boundary image `053ee168` (payload
`956c4e63`, kernel `e68dd0ce`) was written once with full p69 `61b2a673` and
the same protected hashes. The boot produced `GTA4L-STORE-CUT mode=1 block=2067`. The read-only audit
found page 9’s record unchanged at `(4,1)`, selected slot 1 matching the backup,
inactive slot 0 holding the canary, and all 140,648 pages retained. This
qualifies the page-slot-before-record boundary for this test, not physical
power-loss durability. The second cut image `5e8f2e97` (payload `31504012`,
kernel `e68dd0ce`, store cut 2) was written once with full p69 `740993f1`
and the same protected hashes. The boot produced `GTA4L-STORE-CUT mode=2
block=1`. Page 9 advanced from `(4,1)` to `(5,0)`: copy 0 current, copy 1 still
valid and old, slot 0 holding the canary and slot 1 the old page. Page 0 also
advanced from an earlier boot and kept both copies. No record copy was missing,
all 140,648 pages remained, and the header, BOOT and tail, protected regions,
scratch guards and padded SHNGROOT matched. This qualifies the record-copy
boundary with one current and one old copy, not power-loss durability. The stress
image `4e602d05` (payload `d0c458c1`, kernel `bf85fd13`, mode 3) was written
once with full p69 `2be69f9e`; it rewrites a separate stress file continuously
and leaves the original canary untouched. The owner force-reset during the
loop. The audit found 140,648 pages with none missing or rolled back; only
page 380 changed, with both record copies valid (sequences 21,893 and 21,892),
and its selected slot held the canary content. The original canary, epoch 1,
BOOT and tail, protected regions and padded SHNGROOT matched. This qualifies
forced-reset recovery during about 21,893 write+fsync cycles, not physical
power loss or a torn 4 KiB block. The plain verifier `2bb9e370` (payload
`d355d2bd`, kernel `bf85fd13`, mode 3 plus canary check) was written once with
full p69 `4aa05fb4` and the same protected hashes. The owner booted it once:
it reported `cn=2/0`, reached `launchd`, and stopped at the expected
300-second diagnostic deadline. The final read-only TWRP close-out found
epoch 1 unchanged; 143,168 committed pages, all with two valid record copies
and no conflicting ties; all 140,648 baseline pages retained with no rollback
(7,113 advanced and 2,520 new); the original canary page at sequence 5, slot 0
matching the exact 4 KiB canary digest; the stress page at sequence 21,894,
slot 1 no longer matching the stress pattern (the verifier checked the
original canary, not the stress file); the scratch page and both guards
unchanged; and BOOT plus tail, both GPT copies, RECOVERY, EFS, sec_efs, the
manifest and the full padded SHNGROOT including both VerifiedRoot objects
matching their baselines. A fresh read-only backup taken after that audit
holds all 143,168 pages and 129,008 nonzero selected slots with no stray
nonzero slot; its extent SHA-256 `e06fdf46…` matched a second full device
read. A host reconstruction from the original seed and selected slots mounts
read-only on macOS and its canary matches `0ce24788…`; it is the migration
baseline, not a qualified 6 GiB image. UniXNU `f7c2a16` is local and not pushed, and no
UniXNU PR was opened, so an external clean build needs that pin published and
the fork branch kept.

This hardware-qualifies the opt-in persistent Data store for the tested 1 GiB
configuration: initialization, resume, a 4 KiB APFS file across boots, repair
of a missing record copy, two deterministic commit boundaries, and APFS mount
plus canary read after one forced reset. The installed 6 GiB overlay adds one
real iPadOS boot with 78,044 commits to 41,055 distinct pages, all records
valid, no page lost and no change in any checked protected region; it is
qualified for durability and layout, not
for performance. The store does not qualify physical power-loss durability, a
torn 4 KiB media write, repeated interruption or stale-slot fallback, or an
interruption between both record writes for a first-ever page. The record
sequences show repeated commits, not an exact count of completed `fsync`
calls. Persistent Data remains off unless `gta4l-data-persist=2` (new store)
or `=3` (resume) is explicitly present. The scratch transport result and APFS
recovery behavior are separate qualifications.

### 6 GiB migration installed; first boot pending

The current 1 GiB Data reconstruction grew on macOS to a
6,442,450,944-byte APFS container with the same volume UUID; the accessible
tree and original canary were unchanged and `fsck_apfs -n` passed. A prepared
v2 overlay over the pristine 6 GiB seed decodes with 262,144 records, no
high-page records and zero mismatches across all 1,572,864 pages. The
2,096 MiB install below the old store was written through TWRP, with the
header last: new header `e2a11fdd`, records `48187cf0`, first-1 GiB slots
`4f0d03ba`, migrated canary `0ce24788`, and the complete 2.05 GiB
destination read back as all zero before the write. A wrapper timeout during
the 48 MiB record phase left the header zero; a bounded resume wrote only the
records and header. The post-install audit matched both GPT copies, the new
header, records, slots and canary, the old store's full extent `e06fdf46`,
BOOT and tail `4aa05fb4`, RECOVERY/EFS/sec_efs, and the full padded SHNGROOT
`ae6e18e7`. The old store remains intact until the first 6 GiB boot writes
high pages.

`scripts/build-gta4l-diagnostic-payload.py` now pins the approved S5z23 ->
S6g grow, tree, policy, plain-framebuffer files and packed metadata; the 6 GiB
payload builds with the strict launchd and skip-setup gates. `runScratch()`
refuses a Data layout above 2 GiB before any I/O, so the legacy scratch page
cannot be written inside an expanded store. The first 6 GiB image `8eab7690`
failed before XNU at the UEFI boot menu with `Out of Resources`: it used the
board default `owned_memory_size` `0x7fe00000`. The same image was rebuilt
with the working verifier value `0x7c000000` as `7b02ca8d` (payload
`6f138bfc`, kernel `52ad5d60`), passed 29 preflight gates and the
exact-kernel storage-ABI audit, and was written once to BOOT. Full p69
`b9267576` matched the image plus the unchanged tail; protected partitions
and vroots were unchanged.

### First 6 GiB boot and post-boot audit

The owner booted `7b02ca8d` once and iPadOS reached SpringBoard with the 6 GiB
Data volume mounted. Settings reported about 7 GB total and 3.18 GB free. That
is the 6,442,450,944-byte APFS container the seed presents, not the 23.5 GB
userdata partition: the partition holds the 9.5 GB padded root image and the
12.05 GiB store, and a 22 GB Data volume would need about 44 GB of page slots
at two 4 KiB slots per page. The UI was unusably slow (see
[performance](#performance-and-limits)); the slowdown is not caused by the
6 GiB expansion.

The read-only post-boot TWRP audit, with userdata unmounted, found:

- the header unchanged at epoch 1 (`e2a11fdd`);
- value 1,572,864 pages in the header and 264,290 committed pages on media,
  every one with two valid record copies;
- 38,909 low pages advanced (sequence increased), 2,146 new pages in
  `1376256..1508489` (5.25–5.75 GiB into the volume), 0 regressed, 0 missing
  and 0 invalid records;
- the migrated canary page unchanged (`0ce24788`);
- both GPT copies valid and userdata still `15203328..61071326`;
- BOOT full p69 `b9267576`, RECOVERY `14e11370`, EFS `51fa824c`,
  sec_efs `3a265d58` and the full padded SHNGROOT `ae6e18e7` all matching
  their pre-boot hashes.

One boot committed 78,044 writes to 41,055 distinct pages, which is consistent
with the observed
boot and UI stalls: each update costs a slot write plus a whole-record-block
re-read and rewrite, all in single-sector CMD24/PIO with a fixed 1 ms CMD13
poll per sector. This qualifies the 6 GiB extent for layout and durability,
not for performance.

### Phase 1 latency image written once

The first fix image (`518e8bc6`, kernel `52263db3`, payload `98e3a92e`) was
written once to BOOT on 2026-12-01 after a 29/29 preflight at rung `t2-touch`
and an exact-kernel storage-ABI audit (`out/gta4l/storage-abi-phase1`,
190 slots/181 bindings). Full p69 after the write is `40aa6a8b`, matching the
image plus the unchanged tail; RECOVERY, EFS, sec_efs, the manifest and both
vroots are unchanged. The owner booted it once: iPadOS reached SpringBoard in
7 min 35 s; the UI was as slow as earlier persistence boots until about 8 min,
then became faster but still below the volatile seed. The read-only audit
found 264,786 committed pages (496 new, 30,756 advanced, 0 regressed or
missing), the canary intact, and BOOT, RECOVERY, EFS, sec_efs, both GPT copies,
the manifest, both vroots and the full padded SHNGROOT unchanged. The boot made
45,040 commits to 31,252 pages. No store-format change.

### Phase 0 counters

The next image (`00686e20`, kernel `b2967216`, p69 `77a875e1`) added a stats
ring sampled from the report thread: store calls and blocks, single-sector CMD24
count/time, controller-gate wait/hold and store-open time, plus RamBlock lock
wait/hold and request bytes.

- Mode 0 with the 1 GiB volatile seed (`2f8fb25d`): lock screen at 5 min 30 s,
  store untouched; `lw=0.44 s`, `lh=2.02 s`, `lmx=174 ms` at `t=840`.
- Mode 3 with the 6 GiB store: lock screen at 6–7 min. At `t=900`:
  `wbk=81,602`, `c24=652,808 = 8 × wbk`, `cus=355.4 s` (0.544 ms per CMD24),
  `lh=417.1 s`, `lmx=20.2 s`; the store open used about 18 s of controller time
  for 12,288 single-block record reads. Audit: 264,977 pages (all two valid
  records), 46,438 commits, 191 new pages, canary intact.
- A 12-row × 90 s ring is clipped on screen; later stats boots used at most
  10 rows.

### L5 sector-granular record writes

`PersistOverlay::writeRun` now writes only the 512-byte sector holding the
changed 16-byte record (RamBlock `ecf11fa`; board `b813065`). First hardware
result (`9c8d28cb`, kernel `cd68c34c`, p69 `74ac7aab`, stats ring):
`wbk=37,043`, record sectors `44,960`, `c24=341,304 = 8 × 37,043 + 44,960`
exactly; 0.551 ms per CMD24 and **5.08 ms of write-call time per commit**
(Phase 0: about 8.7 ms). New pages implied 7,917, matched exactly by the audit
(275,300 pages, 37,686 commits, all records valid, canary and protected regions
unchanged). The longest RamBlock hold fell from 20.2 s to 8.5 s.

The host crash model now cuts the medium after every 512-byte sector write of
an overwrite (9 cuts), a first-ever page (10) and a three-page run (28). Every
reopen served each touched page wholly old or wholly new; a first-ever page was
either absent or complete. On hardware, mode 2 covered the record boundary (one
new and one old valid copy) and the open-time repair of a single-copy page at
1 GiB. The first-ever-page copy-0-only cut was not produced on hardware: the
canary rewrite lands on an existing page and the cut is armed only during that
write, so mode 3 never saw a first-ever page.

### Display Zoom, not L5, blocked the UI

Both L5 boots and an old-kernel A/B (`00686e20`, kernel `b2967216`) showed no
lock screen. The A/B made 34,304 commits to 11,359 new pages, so L5 was not
required for the failure. A read-only reconstruction of the store (2.35 GB of
slots pulled compressed through TWRP) passed `fsck_apfs -n` clean, and its
`launchd` log showed SpringBoard and backboardd alive. A `gta4l-deadline=600`
boot (`761d41b0`, kernel `cd68c34c`, p69 `4bc8f978`) reported SpringBoard and
backboardd idle in port-set receive and **14,895 swap validations, 0 accepted,
14,895 rejected, 0 frames**.

The cause was `mobile/Library/Preferences/com.apple.iokit.IOMobileGraphicsFamily.plist`
holding `canvas_width=1536, canvas_height=2048` (Display Zoom enabled), which
`NativeLegacyDisplay::validateSwap` rejects because it accepts only full-screen
1200×2000 frames; the power log's `canvasRatio` was 1.31072, matching
(1536×2048)/(1200×2000). Under the owner's standing write approval, a 58-page,
10-record-sector store patch deleted the plist. The first slot-write pass
omitted `skip=` in its generated `dd` commands and wrote page 0 to all 58
slots; readback caught it before any boot, the slots were rewritten, and the
post-patch audit showed exactly 58 advanced pages, 0 unexpected, all records
valid. The next boot of the same deadline image reached the lock screen in
**5 min 50 s** (5 min 30 s mode-0 baseline; 6–7 min Phase 0; 7 min 35 s
Phase 1). Its post-boot audit: 299,585 pages, 28,691 commits (7,288 new), all
records valid, canary and protected regions unchanged.

### Daily L5 image

`out/gta4l/daily-l5-20261201/boot.img` (`e2ee0473`, payload `53fd7f08`, kernel
`cd68c34c`) uses `gta4l-data-persist=3` only: no deadline, stats ring or sample
argument. It passed the 29-gate preflight at rung `t2-touch` against the
exact-kernel storage-ABI audit `storage-abi-l5`, and was written once to BOOT:
full p69 `62439e09` matched the image plus the unchanged tail, with RECOVERY,
EFS, sec_efs, the manifest and both vroots unchanged.

The follow-up fix image (`60d515b4`, payload `3f662849`, kernel `7334f61e`,
p69 `a178c431`) adds R1/ADMA error recovery, scopes the 10 s busy budget to
media writes only, re-reads `NORMAL_INT_STATUS` before the transfer-complete
check in both data paths, adds the sector bound check to 4 KiB page-slot
writes, logs `EXT_CSD[196,166,167,222]` at store open, and requires
`native_ufs_store_write_sector` before a store attaches (RamBlock `a9d2df0`).
It passed the 29-gate preflight against `storage-abi-fix1` and was written
once to BOOT with full readback and booted by the owner: lock screen in
**5 min 16 s**. The post-boot audit found 304,900 pages, 25,940 commits and
5,315 new pages for that boot, all records valid with no regressions, and
BOOT, GPT, RECOVERY, EFS, sec_efs, the manifest, both vroots and the padded
SHNGROOT unchanged.

### L3 store reads

RamBlock `c44bc65` reads the 12,288-block record area in 8-block runs at open
(1,536 calls instead of 12,288) and merges adjacent selected slots in
`readRun`; the board routes `storeRead` through CMD18 in 32 KiB batches
(8 blocks). The measurement image (`c384d64d`, payload `46452029`, kernel
`d7160e13`, p69 `91e6005f`) reached the lock screen and at `t=90` reported
`sr=1,669` calls and `sb=12,421` blocks: calls are 10,752 below blocks, exactly
the 12,288 open reads now served by 1,536 calls. At `t=900`, `c24=329,270`
averaged 0.554 ms with a 107 ms maximum, so the write path was unchanged.

The stats line's `op=10,685` times only the controller `storeOpen` (10.7 ms),
not RamBlock's record scan, so this image does not measure the store-open
duration; the call count and the removed single-block reads are the evidence.
The post-boot audit found 312,723 pages, all with two valid record copies, no
bad CRCs and no regressed or missing pages; 123,074 sequence advances since
the post-patch snapshot, +68,443 of them across the two boots since the
304,900-page audit. The canary page now carries sequence 2 in slot 1 because
the store-cut image rewrote it; its content is the deterministic fill for the
6 GiB seed hash `b4a50481…`, replacing the 1 GiB seed hash `6533d83e…` that
the earlier fixed hash recorded.

### P3 lock windows

RamBlock `5981335` commits one Data page per lock hold and reads eight pages
per hold, releasing and revalidating between windows. The measurement image
(`ecd3c80c`, payload `7f52f216`, kernel `1f616c5c`, p69 `b3544d24`) reached the
lock screen. At `t=900` the longest single RamBlock hold fell from **10.22 s to
442 ms**, while cumulative wait rose from 228 s to 431 s; the mean media write
command stayed 0.553 ms (326,206 commands, 109 ms maximum). At `t=90` the store
read calls were 1,691 for 12,443 blocks, the same 10,752-call saving as L3.
The owner reported the UI as smoother but with intermittent hangs; there is no
duration or frequency record for them, so they are unexplained.

`lmx` is one lock hold, not a read or UI wait, and the higher cumulative wait
means this run does not show that reads usually waited less. The read-only
audit found 312,924 pages, all with two valid record copies, no bad CRCs and
no regressed or missing pages; 210,128 sequence advances since the post-patch
snapshot, +87,054 across the two P3 boots (the first stats panic was seen but
not photographed). The canary page 9, sequence 2 slot 1, still matches the
deterministic fill for the 6 GiB seed hash, and BOOT, GPT, RECOVERY, EFS,
sec_efs, the manifest, both vroots, the padded SHNGROOT and the store header
are unchanged.

### P4 CMD23 + CMD25 page-slot writes

A 4 KiB page slot now leaves as one `SET_BLOCK_COUNT` and one
`WRITE_MULTIPLE_BLOCK` data phase instead of eight single-sector CMD24s;
record commits stay single-sector CMD24. A CMD23 refusal sends no data and
falls back to CMD24 for that slot. The first image (`6fdad9ad`, payload
`4493d4fd`, kernel `9a235b89`, p69 `b28bf09a`) also enabled
`gta4l-store-verify=1`, which reads every slot back and compares it before
its record commits; a mismatch latches writes closed.

At `t=900`, with 36,138 slot writes (P3: 36,242), the media-command count fell
from 326,206 to **77,026** and the command time from 180.5 s to **87.2 s**;
the maximum command rose from 109 ms to 124 ms and the longest RamBlock hold
fell from 442 ms to 247 ms. The 77,026 is `36,138` CMD25 slots plus `40,888`
record-sector CMD24s, so it is one command per slot, not eight. CMD23 is not
counted separately and the readback is not in `cus`, so this is not a 2x
end-to-end claim. Writes continued through the last sample, meaning every
readback compare passed on this boot.

The audit found 319,488 pages, all with two valid record copies, no bad CRCs
and no regressed or missing pages; 285,644 sequence advances since the
post-patch snapshot, +75,516 for the P4 boot. The canary page and every
protected region still matched. The next write step is to drop the readback
verify and measure the end-to-end effect; read throughput is unchanged so far.

### P2a: verify off and the read-side header

The next image (`266954c5`, payload `5f640229`, kernel `803ed9f4`, p69
`f4d54da0`) drops `gta4l-store-verify` and adds the EXT_CSD and
verified-root counters to the stats header. The owner measured the lock
screen at **4 min 27 s**, 30 s faster than the P4 verify boot (4:57); the
slot-write counts were essentially equal (36,240 vs 36,138), so the readback
removal is the main difference.

At `t=900`: `cw=75,044` (P4: 77,026), `cus=86.4 s` (87.2 s), `cmx=129 ms`,
`lmx=233 ms`. Cumulative controller-gate hold fell from 173.5 s to 124.2 s,
consistent with removing the per-slot readback. The header reported
`dt=0x57` (DDR52 capability bit set), `wrp=0x20`, `wrs=0x31`, `rws=1`,
`vr=303,549` verified-root calls, `vs=1,151,288` 4 KiB spans and
`vi=321,059 ms` of verified-root I/O. Auto-CMD12 and cache trimming were not
enabled in this image, so this is the baseline for them.

The audit found 322,078 pages, all with two valid record copies, no bad CRCs
and no regressed or missing pages; 322,096 sequence advances since the
post-patch snapshot, +36,452 for this boot. The canary page and protected
regions still matched.

### Auto-CMD12 ADMA reads

`read_multi_adma` now sets `AUTO_CMD12` and drops the explicit stop; an
auto-CMD12 failure is read from the error status and carried in `stop_result`
(board `fb3fa9a`). The image (`1f8da172`, payload `c44b54ad`, kernel
`893250de`, p69 `a17af74f`) reached the lock screen in **4 min 30 s** against
P2a's 4:27, which is not a meaningful boot-time change.

The header still shows the effect on the read path: `vr=305,120` (P2a:
303,549), `vs=1,147,158` (1,151,288) and `vi=297,041 ms` (321,059 ms), so
**7.5% less verified-root I/O time for a similar request count**. At `t=900`:
`cw=69,160`, `cus=78.9 s`, `cmx=52 ms` and `lmx=87 ms` (P2a: 233 ms). One
pair of boots with different workloads does not prove causation, and the boot
time did not move, so this is an I/O-time saving rather than a startup win.

The audit found 325,566 pages, all with two valid record copies, no bad CRCs
and no regressed or missing pages; 355,239 sequence advances since the
post-patch snapshot, +33,143 for this boot. The canary page and protected
regions still matched.

### DMA cache-maintenance trim

Board `83361ac` stops cleaning and invalidating the extra canary page on every
production ADMA read; the DMA comparison diagnostic still pushes, flushes and
checks that page. This removes one page of cache maintenance per
verified-root read. Image `725080bb` (payload `39ba3594`, kernel `c9c8e1fd`,
p69 `6791c737`) reached the **lock screen at 4:20 and the wallpaper at 4:40**,
10 s earlier than Auto-CMD12 but within one-run noise. The read-only audit
found 330,028 pages, all with two valid record copies, 0 bad CRCs and 0
regressed or missing; 391,980 advances since the post-patch snapshot, +36,741
for this boot; canary and protected regions matched.

### Why the panic screen does not halt iPadOS

The payload redirects `panic()` and `panic_trap_to_debugger()` to
`scripts/xnu-panic-screen.c`. That renderer masks interrupts on the calling
CPU only, draws the text into the framebuffer and parks that CPU; XNU's
`DebuggerHaltOtherCores()` path never runs. The other cores keep running
SpringBoard, touch, APFS and RamBlock. The panel used to lose the text within
a second or two because the next swap copied a compositor frame over the
scanout; the display now stops presenting once the panic marker is set (see
[Panic screen freeze](#panic-screen-freeze)), so the text stays. Touch still
works after the panic; only the store writes and the presenting stop.

The audits show the tail: commits beyond the last stats sample were P2a +212,
Auto-CMD12 +305, L5 +643, and P4 about +39k (75,516 advances against 36,138
slot writes). The store-cut tests stayed valid only as a side effect: the cut
hook panics while its thread holds the RamBlock lock. The stats screen is a
`t≤900` snapshot, not an end state.

### Panic screen freeze

`GopFramebuffer` `cb959c9` (fork branch `gta4l-s5z20`) checks the scanout's
last row before every swap copy. When `0xC0FFEE11 0x5CEEDA7A` is present,
`kickOnce` retires the swap without copying, so the compositor keeps making
progress while the panic image stays the last content the GOP scans out. The
marker is read from the scanout because the panic screen writes it directly.

The first boot with that change (`p2e`: `8654da4a`, payload `0ce8f166`,
kernel `6946c405`, p69 `fb2efa06`) showed no panic screen after more than 15
minutes while the UI clock kept advancing. The audit found 347,969 pages
(+8,961), all with two valid copies, 0 bad CRCs, +62,253 sequence advances,
and the canary and protected regions intact; the store ran the whole session.
The marker lives inside the scanout, so a swap copy that started just before
the marker write can wipe both it and the text, after which presenting
resumes.

`GopFramebuffer` `3b7b9d7` (local UniXNU pin `b8d7cb0`) closes that race with
`gta4l_panic_display_request`, a display-owned flag outside the scanout. The
panic screen raises it before drawing and waits 500 ms (a fixed 24 MHz tick
count), so an in-flight copy lands first; the presenter checks the flag before
starting a copy. The patcher now requires the symbol, so a kernel without it
fails the payload build instead of silently keeping the old race. The added
code fits the panic cave with 33 bytes spare; the formatter pin moved and the
fit check now compiles the request path in. Image `p2f` (`52ab7121`, payload
`ca0a5c2b`, kernel `56c8291b`, p69 `8fb595f3`) is flashed with full readback
and 95% battery. Its boot is the latch dwell test: confirm the stats screen
appears at `t=900` and stays, leave it at least ten minutes, then power off to
TWRP. An unlatched store would add about 30 record advances per second.

### Diagnostic-panic write latch and timing header

The panic screen parks only the CPU that calls it (see
[Why the panic screen does not halt iPadOS](#why-the-panic-screen-does-not-halt-ipados)),
so the other cores keep writing Data after a diagnostic panic. Board `8d6cf7d`
latches store writes closed immediately before the stats panic; the audit can
then match the `t=900` snapshot instead of including the post-panic tail. The
same image prints `hs=` (EXT_CSD HS_TIMING) and `clk=` (`host.clock_hz`) in
the stats header, so the production timing is known before DDR52 is attempted.
Image `72a5cfb2` (payload `3fdb1d9b`, kernel `d4a943b5`, p69 `9bc88d24`) is
flashed with full readback and booted by the owner: lock screen **4:25**,
wallpaper **4:40**, the same as the cache-trim boot. The stats header at
`t=900` read:

```text
dt=87 wrp=20 wrs=31 rws=1 hs=1 clk=50000000 vr=301278 vs=1138019 vi=281823
```

`vi` is 281,823 ms, 12.2% below P2a (321,059 ms) and 5.1% below Auto-CMD12
(297,041 ms) with the same read path as the cache-trim boot. `hs=1` is EXT_CSD
HS_TIMING and `clk=50000000` is the programmed card clock.

**Production timing is now known: HS, 8-bit, 50 MHz SDR.** The diagnostic
packaging appends `gta4l-emmc-block=3 gta4l-emmc-windows=1
gta4l-emmc-verify=1 gta4l-emmc-dma=1 gta4l-emmc-root=1` to the boot
arguments, so the persistent-root boot takes the verified-windows start path.
That path runs `gta4l_emmc_set_hs_timing(1)` and then the verified 8-bit
switch, and the store only opens after they succeed. The earlier idea that
production ran legacy 1-bit 400 kHz, and that DDR52 needed a missing
HS+width sequence added to init, was wrong. DDR52 is a delta on the qualified
50 MHz HS 8-bit path.

The `t=900` row (last sample; the panic followed at `Gta4lEmmcBlock.cpp:328`):

```text
rr=14833 rw=6486 rb=157978112 wb=107737088 sr=38875 sb=50786
sw=55812 wbk=26303 cw=55812 cus=65099738 cmx=103872
gw=12053320 gh=104714589 gmx=103873 lw=185464991 lh=111001378 lmx=308876
```

`cw = sw = 55,812` means one media command per store write call (CMD23+CMD25
page slots, single-sector records), with no readback because store verify is
off. `cus/cw` is 1.166 ms mean command time, `cmx` 103.9 ms, and `lmx`
309 ms — below P3's 442 ms longest RamBlock hold. Data writes were 102.8 MB
in 900 s.

The read-only TWRP audit passed: **339,008 pages**, all with two valid record
copies, 0 bad CRCs, 0 regressed or missing; 450,179 sequence advances since
the post-patch snapshot, **+58,199 for this boot**; canary page 9 sequence 2
slot 1 and every protected region matched. The latch is not yet proven: the
audit increment is close to the `t=900` store counters but the counter and
record-sequence models are not 1:1, and the dwell time between the panic and
power-off is unknown. A controlled dwell boot decides it: leave the next
image on the frozen panic screen for at least ten minutes; an unlatched store
would add roughly 30 advances per second of dwell.

The first attempt did not show a panic screen at all: the owner waited more
than 15 minutes, the UI clock kept advancing, and the read-only audit found
347,969 pages (+8,961), all with two valid copies, 0 bad CRCs, 0 regressed or
missing, +62,253 sequence advances and the canary and protected regions
intact. Either the sampler did not fire or the panic drew and a swap already
in flight wiped the text and the last-row marker before the display could
latch. The second risk is real: the marker lives inside the scanout, so a copy
that started just before the marker write lands on top of it. The next image
closes that race: the panic screen raises `gta4l_panic_display_request`, a
display-owned flag outside the scanout, before it draws, then waits 500 ms for
any in-flight copy; the presenter checks the flag before starting a copy.

**Verified on p2f** (`52ab7121`, payload `ca0a5c2b`, kernel `56c8291b`, p69
`8fb595f3`). The stats screen appeared at `t=900` and stayed up; the header
read `dt=87 wrp=20 wrs=31 rws=1 hs=1 clk=50000000 vr=305529 vs=1147304
vi=306905`, and the last row:

```text
rr=15174 rw=7016 rb=144600576 wb=135376896 sr=35652 sb=47520
sw=69673 wbk=33051 cw=69673 cus=78390875 cmx=108095
gw=12620343 gh=115290006 gmx=108096 lw=169911653 lh=122290994 lmx=312236
```

This boot wrote more than p2d (135.4 MB vs 102.8 MB), so `vi` 306,905 ms is
not comparable to 281,823 ms; the read counts are the same and the extra write
work displaced reads. After a 3-minute dwell the read-only audit found
**351,540 pages**, all with two valid record copies, 0 bad CRCs, 0 regressed
or missing, +33,051 sequence advances, and the canary and protected regions
intact. The advance delta equals `wbk` at `t=900` exactly; unlatched writes
would have added ~6,600 for the dwell. **The write latch and the display
freeze are both verified.** p2d's earlier +58,199 delta remains unexplained
by its own counters; it may have included a longer post-panic window or a
second boot between audits, so it is not used as latch evidence.

### DDR52

Board `1545766` adds DDR52 on the qualified HS 8-bit 50 MHz path. The card
switches to `BUS_WIDTH=6` while the host still sends SDR at 50 MHz, then
`HOST_CONTROL2` selects `UHS_DDR50` and the RCG moves to 100 MHz; the
controller sends 50 MHz to the card on both edges (100 MT/s). The first data
after the switch is the EXT_CSD readback, because the card already drives DDR;
HOST_CONTROL2 must change before it. Any command, timing, clock or readback
failure reverts to 50 MHz SDR 8-bit (clear HOST_CONTROL2, 50 MHz, CMD6
`BUS_WIDTH=2`, verified readback). A failed revert panics instead of
continuing on an unknown bus. The stats header prints `bw=` (EXT_CSD[183]) and
`ddr=` (HOST_CONTROL2 UHS bits); `hs=` stays 1 in both modes.

Image `p3a` (`b5fff8ba`, payload `e9326f99`, kernel `cc00ed0d`, p69
`028f3970`) was flashed with full readback and 100% battery, 29/29 preflight,
ABI 190/181, with `gta4l-store-verify=1` and DDR52 on by default. It
**panicked during startup**: `GTA4L-EMMC P5 REPORT rc=0 stop=0 mode=3`,
`online=0`, `last_stop=2`, `wp=1`, and the last good mode was verified HS
8-bit SDR at 50 MHz (`hs=1`, `bw=8`, `hspd=1`, `clk=50000000`). The store
never opened (`online=0`). The read-only audit found 351,540 pages, all with
two valid copies, 0 bad CRCs, and **545,483 advances — identical to p2f**, so
this boot wrote nothing to Data; the canary and protected regions matched.

Cause: EXT_CSD byte 183 is write-only (`W/E_P`), and the DDR entry compared
its readback with 8. The read shows 0, so the function returned `ERR_ARG`
before any switch; the block treated `reverted == 0` as an unproven bus and
panicked. The fix:

- No byte-183 comparison. The entry keeps a pre-switch EXT_CSD baseline, and
  a successful DDR transfer plus identical read-only properties (bytes
  192–511) proves the switch; `bw=` reports the driver's verified mode, not a
  card readback.
- The RCG readback must match the 100 MHz row; HOST_CONTROL2 must read back
  UHS_DDR50.
- DDR52 is now opt-in with `gta4l-emmc-ddr52=1`, so a failed attempt cannot
  break a normal boot. A failed revert still panics, and the panic message
  carries the switch, clock and verify results.
- The transport archive builder missed a source change and needed
  `build/gta4l-emmc-probe` and `build/gta4l-emmc-block` removed before it
  rebuilt; the next image is built that way.

Image `p3b` (`152f92ed`, payload `f3ce360a`, kernel `9350f612`, p69
`6b488d69`) was flashed with full readback and 100% battery, 29/29 preflight,
ABI 190/181, with `gta4l-store-verify=1` and DDR52 on. It reached the stats
panic at `t=900` — so the kernel and report thread ran — but every store field
was zero (`dt=0 wrp=0 wrs=0 rws=0 hs=0 bw=0 ddr=0 clk=0`), `sr/sw/cw/cus=0`,
and `wb=1.09 GB` of RAM writes. The store never opened, there was no lock
screen, and the read-only audit found **545,483 advances, identical to p2f**
— zero Data writes; canary and protected regions intact. The earlier reading
that "the root path at DDR crawled" was wrong: p3b's verified-root counters
show about 94.7 s for 265K calls and its RamBlock write count is the refused
Data-write path, not eMMC throughput. p3b failed the same way as p3f, below.

p3d additions: the Linux sdhci-msm DDR setup the driver lacked
(`CORE_DDR_CONFIG` POR `0x80040873`, `CORE_DDR_CAL_EN` in
`CORE_DLL_CONFIG_2`, saved and restored), a 128 KiB CMD18 read at DDR
followed by a revert and a matching SDR read, and a mode capture before
`storeOpen` so `hs/bw/ddr/clk` appear even when the store never opens.
`gta4l-emmc-ddr52=1` is the bounded test+revert; the boot continues at SDR
unless the revert or the compare fails. Image `p3d` (`5fced8da`, payload
`f7140b38`, kernel `3c7217be`, p69 `b0e1e026`) panicked in the test cleanup:
the 128 KiB buffer was allocated with `IOMallocAligned` and freed with
`IOFree`, and XNU's kmem guard panics on that mismatch (`size=131072`). The
panic came after all three test steps, so the DDR read and the revert did not
hang this time; whether the data matched is unknown because the bad free ran
first. The audit found 545,483 advances, identical to p2f — zero Data writes.
p3e frees with `IOFreeAligned`, reports a mismatch as `bad=`/`off=` before
panicking, and sets `ddrt=1` in the header when the test passes. Image `p3e`
(`e08c1bc4`, payload `a5f36eb5`, kernel `ecb0c15a`, p69 `00d46b22`) is
flashed with full readback and 100% battery. Expected on a pass: the boot
continues at SDR, the lock screen appears around 4:30–5:00, and the `t=900`
header reads `hs=1 bw=2 ddr=0 ddrt=1 clk=50000000` with normal store counters.
A failed read or compare panics with `r= clear= s= bad= off=`; a stall at the
boot bar means the DDR read itself hung.

The p3e boot reached the lock screen at **4:18** (wallpaper about 35 s later,
consistent with store verify). The `t=900` header read:

```text
dt=87 wrp=20 wrs=31 rws=1 hs=1 bw=2 ddr=0 ddrt=1 clk=50000000
vr=311861 vs=1161473 vi=333267
t=900 rr=15322 rw=6285 rb=145636864 wb=1116323984
sr=35905 sb=47773 sw=58901 wbk=27254 cw=58901 cus=67974048 cmx=103309
```

`ddrt=1`, `bw=2`, `ddr=0` and `clk=50000000` confirm the 128 KiB DDR read
matched the SDR read and the revert was clean; the store then ran at SDR with
verify on and normal counters. This qualifies DDR **reads and the switch**, not
the store at DDR. The read-only audit found **355,933 pages** (+4,393), all
with two valid record copies, 0 bad CRCs, 0 regressed or missing, and
**+27,254 sequence advances — exactly `wbk` at `t=900`**, so the latch held
and nothing was written after the sample; the canary and protected regions
matched. Image `p3f` (`d5a43600`, payload `82d1e9b4`, kernel `ecb0c15a`, p69
`38c9b12b`) keeps DDR active (`gta4l-emmc-ddr52=2`) with verify on; flashed
with full readback and 94% battery. Its boot reached the `t=900` stats panic
with `hs=1 bw=6 ddr=1 ddrt=0 clk=100000000`; `ddrt=0` is expected because `=2`
skips the bounded test. `vr=261672` and `vi≈96.5 s` (about 0.37 ms per call)
show DDR verified-root reads working and about 2.9x faster than p3e's 1.07 ms.
No lock screen was reported. Every store field was zero
(`sr/sw/cw/cus=op=0`, `dt=wrp=wrs=0`); `rb=14962176` and `wb=843186176` are
RamBlock byte counters, not verified-root bytes or persistent writes. The
read-only audit found record SHA-256 `3c02906b`, **355,933 pages**, all with
two valid copies, 0 bad CRCs, 0 regressed or missing, and **572,737 sequence
advances — identical to p3e**, so this boot wrote nothing to Data. Canary and
protected regions matched.

p3f and p3b shared a startup race, not a DDR data fault. RamBlock's
`attachStore` asks `native_ufs_store_mode()` which policy to use. That function
returned 0 while `gta4l_store_owner` was still null, and the owner is
registered late in `runWindows()`, after the windows are published. With mode
0, `attachStore` skips `attachPublishes` and publishes Data without the store;
a direct disk of this size then refuses every write with
`kIOReturnNotReady`, which is why RamBlock counted hundreds of MB of writes
while the eMMC store counters stayed zero. DDR makes the verified-root reads
fast enough that the Data mount can reach `attachStore` before the owner is
registered; at SDR the kernel was slower and the owner won the race. The mode
RamBlock actually saw was not sampled, so this is the leading explanation
supported by the zero store fields and the refused-write counters, not a
direct observation.

The fix reports the requested mode from the `gta4l-data-persist` boot argument
whether or not the owner exists, and `native_ufs_store_open()` waits up to
60 s in 50 ms steps for the owner. If it never appears, the open refuses with
`owner timeout`, RamBlock leaves Data unpublished, and the failure is visible.
The stats header now carries `pm=` (requested mode), `ps=` (RamBlock persist
state), `ow=` (owner registration, ms), `at=` (first store open, ms) and `aw=`
(owner wait, ms). This also closes a fail-open path that existed at SDR; that
path had only been winning the race.

Image `p3g` (`43fbc5fd`, payload `24121aca`, kernel `eaf2d356`, p69
`fb337ef7`) carries the race fix with `gta4l-emmc-ddr52=2`,
`gta4l-store-verify=1` and a 10x90 s stats ring. It passed 29/29 preflight
gates, the exact-kernel storage audit `storage-abi-p3g` (190 slots/181
bindings) and the stack-frame gate (`native_ufs_store_open` 128 B); it was
written once to BOOT with full readback at 100% battery and the tail,
RECOVERY, EFS, sec_efs, manifest and both vroots matched.

The p3g boot reached the lock screen in about **4.5 minutes**. At `t=900` the
header read `hs=1 bw=6 ddr=1 ddrt=0 clk=100000000 vr=298269 vs=1136279
vi=318630 pm=3 ps=2 ow=26117 at=26112 aw=51`; `sr/sw` were non-zero and
`sw=cw=70913`, `cus=81484693`, `cmx=123485`, `wbk=32785`. **The store tried
to open 5 ms before the owner was registered, and the 51 ms wait kept the
persistent resume (`pm=3 ps=2`)** instead of publishing volatile Data. This is
the first observed proof of the race and the fix. Writes continued through the
last sample with verify on, so every slot readback compared equal.

The read-only TWRP audit (95% battery) found **361,276 pages**, all with two
valid records, 0 bad CRCs and 0 regressed or missing; **+32,785 sequence
advances — exactly `wbk` at `t=900`** — for **605,522 cumulative** against the
common post-patch baseline. Record SHA-256 `4452f396`, canary page 9 sequence 2
slot 1 and its seed-derived content matched, and the store header, both GPT
copies, BOOT and its tail, RECOVERY, EFS, sec_efs, the manifest, both vroots
and the full padded SHNGROOT were unchanged. This qualifies the store at DDR
for this verified run, not physical power-loss durability; the audit checks
records, canary and the listed protected regions, not every Data slot. Boot
time stayed near the SDR range, so the run does not demonstrate a speed gain.

### ADMA2 writes

The 4 KiB page-slot write now has an opt-in ADMA2 path (`7a6fb19`). It reuses
the block adapter's existing 32-bit descriptor table and 64 KiB bounce buffer
when `gta4l-emmc-dma=1`; otherwise the PIO CMD25 path is unchanged. CMD23
still bounds the transfer, and the caller cleans the table and the slot with
`kIOMemoryIncoherentIOStore` before the kick. The transfer mode is
`BLOCK_COUNT_EN | MULTI | DMA_EN` with no auto-CMD12, because CMD23 already
stops the card. The controller's ADMA select is restored to PIO before the
TRAN wait, and any data fault or R1 error goes through the existing bounded
stop/reset path.

`gta4l_emmc_write_blocks_adma` returns `GTA4L_EMMC_ERR_NO_CMD23` only when
CMD23 was refused and no data was sent, so the store may fall back to CMD24.
Any later failure latches the store closed and suppresses the record; the old
slot stays selected. Record sectors remain single-sector CMD24. The stats
header adds `dw=` (ADMA write attempts) and `dx=` (failed attempts).

Host coverage: ADMA write success with byte-for-byte slot capture, descriptor
fault, missing TC, length error, data CRC, R1 error and CMD23 refusal in the
core suite (250 scenarios/141 mutation controls), plus a store integration
scenario that checks the captured slot and that a failed transfer blocks the
record and all later writes. The store suite passes.

Image `p4` (`373d0450`, payload `1b23655f`, kernel `032e6e89`, p69
`903600cf`) runs **SDR** (`gta4l-emmc-ddr52=0`) with `gta4l-emmc-dma=1`,
`gta4l-store-verify=1` and a 10x90 s stats ring. It passed 29/29 preflight,
the exact-kernel audit `storage-abi-p4` (190/181) and the stack gate; it was
written once to BOOT with full readback at 100% battery, and the protected
regions and both vroots matched.

The p4 boot reached the lock screen at **4:35**, with the wallpaper at the
same time (p3e's wallpaper had lagged by about 35 s). The `t=900` header read
`hs=1 bw=2 ddr=0 clk=50000000 vr=320274 vs=1168823 vi=287481 pm=3 ps=2
ow=28670 at=28686 aw=0 dw=27829 dx=0`; at SDR the owner registered 16 ms
before the store open, so the wait was not needed. `dw=dx=wbk=27829`: every
4 KiB slot used ADMA2, none failed, and every verify readback passed. `cw`
was 58,946 and `cus` fell from p3e's 68.0 s to **32.3 s** (1.15 ms to 0.55 ms
mean per command) for about 2% more slots. The lock-screen time is within the
SDR range; the same-time wallpaper is consistent with faster writes but one
boot does not prove it.

The read-only TWRP audit (91% battery) found **364,564 pages** (+3,288), all
with two valid records, 0 bad CRCs and 0 regressed or missing; **+27,829
sequence advances — exactly `wbk` and `dw`** — for **633,351 cumulative**
against the common post-patch baseline. Record SHA-256 `2ec63edb`, canary page
9 sequence 2 slot 1 and its seed-derived content matched, and the store
header, both GPT copies, BOOT and its tail, RECOVERY, EFS, sec_efs, the
manifest, both vroots and the full padded SHNGROOT were unchanged. This
qualifies the ADMA2 write path at SDR with store verify on, not power-loss
durability or a boot-time gain.

Image `p5` (`58fd88b0`, payload `ebfb951a`, kernel `032e6e89`, p69
`f786096c`) is the verify-off timing run: SDR, ADMA writes,
`gta4l-store-verify=0`. It passed 29/29 preflight against `storage-abi-p4`
and was written once with full readback at 95% battery; the protected regions
matched.

The p5 boot reached the **lock screen at 4:05** and the wallpaper at **4:09**,
the fastest persistent-store boot so far (the verify-off cache-trim PIO boot
was 4:20/4:40). The stats screen was skipped and the tablet hard-powered off,
so there is no `wbk`, `dw`/`dx` or `cus` for this boot; the lock-screen time is
the timing result.

The read-only TWRP audit (97% battery) found **364,625 pages** (+61) with all
**364,625 two-copy records**, 0 single-copy, 0 bad CRCs, and 0 regressed or
missing. It recorded **+30,222 sequence advances** for **663,573 cumulative**
against the common post-patch baseline; record SHA-256 `077821e3`. The canary
page 9 sequence 2 slot 1 and its seed-derived content matched, and the store
header, both GPT copies, BOOT and its tail, RECOVERY, EFS, sec_efs, the
manifest, both vroots and the full padded SHNGROOT were unchanged. Since slot
verification was off, this confirms the record stream, not every slot's
contents; p4 remains the verified baseline.

Image `p6` (`24e56f21`, payload `9034ecc8`, kernel `04f49477`, p69
`915e4977`) is the first **DDR52 + ADMA2 write** combination, with
`gta4l-store-verify=1` and a 5x60 s stats ring. It carries the stats-freeze
fix (`57b359f`): the latch closes before the final sample, the controller
gate is drained, and the header reports `rk` (successful record CMD24s) and
`lk` (drain success). It passed 29/29 preflight against the exact-kernel
audit `storage-abi-p6-final` (190/181) and was written once to BOOT with full
readback at 99% battery; the protected regions and both vroots matched.

The p6 boot reached the lock screen at **3:42** with the wallpaper at 4:01.
The `t=300` header read `hs=1 bw=6 ddr=1 clk=100000000 pm=3 ps=2 at=27460
ow=27462 aw=51 dw=30210 dx=0 rk=30222 lk=1`; `wbk` rose from 23,822 at
`t=240` to 30,210 at `t=300`. `dw=wbk=30210`: every 4 KiB slot used ADMA2 at
DDR, none failed, and every verify readback matched. `cw` was 60,432, so
`cw − wbk = 30,222 = rk`; `rk − wbk = 12` predicted 12 new pages.

The read-only TWRP audit (95% battery) found **364,637 pages (+12)**, all with
two valid records, 0 single-copy, 0 bad CRCs, 0 regressed or missing, and
**+30,210 advances (693,783 cumulative)**. The record check was exact:
**30,210 + 12 = 30,222 = `rk`**. Record SHA-256 `68cb7d38`; canary page 9
sequence 2 slot 1 and its seed-derived content matched, and the store header,
both GPT copies, BOOT and its tail, RECOVERY, EFS, sec_efs, the manifest, both
vroots and the full padded SHNGROOT were unchanged. This qualifies DDR52
reads with ADMA2 writes and store verify on, and validates the stats freeze;
it is one boot, not a failure-rate or power-loss qualification.

Image `p7` (`6d665915`, payload `c452c110`, kernel `04f49477`, p69
`740ad933`) is the daily-image candidate: DDR52 reads, ADMA2 writes,
`gta4l-store-verify=0` and no stats ring. It passed 29/29 preflight against
the same exact-kernel audit `storage-abi-p6-final` (190/181) and was written
once to BOOT with full readback at 98% battery; the protected regions and
both vroots matched. The p7 boot reached the lock screen at **3:24** and the
wallpaper at **3:29**, the fastest persistent boot so far.

The read-only TWRP audit (98% battery) found **365,034 pages (+397)**, all
with two valid records, 0 single-copy, 0 bad CRCs, 0 regressed or missing, and
**+45,940 advances (739,723 cumulative)**; record SHA-256 `db470b77`. Canary
page 9 sequence 2 slot 1 and its seed-derived content matched, and the store
header, both GPT copies, BOOT and its tail, RECOVERY, EFS, sec_efs, the
manifest, both vroots and the full padded SHNGROOT were unchanged. Verify was
off, so this confirms the record stream, not every slot's contents; p7 is the
daily candidate and p6 remains the verified DDR+ADMA baseline.

Image `q1` (`a622a952`, payload `9de9b3f3`, kernel `7dc702be`, p69
`dd5deb28`) is the read/write Data-lock-wait measurement image. It adds
RamBlock `50eb6bc` (separate read and write lock waits, maxima, and a read
histogram at 1, 10 and 100 ms) and the board q1 row under
`gta4l-emmc-stats-q1=1`. DDR52 + ADMA, `gta4l-store-verify=0`, 10x30 s ring.
It passed 29/29 preflight against the exact-kernel audit
`storage-abi-q1-final` (190/181) and was written once to BOOT with full
readback at 98% battery; the protected regions and both vroots matched. The
q1 boot is a measurement, not a daily image; the stats panic lands at
`t=300`, about 5.5 min after power-on.

The first q1 boot froze on the home screen with no stats text; the clock
stopped, which is the panic display freeze. Its read-only audit found
365,057 pages (+23), all with two valid records, 0 single-copy, 0 bad CRCs,
0 regressed or missing, and +30,432 advances (770,155 cumulative); record
SHA-256 `e1766a3d`; canary and protected regions unchanged. The count is the
size of one 300 s ring, so the freeze fired on schedule and only the panic
text failed to draw. The second q1 boot, also on the home screen, drew it.
The missing text is an intermittent panic-display fault, not a store fault.

The second q1 header read `hs=1 bw=6 ddr=1 clk=100000000 pm=3 ps=2 at=27869
ow=27874 aw=51 dw=23349 dx=0 rk=23361 lk=1 q1=1`. The read/write Data-lock
rows (cumulative; waits in us; `h1`/`h10`/`h100` are exclusive bins of read
acquisitions that waited 1-10 ms, 10-100 ms and at least 100 ms):

| t | wbk | read wait `lwr` | write wait `lww` | `lmr` | `lmw` | reads `nr` | h1 | h10 | h100 |
|---|---|---|---|---|---|---|---|---|---|
| 90 | 1 | 0.04 s | 0 | 6 ms | 0 | 220 | 3 | 0 | 0 |
| 120 | 1,217 | 2.0 s | 0.19 s | 893 ms | 57 ms | 2,721 | 32 | 5 | 3 |
| 150 | 3,878 | 18.9 s | 1.53 s | 1,763 ms | 223 ms | 11,022 | 521 | 114 | 34 |
| 180 | 8,630 | 25.7 s | 3.13 s | 1,763 ms | 223 ms | 14,076 | 806 | 233 | 50 |
| 210 | 18,868 | 34.8 s | 7.42 s | 1,763 ms | 489 ms | 15,392 | 972 | 291 | 68 |
| 240 | 22,493 | 38.2 s | 7.76 s | 1,763 ms | 489 ms | 15,657 | 1,000 | 297 | 73 |
| 300 | 23,349 | 38.2 s | 7.77 s | 1,763 ms | 489 ms | 16,514 | 1,005 | 297 | 73 |

Reads waited 38.2 s in total against 7.8 s for writes. 73 reads waited at
least 100 ms and the longest waited 1.76 s, which is long enough to freeze the
UI. Almost all of it fell between `t=120` and `t=240`, the write burst; from
`t=240` to `t=300` read waits grew by only 15 ms. This confirms that Data
reads queue behind the write burst on the RamBlock lock. The longest read
wait is far above the longest single lock hold seen before (97 ms on p6),
which points to readers losing the lock repeatedly to a writer that re-takes
it between page commits (the P3 yield loop), not to one long hold. That
handoff cause is an inference; the counters do not show lock order.

The second q1 boot's read-only audit (98% battery) matched exactly:
**365,069 pages (+12)**, all two-copy, 0 single-copy, 0 bad CRCs, 0 regressed
or missing, and **+23,349 advances (793,504 cumulative)**; the record check
**23,349 + 12 = 23,361 = `rk`** passed. Record SHA-256 `4c816894`; canary and
all protected regions matched.

Image `q2` (`66eed437`, payload `70388847`, kernel `11f8d26a`, p69 pending)
is the fair-handoff measurement image. RamBlock `299e2f0` counts waiting
readers and gives one scheduling tick to the gate before a write re-takes the
lock between page commits, targeting the 1.76 s read tail without changing
commit order or durability. Same DDR52 + ADMA, verify off, 10x30 s q1 ring.
It passed 29/29 preflight against the exact-kernel audit
`storage-abi-q2-final` (190/181) and was written once to BOOT with full
readback at 100% battery; p69 `6204ca2b`; the protected regions and both
vroots matched.

The q2 boot's header read `ddr=1 bw=6 clk=100000000 pm=3 ps=2 at=28493
ow=28496 aw=51 dw=24688 dx=0 rk=24700 lk=1 q1=1`. Reads waited 31.8 s
(q1 38.2 s) and writes 13.9 s (q1 7.8 s); `lmr` fell from 1.763 s to
**936 ms**, but reads at or above 100 ms were **80 vs 73** and the 10–100 ms
bin was 262 vs 297. Nearly all read waiting again fell in `t=120..240`; the
last three rows added 11 ms. The 1 ms reader yield reduced the worst case but
did not remove the ≥100 ms tail and doubled the write wait, so fairness
alone is not the fix.

The read-only TWRP audit (100% battery) found **365,081 pages (+12)**, all
two-copy, 0 single-copy, 0 bad CRCs, 0 regressed or missing, and **+24,688
advances (818,192 cumulative)**; the record check **24,688 + 12 = 24,700 =
`rk`** passed. Record SHA-256 `6a989d03`; canary and all protected regions
matched.

Image `q3` (`c04d30cb`, payload `b65aba9b`, kernel `e4f27877`, p69
`c66f2578`) is the lock-trace measurement image. It adds RamBlock `c337937`
(longest hold split by read/write, total unlock handoffs, and the most
handoffs a read wait spanned) and prints `rmx`/`wmx`/`rhm` in the q1 header.
DDR52 + ADMA, verify off, 10x30 s ring. It passed 29/29 preflight against the
exact-kernel audit `storage-abi-q3-final` (190/181) and was written once with
full readback at 100% battery; p69 `c66f2578`, the tail, protected regions
and userdata manifest matched. The automated post after-image block read
returned empty once; an immediate read-only recheck matched `ad7facb2` and
the full p69. Not booted. The q2 audit baseline is 818,192 advances and
365,081 pages.

The q3 boot's header read `ddr=1 bw=6 clk=100000000 pm=3 ps=2 at=27502
ow=27504 aw=51 dw=30230 dx=0 rk=30244 lk=1 q1=1 rmx=20436 wmx=95138
rhm=528`. Reads waited 23.1 s and writes 15.5 s; `lmr` was 1.214 s while the
longest single read hold was 20.4 ms and the longest write hold 95.1 ms. One
read wait spanned **528 lock handoffs**, confirming repeated reacquisition
rather than one long hold.

The q3 audit (97% battery) found **365,095 pages (+14)**, all two-copy, 0
single-copy, 0 bad CRCs, 0 regressed or missing, and **+30,230 advances
(848,422 cumulative)**; **30,230 + 14 = 30,244 = `rk`**. Record SHA-256
`2463a3dd`; canary and protected regions matched. The first audit run stopped
on a padded-SHNGROOT hash mismatch: the single 9.45 GB read returned three
different hashes, while the local root image and the 16x59 MB device
sub-chunks matched. The audit now verifies the area in 64 MiB chunks against
the local image; all 141 chunks matched, so the earlier mismatch was a
large-read truncation in TWRP/adb, not a device write.

Image `q4` (`d87d37fc`, payload `3914012b`, kernel `126ab462`) is the
reader-priority measurement image. RamBlock `75bfb2a` makes every write
acquisition, at request entry and at each per-page relock, defer while
readers are queued (bounded at 8 ms); the q1 header adds `wdf`/`wdt`. Same
DDR52 + ADMA, verify off, 10x30 s ring. It passed 29/29 preflight against the
exact-kernel audit `storage-abi-q4-final` (190/181) and was written once with
full readback at 100% battery; p69 `8d29e934`; the protected regions and both
vroots matched.

The q4 boot's header read `ddr=1 bw=6 clk=100000000 pm=3 ps=2 at=28695
ow=28696 aw=51 dw=29898 dx=0 rk=29910 lk=1 q1=1 rmx=30039 wmx=100452
rhm=139 wdf=1180 wdt=124`. Reads waited 25.75 s and writes 16.62 s; `lmr`
was 858 ms and `h100` 58. The polling admission cut `rhm` from 528 to 139 and
`lmr` from 1.214 s to 0.858 s, but the ≥100 ms tail persisted and 124 of
1,180 deferrals hit the 8 ms bound.

The read-only TWRP audit (95% battery) found **365,107 pages (+12)**, all
two-copy, 0 single-copy, 0 bad CRCs, 0 regressed or missing, and **+29,898
advances (878,320 cumulative)**; **29,898 + 12 = 29,910 = `rk`**. Record
SHA-256 `3ddd4f6d`; canary, the chunked SHNGROOT and all protected regions
matched. This first q4 uses a 1 ms polling admission loop, not the planned
`IOLockSleep` turnstile; host admission tests are still pending.

Image `q5` (`662951c0`, payload `91ccfee0`, kernel `c48b4640`) is the
reader-drain measurement. RamBlock `8347a70` replaces the polling with an
admission lock: a writer sleeps until queued readers drain, the last reader
wakes it, bounded at 50 ms. Same q1 ring; 29/29 preflight against
`storage-abi-q5-final` (190/181) and was written once with full readback at
97% battery; p69 `2a5832dd`; the protected regions and both vroots matched.

The q5 boot's header read `ddr=1 bw=6 clk=100000000 pm=3 ps=2 at=29738
ow=29740 aw=51 dw=30568 dx=0 rk=32246 lk=1 q1=1 rmx=24402 wmx=234188
rhm=47 wdf=1767 wdt=15`. Reads waited 18.69 s and writes 29.47 s; `lmr` was
1.085 s and `h100` 31. The admission sleep cut `h100` from 58 to 31 and `rhm`
from 139 to 47, but the longest read wait rose from 858 ms to 1.085 s and the
longest write wait from 580 ms to 1.683 s. It is an improvement in the number
of long stalls, not yet the UI fix.

The q5 audit (80% battery) found **366,785 pages (+1,678)**, all two-copy,
0 single-copy, 0 bad CRCs, 0 regressed or missing, and **+30,568 advances
(908,888 cumulative)**; **30,568 + 1,678 = 32,246 = `rk`**. Record SHA-256
`a01a4769`; the chunked SHNGROOT, canary and all protected regions matched.

Image `q6` (`3b3d2d94`, kernel `e08e9c17`, p69 `e43283a5`) is the fair-gate
measurement. RamBlock `c9e0d21` replaces every gate acquisition with FairGate:
release chooses the next owner (readers first, a writer after four reader
grants) and hands the gate over directly, so an arrival cannot steal a pending
turn. The q2–q5 sleep/poll/admission code is removed. The q1 header adds
`wh100` (write holds ≥100 ms), `rsc` (reader-streak hits), `glw` (lost
wakeups) and the reader/writer queue maxima. It passed 29/29 preflight against
the exact-kernel audit `storage-abi-q6-final` (190/181) and was written once
with full readback at 94% battery; p69 `e43283a5`; the protected regions and
both vroots matched.

The q6 boot's header read `ddr=1 bw=6 clk=100000000 dw=wbk=25648 dx=0
rk=29684 lk=1 rmx=23800 wmx=349500 rhm=5 wh100=6 rsc=118 glw=0 qrm=5 qwm=6`.
Reads waited 13.0 s in total (mean 0.79 ms, q5 1.12 ms) and writes 17.6 s;
`lmr` was 206 ms, `h100` 6, `h10` 49 and `h1` 2,948; `lmw` was 210 ms. The
longest read wait fell from q5's 1.085 s and the handoff maximum from 47 to
5, and the 6 reads that still waited ≥100 ms matched the 6 write holds
≥100 ms (worst 350 ms). The owner reported the stalls as distinct freezes and
"a little better"; one boot, and this boot wrote 4,036 new pages against about
12 normally, so the comparison is indicative.

The q6 audit (98% battery) found **370,821 pages (+4,036)**, all two-copy,
0 single-copy, 0 bad CRCs, 0 regressed or missing, and **+25,648 advances
(934,536 cumulative)**; **25,648 + 4,036 = 29,684 = `rk`**. Record SHA-256
`50bcade5`; the chunked SHNGROOT, canary and all protected regions matched.

Image `p8` is the finalized persistent-store build for this PR: the q6 kernel
(`e08e9c17`, fair gate, DDR52 + ADMA) with verify off and no timing ring, so it
carries no stats screen. Payload `a932be7d`, BOOT `c35fad96`, built from the
public UniXNU and RamBlock pins (RamBlock moved to `33ed000`, a tests-only
re-pin that reproduces kernel `e08e9c17`); it passed 29/29 preflight
against the exact-kernel audit `storage-abi-q6-final` (190/181). It was then
written once to BOOT only with full readback at 100% battery: post-write p69
`cee06047`, with the tail and every protected region unchanged. The owner
booted it; the read-only audit at 98% battery found **373,347 pages
(+2,526)**, all two-copy, 0 single-copy, 0 bad CRCs, 0 regressed or missing,
and **965,610 cumulative sequence advances (+31,074)**. Record SHA-256
`bd7c0f72`; p69, the chunked SHNGROOT, the canary and every protected region
matched. The image has no timing ring, so there is no `rk` to check. The exact build recipe is in `docs/building.md` §6a. The kernel
is the one q6 booted and audited; only the boot arguments differ.

The canonical release image replaces that diagnostic build: `scripts/package.sh`
(UniXNU `24593a9`, RamBlock `33ed000`, Mu-Silicium `4a6084d`) produced kernel
`e08e9c17`, payload `3fb1d284` and BOOT `9703bb6a` (85,696,512 bytes) with the
same p8 arguments, passed 34/34 release preflight and was written once to BOOT
(p69 `9ceca7e7`). The owner booted it and used iPadOS normally. The read-only
audit at 99% battery found **375,967 pages (+2,620)**, all two-copy, 0
single-copy, 0 bad CRCs, 0 regressed or missing, and **992,366 cumulative
sequence advances (+26,756)**. Record SHA-256 `94a99019`; p69, the chunked
SHNGROOT, the canary and every protected region matched. This is the image that
meets the one-command release requirement.

Discard, partition switching and write-back remain out of scope. The one-time
TWRP recovery install was separately approved.

## Log window

`gta4l-log=1` keeps the full XNU `msgbuf` (`dmesg`) on media without touching
`SHNGROOT`, `SHNGDATA` or any Samsung partition. The window is the last
**4096 4 KiB blocks (16 MiB)** of `userdata`, inside the Data store's 1024 MiB
tail reserve and above every block the store can name. The store plan always
ends at `usable_blocks - reserve_blocks`, so the two regions cannot overlap;
`Gta4lLogRing.c` refuses any window that leaves the reserve, reaches the
padded root image or crosses the partition end.

| Block | Purpose |
| --- | --- |
| 0, 1 | Header slots, alternating by generation, each with a CRC32 |
| 2..4095 | Data blocks: 32-byte header, 4064 payload bytes, CRC32 |

Header slot (little-endian, `G4LH` magic):

| Offset | Field |
| --- | --- |
| `0x00` | `u32` magic `0x484C3447` (`G4LH`) |
| `0x04` | `u16` version `1` |
| `0x06` | `u16` header bytes `64` |
| `0x08` | `u32` generation |
| `0x10` | `u64` window first LBA |
| `0x18` | `u32` window blocks `4096` |
| `0x1C` | `u32` data blocks `4094` |
| `0x20` | `u32` sequence hint (currently `0`) |
| `0x24` | `u32` block bytes `4096` |
| `0x28` | `u32` payload bytes `4064` |
| `0x3C` | `u32` CRC32 over `0x00..0x3B` |

Data block (little-endian, `G4LB` magic):

| Offset | Field |
| --- | --- |
| `0x00` | `u32` magic `0x424C3447` (`G4LB`) |
| `0x04` | `u16` version `1` |
| `0x06` | `u16` header bytes `32` |
| `0x08` | `u32` generation |
| `0x0C` | `u32` sequence |
| `0x10` | `u32` `msgbuf` offset of the first payload byte |
| `0x14` | `u16` payload bytes |
| `0x16` | `u16` flags |
| `0x18` | `u32` CRC32 over the payload |
| `0x20` | payload bytes |

A boot reads both header slots, picks the newest valid generation and writes
the next one to the other slot. Data blocks carry that generation, a
monotonic sequence number, the `msgbuf` offset of their first byte and a
CRC32. The writer starts at the first retained text byte, flushes only new
bytes every second through the same gate-protected ADMA2 4 KiB slot path as
the Data store, and keeps its own failure latch: a log write failure never
closes the Data store. The copy always runs forward from the last read
position, so it keeps the newest bytes ending at `msg_bufx`, never the oldest
prefix. If the producer writes more than one `msgbuf` between ticks, the
start of that burst is already overwritten; the copy stays in order but the
writer cannot flag the loss without a producer-side counter. A
`gta4l-deadline=` boot therefore keeps the log complete up to the last second
before the panic; the panic line itself stays screen-only because media I/O
in panic context is not qualified.

A cache-enabled card or a failing GPT check refuses the window, matching the
store's media contract. `userdata` is found at boot by its GPT name, so the
same kernel serves the SM-T505N (`userdata` at LBA `0xe7fc00`) and the
SM-T500 (`0xe74000`) and larger eMMC parts. The check requires both GPT
copies to agree, exactly one partition named `userdata`, whole-sector
bounds, and the partition ending on the GPT's last usable sector; anything
else fails closed instead of writing at a guessed LBA. The `GTA4L-LOG:`
lines in the log report the generation, slot, first LBA and every failure.

`gta4l-emmc-gpt=1` together with `gta4l-emmc-windows=1` stops right after
that check and panics with
`GTA4L-EMMC GPT: userdata=<first>+<blocks> valid=<0|1> st=<step>`. It reads
only the disk, so a wiped or Android `userdata` is enough to qualify a new
model; the panic screen carries the discovered bounds.

Read it from TWRP (read-only; the script verifies `gta4l` and `*gta4lunix`,
unmounts Data, dd's the window to `/tmp` and pulls it):

```sh
scripts/pull-gta4l-log.sh --out out/logs/$(date -u +%Y%m%dT%H%M%SZ)
```

The decoder writes `log.log` (text, in sequence order) and `log.json`
(generation, block and byte counts, holes, torn blocks, any truncation flag)
next to `log.bin`, and prints the window SHA-256. A blank window or a missing valid
header is an error, never an empty success.

Captured windows live under `out/logs/<UTC>/` (`out/` is ignored, so raw
`dmesg` stays out of the tree): `log.bin`, `log.sha256`, `log.log` and
`log.json`. The first diagnostic boot is
`out/logs/2026-12-07-first-boot/`, window SHA-256
`9ca3e1e676f7178b42cfa0548a751e0188eac3c4911c11c23a095148f2667365`,
generation 1, 212 blocks.

The `userdata`-by-GPT discovery boot is
`out/logs/2026-12-07-gpt-userdata/`, window SHA-256
`34ef9b10e4a44565bb5317ae29b6bb37e805e4d3ce08cedd940f6f002297085f`,
generation 2, 183 blocks. It logged
`GTA4L-EMMC GPT: userdata=15203328+45867999 slots=84 used=80`, so the driver
read the live table instead of a compiled-in LBA, and the window plan landed
on the same last 4096 full blocks.

The captured text starts at XNU's first line (`vm_cache_geometry_colors`,
`kprintf initialized`, `initialize_screen`); the first timestamp, `25.969`,
counts UEFI and DarwinBoot time before the kernel started, not missing kernel
log. XNU's 128 KiB `msgbuf` still bounds how much text the window can hold
between two reads, which is why the writer ticks every second; a burst larger
than one `msgbuf` inside a tick can lose the start of that burst without a
flag.

The release payload does not set `gta4l-log=1`; add it with `--kernel-arg` to
one diagnostic payload build when a boot needs a persistent log:

```sh
--kernel-arg=gta4l-log=1 --kernel-arg=gta4l-deadline=480
```
 The first
diagnostic boot (kernel `6584abf1`, BOOT `1a34e7e6`) wrote 233,528 bytes of
`dmesg` from 25.9 s to 513.0 s, no holes or torn blocks; the decoder, the
manifest, both vroots and every protected partition matched afterwards.

## TWRP APFS access

The APFS OS and SystemOS mounts are **exclusive to our gta4lunix TWRP
image**; stock or upstream TWRP does not expose the UniXNU containers. Android
`/data` support remains in the same image; do not overwrite UniXNU userdata
without a backup.

When userdata starts with `SHNGROOT`, the image offers two read-only mounts:

| Volume | Offset | Volume id |
| --- | --- | --- |
| APFS OS | `0x104400` | 0 |
| APFS SystemOS | `0x16a600000` | 0 |

Mount them from the GUI (Mount → APFS OS / APFS SystemOS) or directly:

```sh
apfs-fuse -o ro -s 0x16a600000 -v 0 \
  /dev/block/bootdevice/by-name/userdata /mnt/systemos
umount /mnt/systemos
```

Both are read-only: do not write, wipe or format. The SHNGDATA store is not
exposed, so Data logs, preferences and the saved canvas still need the seed
plus page-overlay reconstruction. `ro.twrp.version` should read
`3.7.1_12-gta4lunix`; if it still reads `3.7.1_12-gta4l`, only the ID-only
rebuild has not been flashed and the APFS support is already in the running
image. The mounts are for stock-file verification, not runtime logs.

### SHNGROOT layout (device-verified)

A read-only manifest read in the same TWRP session (2026-12-06) found magic
`SHNGROOT`, version 2, root-image size `0x2339e5000` (9,455,947,776 bytes).
Entries start at `0x18` and are `0x80` bytes each:

| Record | Offset |
| --- | --- |
| OS window | `0x100000` |
| SystemOS window | `0x16a600000` |
| OS.vroot / SystemOS.vroot | follow the two windows |

| Volume | UUID | Role | Label | FileVault | Sealed |
| --- | --- | --- | --- | --- | --- |
| OS | `04769D26-2CA0-4825-B443-E2E5F88300F2` | System | `DawnUpdate21H461.J120J121J207J208OS` | No | No |
| SystemOS | `8846FE78-2910-4297-AF97-D59BB6F8FC16` | No specific role | `DawnUpdate21H461.J120J121J207J208SystemCryptex` | No | Yes |

The UUIDs match `board.toml` `root_match_volume_uuid`, the window-policy
constants and the read-only probe's expected identities. No offset, UUID,
label, role, sealing or encryption state has changed. OS and SystemOS both
mounted read-only, listed `private-dir/` and `root/`, and unmounted cleanly.
No write, wipe or format was performed.

## Tests

- `scripts/test-gta4l-emmc-block.py`: block policy, adapter and request
  simulators with mutation controls (slow).
- `scripts/sim-gta4l-emmc/`, `scripts/sim-gta4l-emmc-probe/`,
  `scripts/sim-gta4l-emmc-block/`: fake controller and card harnesses used by
  the tests.
- `scripts/test-gta4l-storage-abi.py`: storage-ABI audit and bindings.

The bring-up records (stages B, D, H, N and S5, with every hardware result)
are in `docs/emmc-driver.md` in the maintainer-local, unpublished tag
`archive/bringup-history-20261129`.

## See also

- [ios-on-switch-storage-reference.md](ios-on-switch-storage-reference.md):
  host-agnostic ADMA2, write-fence and small-read patterns from a Tegra SD
  port; reference only, no code reuse.
