// SPDX-License-Identifier: BSD-2-Clause-Patent
// gta4l Adreno 610 rung 6 (gta4l-gpu=6): the powered A610 under NativeAdreno, the kernel driver of NativeMetal.
//
// Gta4lGpuBringup.c has run G1 and the verified G2 power-up and read the pinned SQE. This file then follows the GMU-less a6xx
// sequence of xVanTuring/UniXNU-tb128fu a9c3863 package/GpuProbe.cpp stage 7 (Lenovo TB128FU, A610 v2; BSD-2-Clause-Patent):
//
//   1. NativeAdrenoGpuContextBringup claims adreno_smmu context bank 0 and stream-map slots 0/1 for SIDs 0/1 (the stock
//      kgsl_smmu iommus <0 1>: SID 0, mask 1) with ArmSmmu4K, and maps its five kernel buffers (SQE, ring, memptrs, power-up
//      list, scratch). CB0's ACTLR loses CPRE (MMU-500 errata 841119/826419) and the bank is invalidated.
//   2. The SQE goes into NativeAdreno's buffer. gta4l's own verified hw_init step program runs, then the UCHE GMEM window moves
//      to 16 MiB: NativeAdreno's SQE buffer sits at IOVA 0x100000, where Linux puts GMEM.
//   3. NativeAdrenoRing attaches ring 0 (A6XX forms: NO_UPDATE, CACHE_FLUSH_TS fences) and NativeAdrenoCpInit runs the
//      generation-6 CP_ME_INIT. A CP_MEM_WRITE into the scratch page is read back.
//   4. The ZAP shader is authenticated through TZ PAS 13 as in G3, then CP_SET_SECURE_MODE(0) goes through the ring.
//   5. NativeAdrenoSubmit and the CP always-on timer attach, and native_adreno_publish publishes the device.
//   6. Two user-client self-test rounds use the write-combined CPU views, submit three CP_MEM_WRITEs, wait and read back.
//      The second round also submits the NativeMetal A610 fill/copy packet sequence across two IBs behind one fence.
//
// After the secure exit the GPU interrupt (stock kgsl_3d0_irq: SPI 177, level high, INTID 209) is attached through ArmCpu
// (gta4l-gpu-irq=0 leaves fences polled), and fence waits sleep until the next GPU interrupt or 100 us. The staged AGXAccelerator in this archive is not registered here: Metal discovery
// gets it once the NativeMetal bundle exists.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoCpInit.h"
#include "NativeAdrenoIrq.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoMemory.h"
#include "AdrenoPM4.h"
#include "Gta4lGpuNative.h"
#include "Gta4lGpuPresent.h"
#include "Gta4lGpuCs.h"
#include "Gta4lGpuZoom.h"
#include "Gta4lGpuWork.h"
extern "C" {
#include "Gta4lGpuCore.h"
#include "Gta4lGpuHw.h"
}

extern "C" {

void gta4l_log_flush_now(void);
void native_adreno_set_restart(NativeAdrenoRestart restart, void *cookie);
void native_adreno_submit_will_kick(void);
void native_adreno_gpu_interrupt(uint32_t status);
extern volatile uint32_t native_adreno_recovery[8];
// NativeAdrenoPublish.cpp's CP table switch inputs and proof: [0] aperture asked, [1] its x0, [2] checkCpSwitch, [3] table mode;
// checkCpSwitch's steps; the bank's image before/after the proof switch and a fault it left.
extern volatile uint32_t native_adreno_cp_aperture[4], native_adreno_cp_check[6], native_adreno_cp_image[22],
    native_adreno_table_switches[8];
IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *, const NativeAdrenoRingClock *,
                               const NativeAdrenoTimer *, const NativeAdrenoAbiDeviceInfo *, uint32_t, uint32_t);
IOService *native_adreno_published_service();
extern volatile uint32_t native_adreno_smmu_coherent_walk, native_adreno_wc_enabled, native_adreno_io_coherent,
    native_adreno_wc_clean_on_alloc;
// NativeAdrenoVm's uncached physical reader (sampleWord, peekWords); unset, a client BO's words cannot be read at all.
extern int (*native_adreno_dram_read32)(uint64_t, uint32_t *);
unsigned int ml_phys_read_word(vm_offset_t paddr);
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback,
                           uint64_t *router);
boolean_t ml_get_interrupts_enabled(void);
boolean_t ml_set_interrupts_enabled(boolean_t enable);
boolean_t ml_at_interrupt_context(void);
int get_preemption_level(void);
// gta4l-a6xx-gen6.patch (NativeAdrenoPublish.cpp): a kernel connection imports a kernel IOMemoryDescriptor as a BO.
IOReturn native_adreno_kernel_import(IOUserClient *, IOMemoryDescriptor *, uint64_t, uint32_t, uint64_t *);
}

// Board services NativeAdreno references for sheng's GOP hand-off and boot-log export. gta4l links neither, so these weak
// fallbacks refuse; a kernel that does link them keeps their real definitions.
extern "C" __attribute__((weak)) IOReturn native_gop_handoff_call(uint32_t, task_t, const void *, size_t, void *, size_t)
{
    return kIOReturnUnsupported;
}
extern "C" __attribute__((weak)) IOMemoryDescriptor *native_gop_handoff_memory(void) {return nullptr;}
extern "C" __attribute__((weak)) int boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t) {return -1;}
// Optional hooks Adreno740 main reaches through guarded weak imports (sheng's scheduler, its DCVS levels, its pmap reverse lookup
// and the gpupool device-pager close patch). A static kernel link must resolve every weak import, so these definitions behave as
// the hook being absent: no scheduler note, GPU level 0, no user mappings found, views left untracked.
extern "C" __attribute__((weak)) void sheng_sched_note_gpu_client_thread(void) {}
extern "C" __attribute__((weak)) void thread_soft_bind_cluster_type(thread_t, char);
extern "C" __attribute__((weak)) volatile uint32_t native_gpu_dcvs[15] = {};
extern "C" __attribute__((weak)) unsigned int native_pmap_user_mappings(ppnum_t, void **, uint64_t *, char *) {return 0;}
extern "C" __attribute__((weak)) kern_return_t iokit_physical_descriptor_close_notify(IOMemoryDescriptor *, void (*)(void *),
                                                                                       void *)
{
    return KERN_NOT_SUPPORTED;
}
// ArmCpu's per-SPI GICv3 routing (patches/components/ArmCpu/gta4l-spi-route.patch). An ArmCpu without it refuses, and every
// SPI stays on the boot CPU.
extern "C" __attribute__((weak)) IOReturn armcpu_spi_route(uint32_t, uint64_t, uint64_t *) {return kIOReturnUnsupported;}

#define GN_LOG(fmt, ...) do {kprintf("GTA4L-GPU g6 " fmt "\n", ##__VA_ARGS__); gta4l_log_flush_now();} while (0)

namespace {

// A6xx GPU registers (dword indices, kgsl a6xx_reg.h).
constexpr uint32_t kCpSqeCntl = 0x808, kCpSqeInstrBase = 0x830, kUcheGmemMin = 0xE0B, kUcheGmemMax = 0xE0D;
constexpr uint32_t kRbbmStatus = 0x210, kCpRbRptr = 0x806, kCpRbWptr = 0x807, kCpHwFault = 0x821, kCpIntStatus = 0x823;
constexpr uint32_t kRbbmInt0Status = 0x201, kRbbmIntClearCmd = 0x37, kRbbmInt0Mask = 0x38, kSecvidTrustCntl = 0xF400;
constexpr uint32_t kGpuIntid = 32 + 177, kRbbmSwResetCmd = 0x43;
// PM4 type-7 opcodes (adreno_pm4.xml).
constexpr uint32_t kCpMemWrite = 0x3d, kCpMemToMem = 0x73, kCpWaitMemWrites = 0x12, kCpSetSecureMode = 0x66;
constexpr uint32_t kCpMeInit = 0x48, kCpWaitRegMem = 0x3c;
constexpr uint32_t kFenceWaitUs = 200000;
constexpr uint32_t kSelfTestGuard = 0xdeadbeefu;

// Facts for NativeMetal: chip id as RBBM_CHIP_ID read on this tablet (G1), GMEM 128 KiB + 4 KiB (a6xx_catalog.c a610) at the
// 16 MiB window set below, the a6xx UCHE trap base, each client's own 4 GiB address space from GpuClientVaStart (msm
// ADRENO_VM_START; a6xx_catalog.c gives the A610 ADRENO_QUIRK_4GB_VA, so adreno_private_vm_size is 4 GiB, hence the 33
// input bits published below), and UBWC 1.0 with highest bank bit 14 as the stock DT and the G3 hw_init program it
// (swizzle 7, macrotile 0).
constexpr uint32_t kClientInputBits = 33;
const NativeAdrenoAbiDeviceInfo kDeviceInfo = {0x06010000u, 0x21000u, 0x1000000ull, 0x1fffffffff000ull, GpuClientVaStart,
                                               (UINT64_C(1) << kClientInputBits) - GpuClientVaStart, 14, 7, 0, 1,
                                               NativeAdrenoDeviceClientIova, 0};
constexpr unsigned kMappedBuffers = 5;   // SQE, ring, memptrs, power-up list, scratch: the ones this rung touches

struct Session {
    const gta4l_gpu_native_io *io;     // &ioCopy once started
    gta4l_gpu_native_io ioCopy;
    NativeAdrenoGmuContextReport report;
    NativeAdrenoGpuBuffer nb[GpuBufferCount];
    OSSharedPtr<IOMemoryMap> nmap[kMappedBuffers];
    volatile uint8_t *ncpu[kMappedBuffers];
};
Session gSession;

uint32_t gr(uint32_t dword)
{
    return *reinterpret_cast<volatile uint32_t *>(gSession.io->kgsl + 4u * dword);
}
void gw(uint32_t dword, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(gSession.io->kgsl + 4u * dword) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
void gw64(uint32_t dword, uint64_t value)
{
    gw(dword, uint32_t(value));
    gw(dword + 1, uint32_t(value >> 32));
}
uint32_t sr(uint32_t offset)
{
    return *reinterpret_cast<volatile uint32_t *>(gSession.io->smmu + offset);
}
void sw(uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(gSession.io->smmu + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

int naWrite(void *, uint32_t reg, uint32_t value)
{
    if (reg >= gSession.io->kgsl_bytes / 4) return 1;
    gw(reg, value);
    return 0;
}
int naRead(void *, uint32_t reg, uint32_t *value)
{
    if (reg >= gSession.io->kgsl_bytes / 4 || !value) return 1;
    *value = gr(reg);
    return 0;
}
int naBarrier(void *) {__asm__ volatile("dsb sy" ::: "memory"); return 0;}
// The kernel buffers are Normal non-cacheable for the GPU and write-combined for the CPU: ordering only.
int naPublish(void *, const volatile uint32_t *, size_t) {__asm__ volatile("dsb sy" ::: "memory"); return 0;}
int naAcquire(void *, volatile uint32_t *, size_t) {__asm__ volatile("dsb sy" ::: "memory"); return 0;}
uint64_t naNow(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}
// The GPU interrupt, as a6xx_irq: read RBBM_INT_0_STATUS and clear it through RBBM_INT_CLEAR_CMD first, so the level line
// drops before the EOI. A line with the same error status 100000 times in a row masks the GPU interrupts (the waiters then
// fall back to their 100 us timeout). From UniXNU-tb128fu GpuProbe.cpp gpuIrq.
volatile bool gIrqAttached;
volatile uint32_t gIrqCount, gIrqSeen, gIrqLast, gIrqRepeat, gIrqMasked;
uint32_t gIrqWake = 1;
void flipAsyncGpu();   // gta4l-fb-flip-async: arms a flip waiting for this fence (Display page flip, below)
void presentBackSettle();   // gta4l-fb-flip-back-wait=2: notes the pending copy-back retired before any recovery (below)
void gpuIrq(void *)
{
    const uint32_t status = gr(kRbbmInt0Status);
    if (status) gw(kRbbmIntClearCmd, status);
    gIrqRepeat = (status == gIrqLast && !(status & (1u << 20))) ? gIrqRepeat + 1 : 0;
    gIrqLast = status;
    gIrqSeen = gIrqSeen | status;
    gIrqCount = gIrqCount + 1;
    if (gIrqRepeat > 100000) {gw(kRbbmInt0Mask, 0); gIrqMasked = 1;}
    if (status) {
        flipAsyncGpu();
        presentBackSettle();
    }
    thread_wakeup(event_t(&gIrqCount));
    if (gIrqWake && status) native_adreno_gpu_interrupt(status);
}
volatile uint64_t gIdleSleeps, gIdleSpins;
// A waiter that may block sleeps until the next GPU interrupt or 100 us; before the line is attached, or where it may not
// block, it spins 20 us.
int naIdle(void *)
{
    if (gIrqAttached && ml_get_interrupts_enabled() && !ml_at_interrupt_context() && get_preemption_level() == 0) {
        assert_wait_timeout(event_t(&gIrqCount), THREAD_UNINT, 100, NSEC_PER_USEC);
        thread_block(THREAD_CONTINUE_NULL);
        gIdleSleeps = gIdleSleeps + 1;
    } else {
        IODelay(20);
        gIdleSpins = gIdleSpins + 1;
    }
    return 0;
}
volatile uint32_t gStep;
void naProgress(uint32_t step) {gStep = 90 + step;}

NativeAdrenoRing *gRing;
NativeAdrenoCpInit *gCpInit;
NativeAdrenoSubmit *gSubmit;
NativeAdrenoTimer *gTimer;
NativeAdrenoRingIo gRio;
NativeAdrenoRingCache gCache{nullptr, naPublish, naAcquire};
NativeAdrenoRingClock gClock{nullptr, naNow, naIdle};
NativeAdrenoTimeIo gTimerIo;

uint32_t smmuBank0()
{
    // IDR1: PAGESIZE (bit 31) and NUMPAGENDXB (bits 30:28): the context banks start after 2^(NUMPAGENDXB + 1) pages.
    const uint32_t id1 = sr(0x24);
    const uint32_t page = (id1 >> 31) ? 0x10000 : 0x1000;
    return page << (((id1 >> 28) & 7) + 1);
}

void cpState(const char *tag)
{
    GN_LOG("%s rbbm-status=%08x rptr=%u wptr=%u hw-fault=%08x cp-int=%08x int0=%08x cb0-fsr=%08x step=%u", tag,
           gr(kRbbmStatus), gr(kCpRbRptr), gr(kCpRbWptr), gr(kCpHwFault), gr(kCpIntStatus), gr(kRbbmInt0Status),
           sr(smmuBank0() + 0x58), gStep);
}

bool context()
{
    Session &s = gSession;
    // SMR 0/1 invalid and S2CR 0/1 fault, as arm_smmu_device_reset leaves unused slots, before ArmSmmu4K claims them.
    for (unsigned i = 0; i < 2; ++i) {sw(0x800 + 4 * i, 0); sw(0xc00 + 4 * i, 0x20000);}
    // adreno_smmu on SM6115 has no dma-coherent walks (outer non-cacheable walks; table pages cleaned to PoC), and the
    // A610 is not IO-coherent (adreno-gpulist.h gives it no ADRENO_IOCOHERENT): BOs stay write-combined for the CPU and
    // non-cacheable for the GPU. Adreno740 main takes BOs from system memory; no board pool is added.
    native_adreno_smmu_coherent_walk = 0;
    native_adreno_io_coherent = 0;
    native_adreno_wc_enabled = 1;
    // Write-combined BO pages are written back once at allocation (gpu11: a CPU-written IB read stale once).
    native_adreno_wc_clean_on_alloc = 1;
    // A client BO's pages take the write-combined attribute, the physical aperture's alias included, so a physical read
    // returns what DRAM holds: the word the CP fetches (gpu23: the submit note could not read a client IB otherwise).
    native_adreno_dram_read32 = [](uint64_t pa, uint32_t *value) -> int {
        if (!value || (pa & 3)) return 1;
        *value = ml_phys_read_word(static_cast<vm_offset_t>(pa));
        return 0;
    };
    const IOReturn ctx = NativeAdrenoGpuContextBringup(s.io->smmu, s.io->smmu_bytes, 0, 2, 0, 0, 1, 1, naProgress, &s.report);
    const NativeAdrenoGmuContextReport &q = s.report;
    GN_LOG("context status=0x%x step=%u/%x oas=%u ias=%u sctlr=%08x cbar=%08x smr=%08x s2cr=%08x", ctx, q.step, q.status,
           q.output_bits, NativeAdrenoGpuContextInputBits(), q.sctlr, q.cbar, q.smr, q.s2cr);
    if (ctx) return false;
    const uint32_t bank0 = smmuBank0();
    const uint32_t actlr = sr(bank0 + 0x4);
    sw(bank0 + 0x4, actlr & ~2u);           // ACTLR.CPRE off
    sw(bank0 + 0x618, 0);                   // TLBIALL
    sw(bank0 + 0x7f0, 0);                   // TLBSYNC
    unsigned waited = 0;
    while ((sr(bank0 + 0x7f4) & 1) && waited++ < 1000) IODelay(1);
    GN_LOG("cb0 bank=0x%x actlr=%08x->%08x tlbsync=%u", bank0, actlr, sr(bank0 + 0x4), waited);
    return waited < 1000;
}

bool cp()
{
    Session &s = gSession;
    if (NativeAdrenoGpuContextBuffers(s.nb)) {GN_LOG("buffers=0"); return false;}
    for (unsigned i = 0; i < kMappedBuffers; ++i) {
        IODeviceMemory *m = IODeviceMemory::withRange(s.nb[i].physical, s.nb[i].bytes);
        if (m) {
            s.nmap[i] = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
            m->release();
        }
        if (!s.nmap[i]) {GN_LOG("buffer %u map=0", i); return false;}
        s.ncpu[i] = reinterpret_cast<volatile uint8_t *>(s.nmap[i]->getVirtualAddress());
        GN_LOG("buffer %u iova=0x%llx bytes=0x%llx", i, s.nb[i].iova, s.nb[i].bytes);
    }
    // The SQE without its first dword (adreno_fw_create_bo), read back.
    const uint32_t sqeBytes = s.io->sqe_bytes - 4;
    if (s.io->sqe_bytes < 8 || sqeBytes > s.nb[0].bytes) {GN_LOG("sqe bytes=%u", s.io->sqe_bytes); return false;}
    for (uint32_t i = 0; i < sqeBytes; ++i) s.ncpu[0][i] = s.io->sqe[4 + i];
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < sqeBytes; ++i) {
        if (s.ncpu[0][i] != s.io->sqe[4 + i]) {GN_LOG("sqe readback mismatch at %u", i); return false;}
    }
    if (!s.io->hwinit()) {GN_LOG("hwinit=0"); return false;}
    gw64(kUcheGmemMin, kDeviceInfo.gmem_base);
    gw64(kUcheGmemMax, kDeviceInfo.gmem_base + kDeviceInfo.gmem_bytes - 1);
    gw64(kCpSqeInstrBase, s.nb[0].iova);    // before CP_SQE_CNTL
    gRio = NativeAdrenoRingIo{&s, naWrite, naRead, naBarrier, nullptr, nullptr};   // no GMU, no AHB fence
    gRing = new NativeAdrenoRing;
    gCpInit = new NativeAdrenoCpInit;
    if (!gRing || !gCpInit || gRing->setGeneration(6)) {GN_LOG("ring alloc=0"); return false;}
    const IOReturn attached = gRing->attach(&gRio, &gCache, const_cast<uint8_t *>(s.ncpu[1]), s.nb[1].bytes, s.nb[1].iova,
                                            const_cast<uint8_t *>(s.ncpu[2]), s.nb[2].bytes, s.nb[2].iova);
    if (attached) {GN_LOG("ring attach=0x%x", attached); return false;}
    // gpu-timeline=1 (default 0, profiling): the ring stamps the CP's always-on counter around every framed job
    // (NativeAdrenoRing's A6XX path waits for idle before each stamp), so NativeAdrenoSubmit::noteJobTime records the GPU's
    // own execution time (gpu96: this ring is gta4l's, not NativeAdrenoService's, and was never told).
    {
        uint32_t timeline = 0;
        if (PE_parse_boot_argn("gpu-timeline", &timeline, sizeof timeline) && timeline) {
            gRing->setTimeline(true);
            GN_LOG("ring timeline stamps on");
        }
    }
    gw(kCpSqeCntl, 1);
    NativeAdrenoCpInitConfig config{s.nb[0].iova, 0, 1};
    config.generation = 6;
    uint32_t fence = 0, seen = 0;
    const IOReturn init = gCpInit->run(&gRio, gRing, &config, &fence);
    const IOReturn waited = init ? init : gRing->wait(fence, &gClock, kFenceWaitUs, &seen);
    GN_LOG("me-init status=0x%x wait=0x%x fence=%u seen=%u", init, waited, fence, seen);
    if (waited) {cpState("me-init"); return false;}
    volatile uint32_t *scratch = reinterpret_cast<volatile uint32_t *>(s.ncpu[4]);
    scratch[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t words[4] = {};
    if (AdrenoPM4Type7(kCpMemWrite, 3, &words[0]) != AdrenoPM4Success) return false;
    words[1] = uint32_t(s.nb[4].iova); words[2] = uint32_t(s.nb[4].iova >> 32); words[3] = 0xA6100C0Du;
    if (gRing->submit(words, 4, &fence)) {GN_LOG("mem-write submit=0"); return false;}
    const IOReturn done = gRing->wait(fence, &gClock, kFenceWaitUs, &seen);
    GN_LOG("mem-write wait=0x%x scratch=%08x", done, scratch[0]);
    cpState("cp");
    return !done && scratch[0] == 0xA6100C0Du;
}

bool secure()
{
    const int zap = gSession.io->zap();
    if (zap == GTA4L_GPU_NATIVE_ZAP_UNSUPPORTED) {
        gw(kSecvidTrustCntl, 0);            // a6xx hw_init without a ZAP shader
        GN_LOG("secure-exit direct trust-cntl=%08x", gr(kSecvidTrustCntl));
        return true;
    }
    if (zap != GTA4L_GPU_NATIVE_ZAP_OK) {GN_LOG("zap=%d", zap); return false;}
    uint32_t words[2] = {}, fence = 0, seen = 0;
    if (AdrenoPM4Type7(kCpSetSecureMode, 1, &words[0]) != AdrenoPM4Success || gRing->submit(words, 2, &fence)) return false;
    const IOReturn done = gRing->wait(fence, &gClock, kFenceWaitUs, &seen);
    GN_LOG("secure-exit wait=0x%x", done);
    if (done) cpState("secure-exit");
    return !done;
}

// gta4l-irq-affinity=1 (default 0): the GPU (kgsl_3d0_irq, SPI 177, INTID 209) and MDSS (mdss_mdp, SPI 186, INTID 218)
// interrupts go to the first A73 (cpu@100, MPIDR 0x100, logical CPU 4) instead of the boot A53, so the fence and display
// wakeups of the present path start on the performance cluster. ArmCpu routes an SPI once that core runs and the SPI is
// attached (the GPU line just below; MDSS when display code attaches it). USB, Wi-Fi, eMMC and touch stay on the boot CPU.
uint32_t gIrqAffinity = 1;
void irqAffinity()
{
    constexpr uint32_t kMdssIntid = 32 + 186;
    constexpr uint64_t kA73Affinity = 0x100;
    (void)PE_parse_boot_argn("gta4l-irq-affinity", &gIrqAffinity, sizeof gIrqAffinity);
    if (gIrqAffinity != 1) return;
    uint64_t gpu = ~0ull, mdss = ~0ull;
    const IOReturn g = armcpu_spi_route(kGpuIntid, kA73Affinity, &gpu);
    const IOReturn m = armcpu_spi_route(kMdssIntid, kA73Affinity, &mdss);
    GN_LOG("irq affinity target=%llx gpu=0x%x router=%llx mdss=0x%x router=%llx", kA73Affinity, g, gpu, m, mdss);
}

// The secure-mode fence left CACHE_FLUSH_TS pending, so a working line fires as soon as it is enabled; one more fence
// (CP_NOP) must fire it again.
bool irq()
{
    irqAffinity();
    unsigned on = 1;
    PE_parse_boot_argn("gta4l-gpu-irq", &on, sizeof on);
    PE_parse_boot_argn("gta4l-gpu-irq-wake", &gIrqWake, sizeof gIrqWake);
    if (!on) {GN_LOG("irq off (polled fences)"); return true;}
    uint32_t readback = 0;
    uint64_t router = ~0ull;
    const IOReturn attached = armcpu_spi_attach(kGpuIntid, false, gpuIrq, nullptr, &readback, &router);
    gIrqAttached = attached == kIOReturnSuccess;
    IOSleep(20);
    const uint32_t first = gIrqCount;
    uint32_t nop = 0, fence = 0, seen = 0;
    const bool fenced = AdrenoPM4Type7(0x10, 0, &nop) == AdrenoPM4Success && !gRing->submit(&nop, 1, &fence) &&
                        !gRing->wait(fence, &gClock, kFenceWaitUs, &seen);
    IOSleep(20);
    GN_LOG("irq attach=0x%x readback=%x router=%llx count=%u->%u seen=%08x masked=%u fence=%d int0=%08x sleeps=%llu wake=%u",
           attached, readback, router, first, gIrqCount, gIrqSeen, gIrqMasked, fenced, gr(kRbbmInt0Status), gIdleSleeps,
           gIrqWake);
    // A failed attach leaves the polled waits; the device works either way.
    return fenced;
}

// gta4l-gpu-ttbr-cp=1 (default 0): the CP switches the GPU page table between clients (NativeAdrenoSubmit table mode 2) instead
// of the CPU waiting for the GPU to go idle and writing CB0's TTBR0 (mode 1; gpu95: 2143 such drains). The ring's A6XX switch
// is a6xx_set_pagetable()'s CP_SMMU_TABLE_UPDATE entry, which writes CB0 from the CP, so TrustZone must first open the bank's
// aperture to the CP (qcom_scm_set_gpu_smmu_aperture(0), as adreno_hw_init does). Only a successful call is recorded where
// NativeAdrenoPublish's tableMode() looks ([0] asked, [1] x0 0): then publish turns mode 2 on and proves it with checkCpSwitch
// (one CP switch to a fresh table, TTBR0 read back, the bank's other registers unchanged), falling back to mode 1 when the
// proof fails. A refused or unavailable call leaves mode 1. gCpAperture: 0 not asked, 1 granted, -1 unavailable, 2 refused.
int gCpAperture;
volatile uint32_t gCpApertureLost;   // restarts whose repeated aperture call failed
void cpAperture()
{
    uint32_t want = 1;
    (void)PE_parse_boot_argn("gta4l-gpu-ttbr-cp", &want, sizeof want);
    if (want != 1) return;
    if (!gSession.io->smmu_aperture) {GN_LOG("ttbr-cp aperture=none"); gCpAperture = -1; return;}
    uint32_t x0 = 0;
    const int r = gSession.io->smmu_aperture(&x0);
    gCpAperture = r == 1 ? 1 : r < 0 ? -1 : 2;
    if (gCpAperture == 1) {native_adreno_cp_aperture[1] = 0; native_adreno_cp_aperture[0] = 1;}
    GN_LOG("ttbr-cp aperture=%d x0=0x%x cb0-ttbr0=%08x%08x cb0-fsr=%08x", r, x0, sr(smmuBank0() + 0x24), sr(smmuBank0() + 0x20),
           sr(smmuBank0() + 0x58));
}
// After publish: the table mode in use and the proof switch's result (checkCpSwitch steps createVm, probeBuffer, submit, waitAll,
// readTtbr0; ffffffff not reached), the bank's FSR before and after, and the CP and CPU switch counters.
void cpApertureReport()
{
    if (!gCpAperture) return;
    GN_LOG("ttbr-cp mode=%u check=0x%x steps=%x/%x/%x/%x/%x fence=%u kit=%x/%x fsr=%08x/%08x far=%08x%08x fsynr0=%08x "
           "switches=%u/%u",
           native_adreno_cp_aperture[3], native_adreno_cp_aperture[2], native_adreno_cp_check[0], native_adreno_cp_check[1],
           native_adreno_cp_check[2], native_adreno_cp_check[3], native_adreno_cp_check[4], native_adreno_cp_check[5],
           native_adreno_cp_image[16], native_adreno_cp_image[17], native_adreno_cp_image[7], native_adreno_cp_image[15],
           native_adreno_cp_image[19], native_adreno_cp_image[18], native_adreno_cp_image[20], native_adreno_table_switches[0],
           native_adreno_table_switches[1]);
}

// GPU hang recovery: NativeAdrenoSubmit::recover calls this with the CP stopped on a hang, then replays what is left. The
// GMU-less a6xx_recover order: halt the SQE, quiesce GBIF (a6xx_bus_clear_pending_transactions with GX off), pulse the RBBM
// software reset (asserted at least 100 us, a6xx_gpu_sw_reset), then a6xx_hw_init again: the verified hw_init program, the
// UCHE GMEM window, the SQE base, the ring registers (NativeAdrenoRing::restart, fences at `completed`), CP_SQE_CNTL, the
// a6xx_cp_init CP_ME_INIT and, as adreno_zap_shader_load does after the first load, the ZAP resume through TZ and
// CP_SET_SECURE_MODE(0). The words go unfenced (the replayed jobs keep their fence numbers) and each waits for the CP to idle.
uint32_t gRestarts, gRestartFails;
IOReturn gpuRestart(void *, NativeAdrenoRing *ring, uint32_t completed)
{
    Session &s = gSession;
    native_adreno_submit_will_kick();   // gfx3d back at 320 MHz first
    gw(kCpSqeCntl, 3);
    const IOReturn halted = ring->busHalt(true, 1000);
    gw(kRbbmSwResetCmd, 1);
    (void)gr(kRbbmSwResetCmd);
    IODelay(100);
    gw(kRbbmSwResetCmd, 0);
    (void)gr(kRbbmSwResetCmd);
    IODelay(1);
    auto fail = [&](const char *step, IOReturn status) {
        ++gRestartFails;
        GN_LOG("restart %s=0x%x completed=%u halt=0x%x", step, status, completed, halted);
        cpState("restart");
        return status ? status : kIOReturnIOError;
    };
    if (!s.io->hwinit()) return fail("hwinit", kIOReturnIOError);
    // adreno_hw_init asks TZ for CB0's CP aperture on every hw_init: the replayed jobs' CP table switches need it again.
    if (gCpAperture == 1) {
        uint32_t x0 = 0;
        const int again = s.io->smmu_aperture(&x0);
        if (again != 1) {
            gCpApertureLost = gCpApertureLost + 1;
            GN_LOG("restart aperture=%d x0=0x%x mode=%u", again, x0, gSubmit ? gSubmit->tableMode() : 0);
            if (gSubmit && gSubmit->tableMode() == 2) return fail("aperture", kIOReturnNotPermitted);
        }
    }
    gw64(kUcheGmemMin, kDeviceInfo.gmem_base);
    gw64(kUcheGmemMax, kDeviceInfo.gmem_base + kDeviceInfo.gmem_bytes - 1);
    gw64(kCpSqeInstrBase, s.nb[0].iova);
    IOReturn status = ring->restart(completed);
    if (status) return fail("ring", status);
    gw(kCpSqeCntl, 1);
    uint32_t init[9] = {};
    if (AdrenoPM4Type7(kCpMeInit, 8, &init[0]) != AdrenoPM4Success) return fail("me-init-encode", kIOReturnInternalError);
    init[1] = 0x2f; init[2] = 3; init[3] = 0x20000000;
    status = ring->submitUnfenced(init, 9);
    if (!status) status = ring->idle(&gClock, kFenceWaitUs);
    if (status) return fail("me-init", status);
    const int zap = s.io->zap_resume ? s.io->zap_resume() : GTA4L_GPU_NATIVE_ZAP_UNSUPPORTED;
    uint32_t secure[2] = {};
    if (AdrenoPM4Type7(kCpSetSecureMode, 1, &secure[0]) != AdrenoPM4Success) return fail("secure-encode", kIOReturnInternalError);
    status = ring->submitUnfenced(secure, 2);
    if (!status) status = ring->idle(&gClock, kFenceWaitUs);
    if (status) {
        // Without a resumed ZAP the CP may refuse to leave secure mode: as hw_init does without one, trust everything.
        gw(kSecvidTrustCntl, 0);
        return fail("secure-exit", status);
    }
    ++gRestarts;
    GN_LOG("restart #%u completed=%u halt=0x%x zap=%d", gRestarts, completed, halted, zap);
    return kIOReturnSuccess;
}

bool publish()
{
    cpAperture();   // before native_adreno_publish picks the table mode
    NativeAdrenoVm *vm = NativeAdrenoGpuContextVm();
    gSubmit = new NativeAdrenoSubmit;
    gTimer = new NativeAdrenoTimer;
    if (!vm || !gSubmit || !gTimer) return false;
    const IOReturn attached = gSubmit->attach(vm, gRing);
    gTimerIo = NativeAdrenoTimeIo{&gSession, naRead};
    const IOReturn timer = gTimer->attach(&gTimerIo, NativeAdrenoTimeCp);
    const IOReturn published = attached ? attached :
        native_adreno_publish(vm, gSubmit, gRing, &gClock, timer ? nullptr : gTimer, &kDeviceInfo, kClientInputBits,
                              gSession.report.output_bits);
    GN_LOG("publish submit=0x%x timer=0x%x publish=0x%x service=%d", attached, timer, published,
           native_adreno_published_service() != nullptr);
    if (!attached && !published) native_adreno_set_restart(gpuRestart, nullptr);
    cpApertureReport();
    return !attached && !published;
}

// The user-client self test (UniXNU-tb128fu ucRound): newUserClient (a second open is refused while one is live), the
// external-method table, two BOs at client IOVAs with write-combined CPU views through BoCpuMap and clientMemoryForType, an IB
// of three CP_MEM_WRITEs submitted and waited for, the target read back, then clientClose. Returns the matching dwords (of 4).
struct Steps {uint32_t passed, total, first_error, first_step;};
IOReturn ucCall(IOUserClient *uc, uint32_t method, const void *in, void *out)
{
    IOExternalMethodArguments a{};
    a.version = kIOExternalMethodArgumentsCurrentVersion;
    a.selector = method;
    const size_t is = NativeAdrenoUserClient::inputSize(method), os = NativeAdrenoUserClient::outputSize(method);
    a.structureInput = is ? in : nullptr;
    a.structureInputSize = uint32_t(is);
    a.structureOutput = os ? out : nullptr;
    a.structureOutputSize = uint32_t(os);
    return uc->externalMethod(method, &a, nullptr, nullptr, nullptr);
}

IOReturn splitBlit(IOUserClient *uc, uint64_t ibHandle, uint64_t ibIova, uint64_t dataIova,
                  volatile uint32_t *ibWords, const volatile uint32_t *dataWords)
{
    // The packet sequence from NativeMetal's test_a610_cp_blit_segment_sync,
    // using this client's live IOVAs. Put the copy IB on its own aligned span.
    constexpr unsigned src = 16, dst = 32, copyOffset = 16;
    constexpr uint32_t value = 0x12345678u;
    const uint64_t srcVa = dataIova + src * sizeof(uint32_t);
    const uint64_t dstVa = dataIova + dst * sizeof(uint32_t);
    uint32_t fill[5] = {0, uint32_t(srcVa), uint32_t(srcVa >> 32), value, 0};
    uint32_t copy[7] = {0, 0, uint32_t(dstVa), uint32_t(dstVa >> 32),
                       uint32_t(srcVa), uint32_t(srcVa >> 32), 0};
    if (AdrenoPM4Type7(kCpMemWrite, 3, &fill[0]) != AdrenoPM4Success ||
        AdrenoPM4Type7(kCpWaitMemWrites, 0, &fill[4]) != AdrenoPM4Success ||
        AdrenoPM4Type7(kCpMemToMem, 5, &copy[0]) != AdrenoPM4Success) {
        GN_LOG("split-blit packet construction failed");
        return kIOReturnInternalError;
    }
    copy[6] = fill[4];
    for (unsigned i = 0; i < sizeof fill / sizeof fill[0]; ++i) ibWords[i] = fill[i];
    for (unsigned i = 0; i < sizeof copy / sizeof copy[0]; ++i) ibWords[copyOffset + i] = copy[i];
    __asm__ volatile("dsb sy" ::: "memory");

    NativeAdrenoAbiSubmit submit{};
    submit.buffer_count = 2;
    submit.buffers[0] = {ibHandle, ibIova, sizeof fill};
    submit.buffers[1] = {ibHandle, ibIova + copyOffset * sizeof(uint32_t), sizeof copy};
    NativeAdrenoAbiSubmitReply reply{};
    const uint32_t irqBefore = gIrqCount;
    IOReturn status = ucCall(uc, NativeAdrenoMethodSubmit, &submit, &reply);
    if (status) {
        GN_LOG("split-blit submit=0x%x", status);
        return status;
    }
    NativeAdrenoAbiWaitFence wait{reply.fence, uint64_t(kFenceWaitUs) * 1000};
    status = ucCall(uc, NativeAdrenoMethodWaitFence, &wait, nullptr);
    if (status) {
        GN_LOG("split-blit wait=0x%x fence=%llu irqs=%u->%u", status, reply.fence, irqBefore, gIrqCount);
        return status;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    const uint32_t actualSrc = dataWords[src], actualDst = dataWords[dst];
    const unsigned guards = (dataWords[src - 1] == kSelfTestGuard) + (dataWords[src + 1] == kSelfTestGuard) +
                            (dataWords[dst - 1] == kSelfTestGuard) + (dataWords[dst + 1] == kSelfTestGuard);
    const bool ok = actualSrc == value && actualDst == value && guards == 4;
    GN_LOG("split-blit ok=%d ibs=2 fence=%llu src=%08x dst=%08x guards=%u/4 irqs=%u->%u",
           ok, reply.fence, actualSrc, actualDst, guards, irqBefore, gIrqCount);
    return ok ? kIOReturnSuccess : kIOReturnError;
}

int ucRound(IOService *svc, Steps &n, bool checkSplitBlit, bool hangFirst = false)
{
    auto step = [&](IOReturn status) {
        const uint32_t at = n.total++;
        if (!status) ++n.passed;
        else if (!n.first_error) {n.first_error = uint32_t(status); n.first_step = at;}
        return !status;
    };
    constexpr UInt32 kPluginOpenType = 0x4147;   // NativeAdrenoPublish.cpp NativeAdrenoPluginOpenType
    IOUserClient *uc = nullptr;
    if (!step(svc->newUserClient(kernel_task, nullptr, kPluginOpenType, nullptr, &uc)) || !uc) return -1;
    // Adreno740 main gives each connection its own address space and admits several; the October fork refused a second one
    // with kIOReturnBusy. Either is accepted; a second connection is closed again.
    IOUserClient *second = nullptr;
    const IOReturn again = svc->newUserClient(kernel_task, nullptr, kPluginOpenType, nullptr, &second);
    step(again == kIOReturnSuccess || again == kIOReturnBusy ? kIOReturnSuccess : kIOReturnError);
    if (second) {second->clientClose(); second->release();}
    NativeAdrenoAbiParams params{};
    step(ucCall(uc, NativeAdrenoMethodQuery, nullptr, &params));
    NativeAdrenoAbiDeviceInfo info{};
    step(ucCall(uc, NativeAdrenoMethodGetDeviceInfo, nullptr, &info));
    step(info.chip_id == kDeviceInfo.chip_id && info.gmem_bytes == kDeviceInfo.gmem_bytes ? kIOReturnSuccess : kIOReturnError);
    NativeAdrenoAbiBoAlloc alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ib{}, tgt{};
    int matched = -1;
    IOMemoryDescriptor *desc[2] = {};
    IOMemoryMap *maps[2] = {};
    if (step(ucCall(uc, NativeAdrenoMethodBoAlloc, &alloc, &ib)) && step(ucCall(uc, NativeAdrenoMethodBoAlloc, &alloc, &tgt))) {
        const uint64_t ibIova = GpuClientVaStart + 0x4000, tgtIova = GpuClientVaStart + 0x5000;   // inside the client window
        NativeAdrenoAbiBoMap mapIb{ib.handle, ibIova, 1, 0, 2, 0}, mapTgt{tgt.handle, tgtIova, 3, 0, 2, 0};
        NativeAdrenoAbiBoMapReply r{};
        NativeAdrenoAbiBoCpuMap cmIb{ib.handle}, cmTgt{tgt.handle};
        NativeAdrenoAbiBoCpuMapReply crIb{}, crTgt{};
        if (step(ucCall(uc, NativeAdrenoMethodBoMap, &mapIb, &r)) && step(ucCall(uc, NativeAdrenoMethodBoMap, &mapTgt, &r)) &&
            step(ucCall(uc, NativeAdrenoMethodBoCpuMap, &cmIb, &crIb)) && step(ucCall(uc, NativeAdrenoMethodBoCpuMap, &cmTgt, &crTgt))) {
            IOOptionBits opt[2] = {};
            const uint32_t tokens[2] = {crIb.token, crTgt.token};
            bool mapped = true;
            for (int i = 0; i < 2; ++i) {
                const IOReturn status = uc->clientMemoryForType(tokens[i], &opt[i], &desc[i]);
                if (status || !desc[i]) {mapped = false; continue;}
                maps[i] = desc[i]->createMappingInTask(kernel_task, 0, opt[i]);
                if (!maps[i]) mapped = false;
            }
            IOMemoryDescriptor *none = nullptr;
            IOOptionBits o = 0;
            step(uc->clientMemoryForType(0, &o, &none) != kIOReturnSuccess && !none ? kIOReturnSuccess : kIOReturnError);
            step(mapped ? kIOReturnSuccess : kIOReturnNoMemory);
            if (mapped) {
                volatile uint32_t *iw = reinterpret_cast<volatile uint32_t *>(maps[0]->getVirtualAddress());
                volatile uint32_t *tw = reinterpret_cast<volatile uint32_t *>(maps[1]->getVirtualAddress());
                for (unsigned i = 0; i < 1024; ++i) tw[i] = kSelfTestGuard;
                const uint32_t values[3] = {0x0badc0deu, 0xfeed0001u, 0x600d0003u};
                uint32_t words[12];
                bool built = true;
                for (unsigned i = 0; i < 3; ++i) {
                    built = built && AdrenoPM4Type7(kCpMemWrite, 3, &words[i * 4]) == AdrenoPM4Success;
                    words[i * 4 + 1] = uint32_t(tgtIova + i * 4); words[i * 4 + 2] = uint32_t(tgtIova >> 32);
                    words[i * 4 + 3] = values[i];
                }
                for (unsigned i = 0; i < 12; ++i) iw[i] = words[i];
                if (hangFirst) {
                    // gta4l-gpu-hangtest: an IB whose CP_WAIT_REG_MEM polls a target word for a value it never takes (the
                    // word keeps its guard). The CP stops there; NativeAdreno's hang check sees no progress and recovers
                    // through gpuRestart, and the round's normal IB must then run.
                    uint32_t hang[7] = {};
                    const bool encoded = AdrenoPM4Type7(kCpWaitRegMem, 6, &hang[0]) == AdrenoPM4Success;
                    hang[1] = 3u | (1u << 4);   // WRITE_EQ, POLL_MEMORY
                    hang[2] = uint32_t(tgtIova + 512 * 4); hang[3] = uint32_t((tgtIova + 512 * 4) >> 32);
                    hang[4] = 0x600df00du; hang[5] = 0xffffffffu; hang[6] = 16;
                    for (unsigned i = 0; i < 7; ++i) iw[64 + i] = hang[i];
                    __asm__ volatile("dsb sy" ::: "memory");
                    NativeAdrenoAbiSubmit hs{};
                    hs.buffer_count = 1;
                    hs.buffers[0] = {ib.handle, ibIova + 64 * 4, sizeof hang};
                    NativeAdrenoAbiSubmitReply hr{};
                    const uint32_t before = native_adreno_recovery[0];
                    const IOReturn submitted = encoded ? ucCall(uc, NativeAdrenoMethodSubmit, &hs, &hr) : kIOReturnInternalError;
                    NativeAdrenoAbiWaitFence hw{hr.fence, 8000000000ull};
                    const IOReturn waited = submitted ? submitted : ucCall(uc, NativeAdrenoMethodWaitFence, &hw, nullptr);
                    GN_LOG("hangtest submit=0x%x fence=%llu wait=0x%x hangs=%u->%u restarts=%u fails=%u", submitted, hr.fence,
                           waited, before, native_adreno_recovery[0], gRestarts, gRestartFails);
                    step(native_adreno_recovery[0] != before && gRestarts ? kIOReturnSuccess : kIOReturnError);
                }
                __asm__ volatile("dsb sy" ::: "memory");
                NativeAdrenoAbiSubmit submit{};
                submit.buffer_count = 1;
                submit.buffers[0] = {ib.handle, ibIova, sizeof words};
                NativeAdrenoAbiSubmitReply sreply{};
                if (step(built ? kIOReturnSuccess : kIOReturnInternalError) &&
                    step(ucCall(uc, NativeAdrenoMethodSubmit, &submit, &sreply))) {
                    NativeAdrenoAbiWaitFence wait{sreply.fence, 200000000ull};
                    if (step(ucCall(uc, NativeAdrenoMethodWaitFence, &wait, nullptr))) {
                        __asm__ volatile("dsb sy" ::: "memory");
                        matched = (tw[0] == values[0]) + (tw[1] == values[1]) + (tw[2] == values[2]) + (tw[3] == kSelfTestGuard);
                    }
                }
                if (checkSplitBlit && matched == 4) step(splitBlit(uc, ib.handle, ibIova, tgtIova, iw, tw));
                NativeAdrenoAbiTimestamp ts{};
                step(ucCall(uc, NativeAdrenoMethodGetTimestamp, nullptr, &ts));
            }
        }
    }
    for (auto *m : maps) if (m) m->release();
    for (auto *d : desc) if (d) d->release();
    step(uc->clientClose());
    uc->release();
    return matched;
}

bool selfTest()
{
    IOService *svc = native_adreno_published_service();
    if (!svc) {GN_LOG("selftest service=0"); return false;}
    // gta4l-gpu-selftest-rounds=<n> (2..32, default 2): more rounds of the same open/allocate/map/submit/wait/close path to
    // measure an intermittent stale-IB failure (gpu11). Every round after the first also runs the two-IB split blit.
    unsigned rounds = 2;
    PE_parse_boot_argn("gta4l-gpu-selftest-rounds", &rounds, sizeof rounds);
    if (rounds < 2) rounds = 2;
    if (rounds > 32) rounds = 32;
    bool ok = true;
    unsigned failed = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        Steps n{};
        const int matched = ucRound(svc, n, round >= 1);
        const bool good = matched == 4 && n.passed == n.total;
        if (!good) ++failed;
        if (!good || round < 2 || round + 1 == rounds)
            GN_LOG("selftest round=%u matched=%d/4 steps=%u/%u first-error=0x%x at=%u irqs=%u sleeps=%llu spins=%llu", round + 1,
                   matched, n.passed, n.total, n.first_error, n.first_step, gIrqCount, gIdleSleeps, gIdleSpins);
        ok = ok && good;
        if (n.first_error == uint32_t(kIOReturnTimeout)) break;   // a hung GPU fails every later round the same way
    }
    GN_LOG("selftest rounds=%u failed=%u", rounds, failed);
    // gta4l-gpu-hangtest=1: one more round that hangs the CP first, then must complete its normal IB after the restart.
    unsigned hangtest = 0;
    PE_parse_boot_argn("gta4l-gpu-hangtest", &hangtest, sizeof hangtest);
    if (hangtest) {
        Steps n{};
        const int matched = ucRound(svc, n, true, true);
        const bool good = matched == 4 && n.passed == n.total;
        GN_LOG("hangtest round matched=%d/4 steps=%u/%u first-error=0x%x at=%u ok=%d", matched, n.passed, n.total,
               n.first_error, n.first_step, good);
        ok = ok && good;
    }
    cpState("selftest");
    return ok;
}

}   // namespace

// What userspace did with the device (NativeAdrenoPublish.cpp's diagnostic tables), logged by gta4l's monitor thread.
extern "C" {
struct Gta4lMetalDiagHead {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector,
        last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls,
        marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight,
        inflight_since_calls, forced_unmaps;
    char opener[3][17], reader[3][17], name_reader[17], starter[3][17], report[64], report2[64];
    uint32_t grants;
};
extern Gta4lMetalDiagHead native_adreno_metal_diag __asm__("_native_adreno_metal_diag");
struct Gta4lClientRecord {char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal;};
struct Gta4lClientText {char name[20]; char text[64];};
struct Gta4lAsker {char name[20]; uint32_t reads;};
// Both tables have native_adreno_client_rows rows (16 with gta4l-a6xx-gen6.patch; the symbol is new with it, so an image built
// against the 8-row tables fails to link instead of reading past them). [0] client lookups and [1] text lines no row had room for.
extern const uint32_t native_adreno_client_rows;
extern Gta4lClientRecord native_adreno_client_log[16];
extern Gta4lClientText native_adreno_client_text[16];
extern volatile uint32_t native_adreno_client_full[2];
extern Gta4lAsker native_adreno_metal_askers[12];
extern volatile uint32_t native_adreno_mount_fail[4];
extern char native_adreno_metal_rows[48][96];
// NativeAdreno's submission counters (NativeAdrenoSubmit.cpp, NativeAdrenoVm.cpp, NativeAdrenoPublish.cpp).
extern volatile uint32_t native_adreno_submit_ibs[4], native_adreno_global_fault[4], native_adreno_submit_rejection_count;
// Submissions NativeAdreno still reports to native_adreno_submit_note before their ring words reach the CP.
extern volatile uint32_t native_adreno_submit_note_budget;
// NativeAdreno's stall handling ([0] first-stage kicks, [4] bus drains), its stall samples ([25] count) and recover() trace.
extern volatile uint32_t native_adreno_unstick[15], native_adreno_stall_kick[26], native_adreno_recover_trace[4];
extern volatile uint64_t native_adreno_submit_us[8], native_adreno_wait_outer[5], native_adreno_fence_wake[8],
    native_adreno_retire_unlocked[4], native_adreno_maint_walk[8], native_adreno_maint_kind[8][3];
extern volatile uint32_t native_adreno_table_switches[8], native_adreno_scanout_waits[7], native_adreno_job_time[8],
    native_adreno_cp_aperture[4];
extern volatile uint64_t native_adreno_job_owner[2][4];   // jobs by submitter, [1] the render server (NativeAdrenoSubmit.h)
extern volatile uint64_t native_adreno_job_kernel[4] __attribute__((weak));   // optional 3rd bucket: kernel (owner == 0)
bool native_adreno_both_rings_fences(uint32_t *r0_sub, uint32_t *r0_hw, uint32_t *r1_sub, uint32_t *r1_hw);
bool native_adreno_ring_done_lockfree(uint32_t ring_done[2], uint32_t *recovery_epoch);
// gta4l-nm-work=1 (gpu188): NativeAdrenoPublish.cpp's 512-row Note ring (kind 1 rows: count, pid, 30 words).
extern volatile uint32_t *native_adreno_pass_log;
extern volatile uint32_t native_adreno_pass_count;
bool native_adreno_surface_fence(uint64_t phys0, uint64_t bytes, uint32_t *ring, uint32_t *fence,
                                 uint32_t *gen, uint32_t *hwDone) __attribute__((weak));
bool native_adreno_peek_cb_fault(uint32_t out[4]);   // the GPU context bank's latched fault, read only
// The boot-time GPU addon unpack and its /System/Library/Extensions union mount (patches/xnu/zzy-native-gpu-addon-mount.patch).
extern volatile int native_gpu_addon_stage, native_gpu_addon_status, native_gpu_addon_files, native_gpu_addon_written,
    native_gpu_addon_same, native_gpu_addon_failed, native_gpu_addon_error;
}

// One flushed line per client submission while the budget lasts, written before the CP sees it: if the submission hangs the
// bus and the watchdog resets the tablet (gpu21), the persistent log still names its fence, ring, IB count, first IB and the
// IB's first four words from DRAM, then the same words through the BO's kernel view (~0 where it has none).
// The GPU's power and clock state from gpucc and gcc (never the GPU's own registers): CX GDSC (GDS_HW_CTRL), GX GDSCR, PLL1
// MODE, the gfx3d, gpucc AHB and CXO branches, and gcc's GPU config-AHB, MEMNOC and BIMC branches. Bit 31 is PWR_ON for the
// GDSCs, LOCK_DET for the PLL and CLK_OFF for the branches.
static uint32_t ccRead(volatile uint8_t *base, uint32_t bytes, uint32_t offset)
{
    return base && offset + 4 <= bytes ? *reinterpret_cast<volatile uint32_t *>(base + offset) : 0xdeadu;
}
// Idle clock scaling (gta4l-gpu-idle-clock, default 1). The GPU runs at the universal 320 MHz point (no VDDCX vote) while it
// has work; 100 ms after the last submission, with both rings retired, gfx3d's RCG moves to XO (19.2 MHz) and PLL1, the
// GDSCs and the voltage stay as they are, so lowering the frequency needs no other change. NativeAdreno calls
// native_adreno_submit_will_kick before every submission reaches the CP; it raises the clock under the same lock, and the
// idle thread waits 100 ms after a kick, so a submission never starts at XO.
IOSimpleLock *gClockLock;
volatile bool gClockLow;
volatile uint64_t gLastKickUs;
volatile uint32_t gClockGen;   // bumped by every landed gfx3d switch (a measurement spanning one is discarded)
// Changed under gClockLock; the monitor reads them racily. raises counts every landed switch off XO (a kick, the thermal
// tick, a clock selection or a stale retry), drops every landed park on XO; fails counts refused switches, pend those
// refused before writing because an earlier UPDATE was still pending, kickmax the longest switch a kick made (us).
uint32_t gClockDrops, gClockRaises, gClockFails, gClockPend, gClockKickMaxUs;
// GPU load: of the idle thread's 20 ms samples, those that found a ring with unretired work (the monitor logs both totals).
volatile uint32_t gLoadSamples, gLoadBusy;
// Touch mode 5's motion windows (gpu96): gActivePhase is 0 in idle pauses, 1 during continuous motion (touchSwipe + first
// 250 ms post-swipe), and 2 in the settle tail (remaining 650 ms of the 900 ms post-swipe window). GPU load samples count
// whenever gActivePhase != 0; request/latch gap percentiles and refresh-count misses track phase 1 separately from phase 2.
volatile uint32_t gActivePhase, gLoadSamplesA, gLoadBusyA, gActiveGaps[1024], gActiveN, gActiveFrames;
volatile uint64_t gActivePrevUs;
volatile uint32_t gActiveTailGaps, gActiveTailMaxUs;
// DPU latch cadence, refresh-count histogram and input-to-latch latency (updated in flipAsyncFinish under gPresent.lock).
volatile uint32_t gActiveLatchGapsUs[1024], gActiveLatchN, gActiveLatches, gActiveNewSurfLatches;
volatile uint32_t gLatchRefreshHist[6], gActiveLatchMisses;
// Mode 5 only. Each missed IRQ belongs to one stage of the next latched flip.
constexpr unsigned kTickHistory = 16;
uint64_t gTickUs[kTickHistory];
volatile uint32_t gMissStage[GTA4L_WAIT_COUNT], gArmLate2ms, gArmLate5ms;
// gta4l-nm-work=1 (gpu188): phase-1 workload census attribution. Frames count phase-1 latches; class 0 is unknown/no note;
// classes 1..5 are gta4l_work_class. Miss counts sum to the existing stage totals including class 0.
uint32_t gWork;
volatile uint32_t gWorkFrames, gWorkMatched, gWorkTorn, gWorkMissing, gWorkExhausted, gWorkStale, gWorkDup,
    gWorkConflict, gWorkOvf, gWorkOvfEmit, gWorkOvfSat16, gWorkOvfSat8, gWorkOvfMidCap, gWorkAmbFrames;
volatile uint32_t gWorkCpValid, gWorkCpInvalid;
volatile uint32_t gWorkMidPasses, gWorkMidDraws, gWorkMidTargets, gWorkMidUnresolved, gWorkMidSampledGfx,
    gWorkMidSampledComp, gWorkMidPriv, gWorkMidExt, gWorkMidMaxW, gWorkMidMaxH, gWorkMidFlags,
    gWorkCandPasses, gWorkCandDraws, gWorkCandStrict, gWorkCandAmbig, gWorkCandSrcW, gWorkCandSrcH,
    gWorkCandDstW, gWorkCandDstH;
volatile uint64_t gWorkMidAreaSum, gWorkCandAreaSum, gWorkReuseChk, gWorkReuseHits, gWorkReuseMissSig,
    gWorkReuseMissGen, gWorkReuseRejExt, gWorkReuseRejLoad, gWorkReuseRejBody, gWorkReuseRejUntracked,
    gWorkReuseHitsDraws, gWorkReuseHitsKpx, gWorkReuseHitMid, gWorkReuseHitFull;
volatile uint32_t gWorkGestCpN[5];
volatile uint64_t gWorkGestCpUs[5];
volatile uint32_t gWorkClsFrames[GTA4L_WORK_CLASS_COUNT], gWorkClsMiss[GTA4L_WORK_CLASS_COUNT],
    gWorkClsLate2[GTA4L_WORK_CLASS_COUNT], gWorkClsLate5[GTA4L_WORK_CLASS_COUNT],
    gWorkClsArmed[GTA4L_WORK_CLASS_COUNT], gWorkClsCpN[GTA4L_WORK_CLASS_COUNT];
volatile uint64_t gWorkClsCpUs[GTA4L_WORK_CLASS_COUNT], gWorkClsArea[GTA4L_WORK_CLASS_COUNT],
    gWorkClsBlend[GTA4L_WORK_CLASS_COUNT];
volatile uint32_t gWorkClsCandFrames[GTA4L_WORK_CLASS_COUNT], gWorkClsCandMiss[GTA4L_WORK_CLASS_COUNT],
    gWorkClsCandCpN[GTA4L_WORK_CLASS_COUNT], gWorkClsInt[GTA4L_WORK_CLASS_COUNT],
    gWorkClsMulti[GTA4L_WORK_CLASS_COUNT], gWorkClsCandInt[GTA4L_WORK_CLASS_COUNT],
    gWorkClsCandMulti[GTA4L_WORK_CLASS_COUNT];
volatile uint64_t gWorkClsCandCpUs[GTA4L_WORK_CLASS_COUNT];
volatile uint32_t gWorkGestFrames[5], gWorkGestMatch[5], gWorkGestMiss[5][GTA4L_WORK_CLASS_COUNT],
    gWorkGestInt[5], gWorkGestMulti[5], gWorkGestCandInt[5], gWorkGestCandMulti[5],
    gWorkGestCandFrames[5], gWorkGestCandMiss[5], gWorkGestCandCpN[5];
volatile uint64_t gWorkGestCandCpUs[5];
volatile uint32_t gWorkCopySeq[3], gWorkCopyGap[3], gWorkCopyGapMiss[3];
volatile uint32_t gWorkCopySubFrames, gWorkCopySubMiss, gWorkCopySubAdjFrames, gWorkCopySubAdjMiss;
volatile uint32_t gWorkCopySwPend, gWorkCopyHwInc;
volatile uint32_t gWorkCopyOrder[5], gWorkCopyOrderMiss[5], gWorkCopyInv[6];
volatile uint32_t gWorkLastMatchedSeq, gWorkSeqEpoch;
// gta4l-nm-work=2 (gpu194): fence-correlated pass-profile sample join state. Bounded tables: 128 latch records
// awaiting an asynchronous profile Note and 32 sampled Notes awaiting their latch. No rendering effect.
#define GTA4L_WORK2_LATCH_MAX 128u
#define GTA4L_WORK2_SAMPLE_MAX 32u
#define GTA4L_WORK2_TTL 4u
#define GTA4L_WORK2_SAMPLE_STEP 2u
struct Work2Latch {
    uint64_t fence;
    uint32_t valid, loop, gesture, pattern, class_id, interval_us, missed, cp_us;
    uint32_t copy_cat, copy_gap, copy_blocked, arm_wait_us, latch_us, gen, seq;
    uint32_t sub_seq, expected;
};
struct Work2SampleWait {
    uint32_t valid, gen, seq;
    struct gta4l_work2_record rec;
};
#define GTA4L_WORK2_OCC_LOG_MAX 64u
struct Work2OccSample {
    uint32_t valid, loop, gesture, pattern, mode, missed, cp_us, interval_us;
    uint32_t occ_flags, ts_bad, align_bad;
    uint32_t top_ord, top_flags, top_us, top_save_kpx, top_region_kpx;
    uint32_t n_surv, n_geom, n_cand, n_opt, n_cov, n_union, n_cap;
    uint32_t save_kpx, save_opt_kpx, cover_kpx;
    uint32_t w_strict_us, w_opt_us;
    uint64_t fence;
};
struct Work2LoopStats {
    uint32_t samples, samples_seen, expected, seq_mismatch, late_samples, detail;
    uint32_t occ_valid, occ_bad, occ_fallback;
    uint32_t timing_bad, census_ovf, pattern_mismatch;
    uint32_t entry_trunc, draw_trunc, second_draw, d0_valid, d1_valid;
    uint32_t pat_samples[5], pat_detail[5], pat_occ_valid[5], pat_occ_bad[5], pat_occ_fallback[5];
    uint32_t pat_entry_trunc[5], pat_draw_trunc[5], pat_second[5], pat_d0_valid[5], pat_d1_valid[5];
    uint32_t pat_occ_flag[5][16];
    uint32_t pat_occ_why[5][16];
    uint64_t pat_occ_surv[5], pat_occ_geom[5], pat_occ_cand[5], pat_occ_opt[5], pat_occ_cov[5];
    uint64_t pat_occ_union[5], pat_occ_cap[5], pat_occ_save[5], pat_occ_save_opt[5], pat_occ_cover[5];
    uint64_t pat_occ_wstrict[5], pat_occ_wopt[5], pat_occ_tsbad[5], pat_occ_alignbad[5];
    uint32_t sel_counts[16];
    uint32_t mode_samples[4];
    uint64_t mode_body[4];
    uint32_t gest_samples[5], gest_samp_n[5];
    uint64_t gest_body[5], gest_samp_us[5];
    uint32_t gp_samples[5][5], gpm_samples[5][5][4], gp_miss[5][5][5];
    uint32_t gp_occ_valid[5][5], gp_occ_bad[5][5];
    uint64_t gp_occ_surv[5][5], gp_occ_geom[5][5], gp_occ_cand[5][5], gp_occ_opt[5][5];
    uint64_t gp_occ_save[5][5], gp_occ_save_opt[5][5], gp_occ_wstrict[5][5], gp_occ_wopt[5][5];
    uint64_t gp_body[5][5], gp_cp_n[5][5], gp_cp_us[5][5], gpm_body[5][5][4];
    uint64_t body_us, timed_us, full_us, mid_us, tail_us, slow_us, d0_us, d1_us, pair_tail_us;
    uint64_t pat_body[5], pat_timed[5], pat_full[5], pat_mid[5], pat_tail[5], pat_slow[5];
    uint64_t pat_d0[5], pat_d1[5], pat_pair_tail[5];
    uint64_t cp_all_n[5], cp_all_us[5], cp_samp_n[5], cp_samp_us[5];
    uint32_t occ_log_n, occ_log_drop;
    struct Work2OccSample occ_log[GTA4L_WORK2_OCC_LOG_MAX];
};
struct Work2LateEntry {
    uint32_t valid, origin, samples, detail, gest, pat, mode;
    uint64_t body_us, cp_us, d0_us, d1_us;
};
static Work2Latch gWork2Latches[GTA4L_WORK2_LATCH_MAX];
static Work2SampleWait gWork2Wait[GTA4L_WORK2_SAMPLE_MAX];
static Work2LoopStats gWork2Cur, gWork2LogCopy;
static Work2LateEntry gWork2Late[8], gWork2LogLate[8];
static IOSimpleLock *gWork2Lock;
static uint32_t gWork2ScanTotal, gWork2LastSeq, gWork2Gen, gWork2LoopNow;
static uint32_t gWork2Init, gWork2DropLatch, gWork2DropSample, gWork2Torn, gWork2Dup, gWork2Stale, gWork2ExpiredLatch, gWork2ExpiredSample, gWork2LateLogs;
static uint32_t gWork2RetryRow, gWork2RetryN, gWork2LatchSeq, gWork2EvictLatch, gWork2EvictExpected, gWork2Epoch, gWork2Pid;
static uint32_t gWork2EvictSample, gWork2WaitSeq, gWork2EpochInvalid;
volatile uint64_t gActiveLatchVsyncPrev, gActiveLatchUsPrev;
volatile int32_t gActiveLastSlot = -1;
volatile uint64_t gTouchLastEventUs, gGestureFirstDownUs;
volatile uint32_t gTouchEventSeq, gActiveInLat[1024], gActiveInLatN;
volatile uint64_t gActiveFirstRespSumUs;
volatile uint32_t gActiveFirstRespN, gGestureGotFirstResp;
volatile uint32_t gActiveFirstRespUs[4];   // each gesture's first response in this loop, in order (the first four)
// What each first response was (`touch resp loop` line): pre, touch-down minus the last latch before it (0 none; a short one
// means a redraw was still running when the finger came down); sw, its swap minus touch-down (when the compositor asked to show
// it); q, the latches after touch-down whose swap came before it (frames queued before the touch). gLastLatchUs is every
// applied flip's latch, any phase.
// gLastLatchUs[2] is a seqlock-guarded pair (gLatchSeq odd while written) set where the vsync finds a flip applied, so
// touch-down can find the latest latch strictly before it even when another lands meanwhile.
volatile uint64_t gLastLatchUs[2];
volatile uint32_t gLatchSeq;
volatile uint32_t gGesturePreUs, gGestureQueued, gActiveFirstPreUs[4], gActiveFirstSwUs[4], gActiveFirstQ[4];
// `touch frames loop N g=G` (one line per measured gesture): the first three flips latched after touch-down, each as
// r (the display's validateSwap of that swap minus touch-down, us; negative when the compositor asked before the touch),
// l (its latch minus touch-down) and a (its own damage rectangle, thousands of pixels; -1 unknown, 0 whole or empty).
// gGestureIdx counts the measured gestures (phase 1) of the loop; gPresentReq* are the next present's, from the display.
volatile uint32_t gGestureIdx, gGestureFrames;
volatile int32_t gFrameR[4][3], gFrameL[4][3], gFrameA[4][3];
volatile uint64_t gPresentReqAbs;
volatile int32_t gPresentReqArea = -1;
volatile uint32_t gNoBack;   // touch mode 5 with gta4l-fb-noback-ab=1: present without the copy-back (gta4l_gpu_present)
uint32_t gNoBackAb;
// gta4l-fb-damage (the display, build-gta4l-legacy-display-22H390.py): the rectangles (x, y, w, h pixels) of the next
// gta4l_gpu_present, set by gta4l_gpu_present_rects on the display's work loop just before it; w == 0 is the whole frame.
// [0] the copy-back, [1] the scanout copy (the plain job only: not the banded, present-thread or flip paths). gPresentCuts counts
// the copies cut to one.
volatile uint32_t gPresentRect[2][4], gPresentCuts;
// The copy cut to rectangle `which` (Gta4lGpuPresent.h gta4l_present_copy_rect); the whole copy when none is set.
static gta4l_present_copy presentCut(const gta4l_present_copy &c, unsigned which)
{
    gta4l_present_copy cut = c;
    const volatile uint32_t *r = gPresentRect[which];
    if (r[2] && r[3] && gta4l_present_copy_rect(&c, r[0], r[1], r[2], r[3], &cut)) gPresentCuts = gPresentCuts + 1;
    return cut;
}
// The gfx3d configuration a submission's raise selects: GTA4L_GPU_G2_GFX3D_CFG (PLL1's aux / 2, 465 MHz once retuned) or, with
// 600 or 745 MHz, kGfx3dCfgPll0 (PLL0's aux2 / 2: mux 2, gpucc-sm6115.c gpu_cc_parent_map_1 and ftbl F(600000000,
// P_GPU_CC_PLL0_OUT_AUX2, 2)). Changed under gClockLock.
constexpr uint32_t kGfx3dCfgPll0 = (2u << 8) | 3u;
uint32_t gGfx3dCfg = GTA4L_GPU_G2_GFX3D_CFG;
static bool gfx3dRcg(uint32_t cfg)
{
    const gta4l_gpu_native_io *io = gSession.io;
    const uint32_t cmdOffset = GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR;
    if (!io || !io->gpucc || cmdOffset + GTA4L_GPU_RCG_CFG + 4 > io->gpucc_bytes) return false;
    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(io->gpucc + cmdOffset);
    volatile uint32_t *cfgr = reinterpret_cast<volatile uint32_t *>(io->gpucc + cmdOffset + GTA4L_GPU_RCG_CFG);
    // An earlier UPDATE still pending (a timed-out switch): its clear would read as this one's, so wait for it (bounded)
    // and refuse without writing if it does not clear; the caller then keeps the source unknown (gGfx3dStale).
    for (unsigned i = 0; (*cmd & GTA4L_GPU_RCG_CMD_UPDATE); ++i) {
        if (i >= 500) {
            ++gClockPend;
            return false;
        }
        IODelay(1);
    }
    *cfgr = (*cfgr & ~0x71fu) | (cfg & 0x71fu);   // SRC_SEL [10:8], SRC_DIV [4:0]
    *cmd = *cmd | GTA4L_GPU_RCG_CMD_UPDATE;
    for (unsigned i = 0; i < 500; ++i) {
        if (!(*cmd & GTA4L_GPU_RCG_CMD_UPDATE)) return true;
        IODelay(1);
    }
    return false;
}
// On-demand idle thread (gta4l-gpu-idle-ondemand=1, default 0). Without it the idle thread samples every 20 ms for the whole
// boot. With it, once gfx3d is parked on XO, no retune is pending and no touch-mode-5 motion window is open, the thread sets
// gIdleParked and assert_waits on it under gClockLock, then blocks with no timeout; the next kick (or a motion window opening,
// idleClockWake) clears gIdleParked and wakes it under the same lock. Either the kick takes the lock first, and the thread then
// finds the clock raised and does not park, or the thread is already on the wait queue, and the wakeup reaches it, so no
// wakeup is lost. On waking the thread counts the 20 ms samples it skipped as idle ones (gLoadSamples), so the load ratios
// keep their meaning; motion windows are always sampled.
uint32_t gIdleOnDemand;
volatile uint32_t gIdleParked, gIdleParks;
static void idleClockUnparkLocked()
{
    if (!gIdleParked) return;
    gIdleParked = 0;
    thread_wakeup(event_t(&gIdleParked));
}
void idleClockWake()
{
    if (!gClockLock || !gIdleOnDemand) return;
    IOSimpleLockLock(gClockLock);
    idleClockUnparkLocked();
    IOSimpleLockUnlock(gClockLock);
}
extern volatile uint32_t gGfx3dStale;   // defined with the thermal ceiling below
// Under gClockLock: put gGfx3dCfg on gfx3d now. Landing leaves the GPU clocked at a known source (a raise from XO counts as
// one; the idle drop parks it again); a refusal leaves the source unknown (gGfx3dStale), whatever gClockLow says, because
// the update may still land late.
static bool gfx3dApplyLocked()
{
    if (gfx3dRcg(gGfx3dCfg)) {
        gGfx3dStale = 0;
        gClockGen = gClockGen + 1;
        if (gClockLow) {
            gClockLow = false;
            gLastKickUs = naNow(nullptr);
            ++gClockRaises;
        }
        return true;
    }
    ++gClockFails;
    gGfx3dStale = 1;
    return false;
}
extern "C" void native_adreno_submit_will_kick(void)
{
    if (!gClockLock) return;
    IOSimpleLockLock(gClockLock);
    gLastKickUs = naNow(nullptr);
    if (gClockLow || gGfx3dStale) {   // parked, or the source is unknown: put gGfx3dCfg on it
        const uint64_t t0 = naNow(nullptr);
        gfx3dApplyLocked();
        const uint64_t us = naNow(nullptr) - t0;
        if (us > gClockKickMaxUs) gClockKickMaxUs = uint32_t(us);
    }
    idleClockUnparkLocked();
    IOSimpleLockUnlock(gClockLock);
}
// 465 MHz (gta4l-gpu-fast, default 1; the owner approved 465 MHz as the first step above 320 on 2026-12-24). gfx3d stays on
// PLL1's aux output divided by 2; PLL1 moves from 640 to 930 MHz (L 48, alpha 0.4375: 19.2 MHz x 48.4375), inside the VCO
// band it already uses. The OPP needs VDDCX at svs (RPM level 128, sm6115.dtsi gpu_opp_table). This processor's only RPM
// channel belongs to the Wi-Fi stack, which votes VDDCX level 416 (turbo, no CPR) for the modem in the active and sleep sets
// (Gta4lWifiMpss.c); the retune waits until the RPM acknowledged that vote and never happens without it. It runs once, from
// the idle thread, while gfx3d is parked on XO under gClockLock (clk_alpha_pll_disable / set rate / enable order); the next
// submission's raise then selects PLL1 at its new rate.
extern "C" volatile uint32_t gta4l_wifi_cx_level_voted __attribute__((weak));
// 600 MHz (gta4l-gpu-mhz=600, opt-in): the next OPP, for every speed bin, at VDDCX svs_plus (RPM level 192; the Wi-Fi
// stack's vote is 416). Touch mode 5 with gta4l-gpu-mhz-ab=1 alternates 465 and 600 MHz loop by loop.
// 745 MHz (default; gta4l-gpu-mhz=465 opts out): the nom OPP at VDDCX level 256 (the Wi-Fi vote is 416). A known speed
// bin that supports it, a valid temperature below the ceiling (clamped to 70 C) and the actual CX vote allow retuning
// PLL0's disabled configuration to a 1490 MHz VCO (aux2 / 2). A thermal cap or invalid sample switches gfx3d to 465;
// cooling 10 C below the ceiling selects 745 again. PLL0 is locked once and stays configured while capped.
// gGpuMhzState: 0 not tried, 1 PLL0 locked, 2 it did not lock.
uint32_t gGpuMhz = 745;
volatile uint32_t gGpuMhzState;
// gta4l-gpu-mhz-ab=1 (default 0; touch mode 5 only): touch mode 5 alternates 465 and 600 MHz loop by loop and restores the
// target after the loops. Without it the touch loops run at the target clock the idle thread selects, like any other boot.
uint32_t gGpuMhzAb;
extern uint32_t gTouchScript;
// Both high rates use the same mux and divider. Only the scripted test
// changes the VCO, and only from the known, disabled G2 configuration.
static uint32_t selectedMhz()
{
    return gGfx3dCfg == kGfx3dCfgPll0 ? gGpuMhz : 465u;
}
struct Pll0Target {uint32_t mhz, l, alpha, alpha_u;};
static const Pll0Target kPll0Targets[] = {
    {745u, 77u, 0xaaaaab00u, 0x9au},   // 1490 MHz VCO
    {820u, 85u, 0xaaaaab00u, 0x6au},   // 1640 MHz VCO
    {900u, 93u, 0x00000000u, 0xc0u},   // 1800 MHz VCO
    {950u, 98u, 0x55555600u, 0xf5u},   // 1900 MHz VCO
};
static const Pll0Target *pll0Target(uint32_t mhz)
{
    for (const Pll0Target &t : kPll0Targets) if (t.mhz == mhz) return &t;
    return nullptr;
}
static bool pll0Enable(uint32_t mhz)
{
    const gta4l_gpu_native_io *io = gSession.io;
    if (!io || !io->gpucc || GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_STATUS + 4 > io->gpucc_bytes) return false;
    volatile uint32_t *pll = reinterpret_cast<volatile uint32_t *>(io->gpucc + GTA4L_GPU_CC_PLL0);
    auto reg = [&](uint32_t off) -> volatile uint32_t & {return pll[off / 4];};
    const Pll0Target *target = pll0Target(mhz);
    if (mhz != 600u && !target) return false;
    const uint32_t mode = reg(GTA4L_GPU_PLL_MODE);
    if (mode & GTA4L_GPU_PLL_MODE_VOTE_FSM_ENA) return false;
    if (target && (mode & (GTA4L_GPU_PLL_MODE_LOCK_DET | GTA4L_GPU_PLL_MODE_ACTIVE | GTA4L_GPU_PLL_MODE_OUTCTRL |
                           GTA4L_GPU_PLL_MODE_BYPASSNL | GTA4L_GPU_PLL_MODE_RESET_N))) return false;
    if ((mode & GTA4L_GPU_PLL_MODE_LOCK_DET) && (mode & GTA4L_GPU_PLL_MODE_OUTCTRL)) return true;
    if (reg(GTA4L_GPU_PLL_L_VAL) != GTA4L_GPU_PLL0_L) return false;
    if (target) {
        const uint32_t mask = (3u << 20) | GTA4L_GPU_PLL_USER_ALPHA_EN | 7u;
        if ((reg(GTA4L_GPU_PLL_USER_CTL) & mask) != (GTA4L_GPU_PLL_USER_ALPHA_EN | 7u) ||
            reg(GTA4L_GPU_PLL_CONFIG_CTL) != GTA4L_GPU_PLL_CONFIG_CTL_VAL ||
            reg(GTA4L_GPU_PLL_ALPHA_VAL) || reg(GTA4L_GPU_PLL_ALPHA_VAL_U) != GTA4L_GPU_PLL0_ALPHA_U) return false;
        reg(GTA4L_GPU_PLL_L_VAL) = target->l;
        reg(GTA4L_GPU_PLL_ALPHA_VAL_U) = target->alpha_u;
        reg(GTA4L_GPU_PLL_ALPHA_VAL) = target->alpha;
        __asm__ volatile("dsb sy" ::: "memory");
        if (reg(GTA4L_GPU_PLL_L_VAL) != target->l ||
            reg(GTA4L_GPU_PLL_ALPHA_VAL_U) != target->alpha_u ||
            reg(GTA4L_GPU_PLL_ALPHA_VAL) != target->alpha) return false;
    }
    reg(GTA4L_GPU_PLL_MODE) = mode & ~(GTA4L_GPU_PLL_MODE_OUTCTRL | GTA4L_GPU_PLL_MODE_BYPASSNL | GTA4L_GPU_PLL_MODE_RESET_N);
    IODelay(1);
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_BYPASSNL;
    IODelay(5);
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_RESET_N;
    IODelay(50);
    for (unsigned i = 0; i < 1000; ++i) {
        if (reg(GTA4L_GPU_PLL_MODE) & GTA4L_GPU_PLL_MODE_LOCK_DET) {
            reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_OUTCTRL;
            return true;
        }
        IODelay(1);
    }
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) & ~(GTA4L_GPU_PLL_MODE_BYPASSNL | GTA4L_GPU_PLL_MODE_RESET_N);
    return false;
}
// GPU thermal ceiling (gta4l-gpu-thermal=1, default 0). TSENS v2 controller 0's TM block (0x04411000, the ADT tsens0 and the
// S5z36 kernel monitor, patches/xnu/gta4l-s5z36-timing.patch): Sn_STATUS at 0xa0 + 4n, a signed 12-bit deci-Celsius value in
// bits 11:0 and VALID in bit 21. Sensor 15 is the GPU (the downstream Bengal DTB's gpu-usr and gpu-step zones, whose step_wise
// throttle trips at 95 C). Read only. Once a second, while the idle thread runs, at or above gta4l-gpu-thermal-dc (deci-C,
// default 850; 745 MHz clamps it to 700) gfx3d leaves PLL0 for the 465 MHz source; 10 C below it the selected clock comes
// back (745 or 600). Without a high-rate selection the temperature is only logged. gGpuMhzWant is the clock last selected.
// Fail safe: a high-rate selection always turns the ceiling on, 745 MHz caps on the first invalid reading and other rates
// after three in a row (no mapping, VALID clear), only a valid non-negative reading 10 C below the ceiling releases, and a
// refused switch down is retried every second. gGfx3dStale: the RCG refused gGfx3dCfg (a selection while clocked, or a
// raise from XO, which may still land late), so the hardware source is unknown until a switch lands (a retry, a park on XO
// or the next raise). The thermal tick retries it whether or not gClockLow says parked; a retry that lands leaves the GPU
// clocked at gGfx3dCfg, and the idle drop parks it. A cap always selects 465 MHz and marks it stale while clocked, whatever
// the selected source was, so a refused earlier selection cannot leave a high rate running past the ceiling.
uint32_t gGpuThermal, gGpuThermalDc = 850, gGpuMhzWant;
volatile uint32_t gGpuThermalCapped, gGpuThermalCaps, gGpuThermalBad, gGpuThermalDownFails, gGfx3dStale;
volatile int32_t gGpuTempDc = -1, gGpuTempMaxDc = -1;
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
vm_offset_t gTsensTm;
static constexpr int32_t kTempInvalid = -0x7fffffff - 1;   // outside the signed 12-bit range
static int32_t gpuTempDc()
{
    if (!gTsensTm) return kTempInvalid;
    const uint32_t v = *reinterpret_cast<volatile uint32_t *>(gTsensTm + 0xa0u + 4u * 15u);
    return (v & (1u << 21)) ? int32_t(v << 20) >> 20 : kTempInvalid;
}
// The gfx3d source for the next raise, and at once while the GPU is clocked (an RCG source switch between two running PLLs).
void gpuMhzSelect(uint32_t mhz)
{
    if (!gClockLock) return;
    IOSimpleLockLock(gClockLock);
    gGpuMhzWant = mhz;
    const bool high = (mhz == 600 && gGpuMhz == 600) || (mhz >= 745 && gGpuMhz == mhz);
    gGfx3dCfg = high && gGpuMhzState == 1 && !gGpuThermalCapped ? kGfx3dCfgPll0 : GTA4L_GPU_G2_GFX3D_CFG;
    if (!(gClockLow && !gGfx3dStale)) gfx3dApplyLocked();   // known parked on XO: the next raise applies gGfx3dCfg
    IOSimpleLockUnlock(gClockLock);
}
uint32_t gGpuFast = 1, gGpuFastAt;   // gta4l-gpu-fast-at=<s>: not before this uptime (an FPS comparison in one boot)
volatile uint32_t gGpuFastState;   // 0 waiting for the CX vote, 1 PLL1 at 930 MHz, 2 the retune failed (640 MHz kept)
static bool pll1Retune930()
{
    const gta4l_gpu_native_io *io = gSession.io;
    if (!io || !io->gpucc || GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_STATUS + 4 > io->gpucc_bytes) return false;
    volatile uint32_t *pll = reinterpret_cast<volatile uint32_t *>(io->gpucc + GTA4L_GPU_CC_PLL1);
    auto reg = [&](uint32_t off) -> volatile uint32_t & {return pll[off / 4];};
    const uint32_t mode = reg(GTA4L_GPU_PLL_MODE);
    if (mode & GTA4L_GPU_PLL_MODE_VOTE_FSM_ENA) return false;   // not a directly controlled PLL: leave it
    reg(GTA4L_GPU_PLL_MODE) = mode & ~GTA4L_GPU_PLL_MODE_OUTCTRL;
    IODelay(1);
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) & ~(GTA4L_GPU_PLL_MODE_BYPASSNL | GTA4L_GPU_PLL_MODE_RESET_N);
    reg(GTA4L_GPU_PLL_L_VAL) = 0x30u;
    reg(GTA4L_GPU_PLL_ALPHA_VAL) = 0u;
    reg(GTA4L_GPU_PLL_ALPHA_VAL_U) = 0x70u;
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_BYPASSNL;
    IODelay(5);
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_RESET_N;
    IODelay(50);
    for (unsigned i = 0; i < 1000; ++i) {
        if (reg(GTA4L_GPU_PLL_MODE) & GTA4L_GPU_PLL_MODE_LOCK_DET) {
            reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_OUTCTRL;
            return true;
        }
        IODelay(1);
    }
    // No lock: back to the 640 MHz values, which locked at power-up.
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) & ~(GTA4L_GPU_PLL_MODE_BYPASSNL | GTA4L_GPU_PLL_MODE_RESET_N);
    reg(GTA4L_GPU_PLL_L_VAL) = GTA4L_GPU_PLL1_L;
    reg(GTA4L_GPU_PLL_ALPHA_VAL) = GTA4L_GPU_PLL1_ALPHA;
    reg(GTA4L_GPU_PLL_ALPHA_VAL_U) = GTA4L_GPU_PLL1_ALPHA_U;
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_BYPASSNL;
    IODelay(5);
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_RESET_N;
    for (unsigned i = 0; i < 1000 && !(reg(GTA4L_GPU_PLL_MODE) & GTA4L_GPU_PLL_MODE_LOCK_DET); ++i) IODelay(1);
    reg(GTA4L_GPU_PLL_MODE) = reg(GTA4L_GPU_PLL_MODE) | GTA4L_GPU_PLL_MODE_OUTCTRL;
    return false;
}
void idleClock(void *, wait_result_t)
{
    if (&thread_soft_bind_cluster_type) thread_soft_bind_cluster_type(current_thread(), 'E');
    PE_parse_boot_argn("gta4l-gpu-fast", &gGpuFast, sizeof gGpuFast);
    PE_parse_boot_argn("gta4l-gpu-fast-at", &gGpuFastAt, sizeof gGpuFastAt);
    {
        uint32_t mhz = 0, ab = 0, script = 0;
        if (PE_parse_boot_argn("gta4l-gpu-mhz", &mhz, sizeof mhz))
            gGpuMhz = (mhz == 465 || mhz == 600 || mhz == 745 || mhz == 820 || mhz == 900 || mhz == 950) ? mhz : 465;
        PE_parse_boot_argn("gta4l-gpu-mhz-ab", &ab, sizeof ab);
        PE_parse_boot_argn("gta4l-touch-script", &script, sizeof script);
        gGpuMhzAb = ab == 1 && script == 5 && gGpuMhz == 600 ? 1u : 0u;
    }
    PE_parse_boot_argn("gta4l-gpu-idle-ondemand", &gIdleOnDemand, sizeof gIdleOnDemand);
    PE_parse_boot_argn("gta4l-gpu-thermal", &gGpuThermal, sizeof gGpuThermal);
    PE_parse_boot_argn("gta4l-gpu-thermal-dc", &gGpuThermalDc, sizeof gGpuThermalDc);
    if (gGpuThermalDc < 500 || gGpuThermalDc > 950) gGpuThermalDc = 850;
    if (gGpuMhz > 465) gGpuThermal = 1;
    if (gGpuMhz >= 745) {
        if (gGpuThermalDc > 700) gGpuThermalDc = 700;
        gIdleOnDemand = 0;   // keep sampling even between gestures
    }
    if (gGpuThermal) gTsensTm = ml_io_map(0x04411000u, 0x1000u);
    uint64_t thermalUs = 0;
    uint32_t badRun = 0;   // consecutive invalid readings
    uint64_t staleRetryUs = 0;
    for (;;) {
        IOSleep(20);
        uint32_t f[4] = {};
        const bool published = native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
        const bool idle = published && f[0] == f[1] && f[2] == f[3];
        if (published) {
            gLoadSamples = gLoadSamples + 1;
            if (!idle) gLoadBusy = gLoadBusy + 1;
            if (gActivePhase != 0) {
                gLoadSamplesA = gLoadSamplesA + 1;
                if (!idle) gLoadBusyA = gLoadBusyA + 1;
            }
        }
        IOSimpleLockLock(gClockLock);
        if (!gClockLow && idle && naNow(nullptr) - gLastKickUs > 100000) {
            if (gfx3dRcg(0)) {   // XO, divider bypassed
                gClockLow = true;
                gGfx3dStale = 0;
                gClockGen = gClockGen + 1;
                ++gClockDrops;
            } else {
                ++gClockFails;
                gGfx3dStale = 1;   // XO may still land late: the next kick (or this drop, retried) settles it
            }
        }
        bool retuned = false, tried = false, pll0 = false, pll0Allowed = true;
        // An unknown source (a refused raise, selection or drop) is settled here whether or not the thermal ceiling runs: a
        // refused raise or a busy GPU gets gGfx3dCfg again (at most every 100 ms); an idle clocked one is left to the drop.
        if (gGfx3dStale && (gClockLow || !idle) && naNow(nullptr) - staleRetryUs >= 100000) {
            staleRetryUs = naNow(nullptr);
            gfx3dApplyLocked();
        }
        // Both PLL preparations need gfx3d known to be parked on XO (never a PLL a refused switch may have left it on).
        const bool knownXo = gClockLow && !gGfx3dStale;
        const bool wantHigh = gGpuMhz >= 745 && !gGpuThermalCapped;
        if ((gGpuMhz == 600 || wantHigh) && gGpuFastState == 1 && !gGpuMhzState && knownXo &&
            &gta4l_wifi_cx_level_voted && gta4l_wifi_cx_level_voted >= 192u) {
            pll0Allowed = gGpuMhz == 600 || gta4l_gpu_clock_allowed(gGpuMhz,
                gta4l_gpu_probe_supported_hw, gta4l_wifi_cx_level_voted, gpuTempDc(), gGpuThermalDc);
            if (pll0Allowed) {
                gGpuMhzState = pll0Enable(gGpuMhz) ? 1u : 2u;
                if (gGpuMhzState == 1 && !gGpuMhzAb) {
                    gGpuMhzWant = gGpuMhz;
                    if (!gGpuThermalCapped) gGfx3dCfg = kGfx3dCfgPll0;
                }
                pll0 = true;
            }
        }
        if (gGpuFast && !gGpuFastState && knownXo && &gta4l_wifi_cx_level_voted && gta4l_wifi_cx_level_voted >= 128u &&
            naNow(nullptr) >= uint64_t(gGpuFastAt) * 1000000ull) {
            tried = true;
            retuned = pll1Retune930();
            gGpuFastState = retuned ? 1u : 2u;
        }
        IOSimpleLockUnlock(gClockLock);
        if (pll0) {
            const gta4l_gpu_native_io *io = gSession.io;
            GN_LOG("metal clock pll0 %s: mode=%08x l=%x (gfx3d target %u MHz on PLL0 aux2 / 2%s)",
                   gGpuMhzState == 1 ? "locked" : pll0Allowed ? "did not lock" : "refused",
                   io ? ccRead(io->gpucc, io->gpucc_bytes, GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_MODE) : 0u,
                   io ? ccRead(io->gpucc, io->gpucc_bytes, GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_L_VAL) : 0u,
                   gGpuMhz, gGpuMhzAb ? ", touch loops alternate" : "");
        }
        if (tried) {
            const gta4l_gpu_native_io *io = gSession.io;
            GN_LOG("metal clock fast %s: pll1 mode=%08x l=%x alpha_u=%x cx=%u",
                   retuned ? "930 MHz (gfx3d 465 MHz)" : "failed, 640 MHz kept",
                   io ? ccRead(io->gpucc, io->gpucc_bytes, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE) : 0u,
                   io ? ccRead(io->gpucc, io->gpucc_bytes, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_L_VAL) : 0u,
                   io ? ccRead(io->gpucc, io->gpucc_bytes, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_ALPHA_VAL_U) : 0u,
                   gta4l_wifi_cx_level_voted);
        }
        if (gGpuThermal && naNow(nullptr) - thermalUs >= 1000000) {
            thermalUs = naNow(nullptr);
            const int32_t t = gpuTempDc();
            const bool valid = t != kTempInvalid;
            gGpuTempDc = valid ? t : -1;
            if (valid && t > gGpuTempMaxDc) gGpuTempMaxDc = t;
            if (valid) {
                badRun = 0;
            } else {
                gGpuThermalBad = gGpuThermalBad + 1;
                if (badRun < 3) ++badRun;
            }
            int step = 0;   // 1 capped, 2 released, 3 capped on invalid readings
            IOSimpleLockLock(gClockLock);
            const bool badSample = !valid || t < 0;
            if (!gGpuThermalCapped && ((gGpuMhz >= 745 && badSample) || (valid ? t >= int32_t(gGpuThermalDc) : badRun >= 3))) {
                gGpuThermalCapped = 1;
                gGpuThermalCaps = gGpuThermalCaps + 1;
                step = valid ? 1 : 3;
                gGfx3dCfg = GTA4L_GPU_G2_GFX3D_CFG;   // unconditionally: the selected source may not be what runs
                if (!gClockLow) gGfx3dStale = 1;   // applied just below (a stale raise from XO stays stale and retries)

            } else if (!badSample && gGpuThermalCapped && t <= int32_t(gGpuThermalDc) - 100) {
                gGpuThermalCapped = 0;
                step = 2;
                if ((gGpuMhz == 600 || gGpuMhz >= 745) && gGpuMhzState == 1) {
                    gGfx3dCfg = kGfx3dCfgPll0;
                    if (!gClockLow) gGfx3dStale = 1;   // applied just below
                }
            }
            if (gGfx3dStale) {   // a new selection, or a refused one (even a refused raise from XO): apply or retry it now
                if (!gfx3dApplyLocked() && gGpuThermalCapped) gGpuThermalDownFails = gGpuThermalDownFails + 1;
            }
            const uint32_t selected = selectedMhz();
            const bool stale = gGfx3dStale != 0;
            IOSimpleLockUnlock(gClockLock);
            if (step) {
                char temp[16];
                if (valid) {
                    const int32_t a = t < 0 ? -t : t;
                    snprintf(temp, sizeof temp, "%s%d.%dC", t < 0 ? "-" : "", a / 10, a % 10);
                } else {
                    snprintf(temp, sizeof temp, "invalid");
                }
                GN_LOG("metal thermal %s: gpu=%s ceiling=%u.%uC gfx3d %u MHz%s caps=%u bad=%u",
                       step == 1 ? "capped" : step == 2 ? "released" : "capped (no valid reading)", temp,
                       gGpuThermalDc / 10, gGpuThermalDc % 10, selected, stale ? " (not applied)" : "",
                       gGpuThermalCaps, gGpuThermalBad);
            }
        }
        if (gIdleOnDemand) {
            // Retunes run from this thread while gfx3d is parked, and wait for the CX vote: keep sampling until they are done.
            const bool fastPending = gGpuFast && !gGpuFastState;
            const bool pending = fastPending || (gGpuMhz == 600 && !gGpuMhzState && (gGpuFastState == 1 || fastPending));
            IOSimpleLockLock(gClockLock);
            const bool park = gClockLow && !gGfx3dStale && gActivePhase == 0 && !pending;
            if (park) {
                gIdleParked = 1;
                assert_wait(event_t(&gIdleParked), THREAD_UNINT);
            }
            IOSimpleLockUnlock(gClockLock);
            if (park) {
                const uint64_t parkedUs = naNow(nullptr);
                thread_block(THREAD_CONTINUE_NULL);
                gIdleParks = gIdleParks + 1;
                if (published) gLoadSamples = gLoadSamples + uint32_t((naNow(nullptr) - parkedUs) / 20000);
            }
        }
    }
}
// Display swap fence (gta4l-gpu-swap-wait, default 1). The 22H390 display copies a swapped surface into the GOP scanout as soon
// as the swap arrives, and nothing told it that the compositor's GPU work into that surface was still running: GPU frames
// reached the panel half drawn (gpu53: tearing, and layers not drawn yet showing as black). Before each copy the display
// waits here until both rings have retired every fence submitted before the swap, sleeping on the GPU interrupt, at most
// 100 ms; a hang is NativeAdreno's to recover, and the copy then goes ahead. The retired fence is the CACHE_FLUSH_TS write,
// which follows the submission's pixel writes.
uint32_t gSwapWait = 1;
volatile uint32_t gSwapCalls, gSwapBusy, gSwapTimeouts, gSwapMaxUs;
volatile uint64_t gSwapTotalUs;
namespace {
bool presentWaitFence(uint32_t fence, uint64_t timeoutUs);
}
volatile uint32_t gDeferKicking;   // the defer worker's kick is running: it has already waited for that swap's GPU work
extern "C" void gta4l_gpu_swap_wait(void)
{
    if (gDeferKicking) return;
    uint32_t f[4] = {};
    if (!gSwapWait || !native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3])) return;
    gSwapCalls = gSwapCalls + 1;
    const uint32_t want0 = f[0], want1 = f[2];
    auto done = [&]() {return int32_t(f[1] - want0) >= 0 && int32_t(f[3] - want1) >= 0;};
    if (done()) return;
    gSwapBusy = gSwapBusy + 1;
    const uint64_t start = naNow(nullptr);
    uint64_t waited = 0;
    if (want0 && int32_t(f[1] - want0) < 0 && int32_t(f[3] - want1) >= 0 && presentWaitFence(want0, 100000)) {
        native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
        waited = naNow(nullptr) - start;
        if (done()) {
            gSwapTotalUs = gSwapTotalUs + waited;
            if (waited > gSwapMaxUs) gSwapMaxUs = uint32_t(waited);
            return;
        }
    }
    for (;;) {
        naIdle(nullptr);
        native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
        waited = naNow(nullptr) - start;
        if (done()) break;
        if (waited > 100000) {gSwapTimeouts = gSwapTimeouts + 1; break;}
    }
    gSwapTotalUs = gSwapTotalUs + waited;
    if (waited > gSwapMaxUs) gSwapMaxUs = uint32_t(waited);
}
// Deferred swap (gta4l-fb-defer, the legacy display's kickOnce): when the GPU work submitted before a swap still runs, the
// display hands the wait to this worker and returns, so the compositor's swap call does not wait for its own GPU job; the worker
// sleeps on the GPU interrupt (presentWaitFence, at most 100 ms, as gta4l_gpu_swap_wait) and then calls the display back, which
// kicks its queue under its work loop. One wait at a time: a swap that finds one armed returns 1 and the kick serves it too.
// Touch mode 5 with gta4l-fb-defer-ab=1 turns it off in alternate loops (gDeferOff).
IOLock *gDeferLock;
volatile uint32_t gDeferArmed, gDeferOff, gDeferCount, gDeferNow;
uint32_t gDeferWant0, gDeferWant1;
void (*gDeferKick)(void *);
void *gDeferCtx;
void deferWorker(void *, wait_result_t)
{
    for (;;) {
        IOLockLock(gDeferLock);
        while (!gDeferArmed) IOLockSleep(gDeferLock, const_cast<uint32_t *>(&gDeferArmed), THREAD_UNINT);
        const uint32_t want0 = gDeferWant0, want1 = gDeferWant1;
        IOLockUnlock(gDeferLock);
        uint32_t f[4] = {};
        const uint64_t start = naNow(nullptr);
        uint64_t waited = 0;
        auto done = [&]() {return int32_t(f[1] - want0) >= 0 && int32_t(f[3] - want1) >= 0;};
        native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
        if (!done() && want0 && int32_t(f[3] - want1) >= 0) (void)presentWaitFence(want0, 100000);
        for (;;) {
            native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
            waited = naNow(nullptr) - start;
            if (done()) break;
            if (waited > 100000) {gSwapTimeouts = gSwapTimeouts + 1; break;}
            IOSleep(1);
        }
        gSwapTotalUs = gSwapTotalUs + waited;
        if (waited > gSwapMaxUs) gSwapMaxUs = uint32_t(waited);
        IOLockLock(gDeferLock);
        gDeferArmed = 0;
        void (*kick)(void *) = gDeferKick;
        void *ctx = gDeferCtx;
        IOLockUnlock(gDeferLock);
        if (kick) {
            gDeferKicking = 1;
            kick(ctx);
            gDeferKicking = 0;
        }
    }
}
extern "C" int gta4l_gpu_swap_defer(void (*kick)(void *), void *ctx)
{
    uint32_t f[4] = {};
    if (!kick || gDeferOff || gDeferKicking || !gSwapWait || !native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]))
        return 0;
    if (int32_t(f[1] - f[0]) >= 0 && int32_t(f[3] - f[2]) >= 0) {gDeferNow = gDeferNow + 1; return 0;}
    if (!gDeferLock) {
        IOLock *lock = IOLockAlloc();
        thread_t thread = nullptr;
        if (!lock) return 0;
        gDeferLock = lock;
        if (kernel_thread_start(deferWorker, nullptr, &thread) != KERN_SUCCESS) {gDeferOff = 1; return 0;}
        thread_deallocate(thread);
        GN_LOG("present defer worker started");
    }
    IOLockLock(gDeferLock);
    if (!gDeferArmed) {
        gDeferWant0 = f[0];
        gDeferWant1 = f[2];
        gDeferKick = kick;
        gDeferCtx = ctx;
        gDeferArmed = 1;
        gSwapCalls = gSwapCalls + 1;
        gSwapBusy = gSwapBusy + 1;
        gDeferCount = gDeferCount + 1;
        IOLockWakeup(gDeferLock, const_cast<uint32_t *>(&gDeferArmed), true);
    }
    IOLockUnlock(gDeferLock);
    return 1;
}
// GPU presentation (gta4l-fb-gpu, default 0). The 22H390 display copied every swapped frame into the GOP scanout with the CPU,
// then into the compositor's other surface (the copy-back), about 15 ms of CPU a frame with the source invalidate and the
// copy-back clean (gpu65 GTA4L-FA cost). Here one A610 2D-engine job does both copies (Gta4lGpuPresent.h) and the display
// thread sleeps on its fence. The display falls back to its CPU copy for any frame this returns 0 for.
//
// The job runs on a kernel connection of NativeAdreno (kernel table, queue range 0, as the self test's): one IB BO, the GOP
// framebuffer as a physical-range import, and each compositor surface imported once by its IOMemoryDescriptor and kept mapped
// (the compositor alternates two surfaces; four slots, least recently used evicted). The ring is FIFO and table mode 1 waits for
// the GPU to go idle before it switches to the kernel table, so the job follows the compositor's rendering of the surface.
// Cache maintenance, gta4l-fb-gpu=1: none. The A610 reads and writes DRAM; the compositor's own submissions publish and
// acquire its surfaces (NativeMetal's read/write scoped imports), the display's CPU path invalidates a source before reading
// it and cleans what it writes, and the scanout's CPU view is write-combined, so no CPU cache holds a dirty line of the three
// buffers when the job runs. gta4l-fb-gpu=2 lets NativeAdreno clean the source before and clean and invalidate the copy-back
// surface around the job (scoped import modes 1 and 3), for a hardware comparison; the scanout is never maintained.
// A job that misses its deadline (gta4l-fb-gpu-timeout-us, default 50 ms) is waited for up to 2 s more before the swap may
// retire, so it can never write a surface the compositor already has back; if it is still not done the path stays off.
// A GPU recovery during the job leaves its result unknown: that frame is copied by the CPU too, and the path stays off (a job
// that hangs the GPU would otherwise hang it every frame).
// gta4l-fb-gpu-async=1 returns once the job is submitted instead of sleeping on its fence (about 11 ms a frame on the
// compositor's swap, owner run gpu71o), so the compositor prepares its next frame while the A610 copies. The ring is FIFO, so
// the compositor's next rendering into the copy-back surface follows the job; the display's gta4l_gpu_swap_wait before the
// next frame waits for it too. The job's deadline, late wait and recovery check run at the next call (presentRetire), before
// anything else touches the slots; a failure there turns the path off as before, and that frame goes to the CPU.
namespace {
constexpr uint64_t kPresentIbIova = GpuClientVaStart + 0x100000;       // the IB BO (4 KiB, GPU read-only)
constexpr uint64_t kPresentCsIova = GpuClientVaStart + 0x101000;       // gta4l-fb-cs: the fixed A610 compute shader (4 KiB)
static_assert((kPresentCsIova & 0x7fu) == 0, "the compute shader address is 128-byte aligned");
constexpr uint64_t kPresentScanoutIova = GpuClientVaStart + 0x1000000;  // the GOP framebuffer, up to 48 MiB
constexpr uint64_t kPresentSurfaceIova = GpuClientVaStart + 0x4000000;  // slot i at + i * kPresentSlotBytes
constexpr uint64_t kPresentSlotBytes = 0x4000000;
constexpr uint64_t kPresentTsIova = GpuScratchIova + 0xf00;             // CCU flush timestamps: the kernel scratch page
constexpr uint32_t kPresentStampOffset = 0xf40;                         // gta4l-fb-scan-trace: the job's three stamps there
constexpr uint64_t kPresentStampIova = GpuScratchIova + kPresentStampOffset;
constexpr uint32_t kPresentBackStampOffset = 0xf60;                     // async copy-back CP stamps (3 x uint64_t)
constexpr uint64_t kPresentBackStampIova = GpuScratchIova + kPresentBackStampOffset;
static_assert(kPresentBackStampOffset + 8u * GTA4L_PRESENT_STAMPS <= 4096u, "back stamps fit kernel scratch page");
constexpr unsigned kPresentSlots = 4;
constexpr uint64_t kPresentLateUs = 2000000;
struct PresentSurface {
    IOMemoryDescriptor *desc;
    uint64_t handle, bytes, use;
    uint64_t writeFence;
    IOMemoryMap *wcMap;
};
struct Present {
    IOLock *lock;
    IOUserClient *uc;
    uint64_t ibHandle;
    IOMemoryDescriptor *ibDesc;
    IOMemoryMap *ibMap;
    volatile uint32_t *ib;
    uint64_t csHandle;             // gta4l-fb-cs: shader BO at kPresentCsIova; 0 means fall back to the A2D copy
    IOMemoryDescriptor *csDesc;
    IOMemoryMap *csMap;
    IOMemoryDescriptor *scanoutDesc;
    uint64_t scanoutHandle, scanoutPhys, scanoutBytes;
    PresentSurface surf[kPresentSlots];
    uint64_t clock;
    uint64_t pendingFence;        // gta4l-fb-gpu-async: the submitted job not yet waited for, and the recovery count before it
    uint32_t pendingRecoveries;
    bool pendingBackStamped;      // pendingFence carries copy-back CP stamps at kPresentBackStampIova
    bool pendingFlipBack;         // pendingFence is a flip copy-back alone (flipBackSubmit), no scanout copy or scan stamps
    bool pendingFlipCs;           // the pending flip copy-back ran on the compute backend (for the cp counters)
    // gta4l-fb-present-thread: the scanout copy, built and queued by the swap and submitted by presentWorker in the scan
    // window (scanQueued), then retired like the copy-back job (pendingFenceB).
    bool scanQueued, scanStamped;
    gta4l_present_scan scanModel;
    uint32_t scanRows, scanStrips;
    bool scanBottomUp;
    uint64_t pendingFenceB;
    uint32_t pendingRecoveriesB;
    bool dead;
};
Present gPresent;
bool presentWaitFence(uint32_t fence, uint64_t timeoutUs)
{
    if (!gPresent.uc || gPresent.dead) return false;
    NativeAdrenoAbiWaitFence wait{fence, timeoutUs * 1000};
    return ucCall(gPresent.uc, NativeAdrenoMethodWaitFence, &wait, nullptr) == kIOReturnSuccess;
}
NativeAdrenoAbiSubmit gPresentSubmit;   // 3 KiB, kept off the display thread's stack (under gPresent.lock)
NativeAdrenoAbiSubmit gPresentSubmitB;  // the queued scanout copy's submission (gta4l-fb-present-thread)
constexpr uint32_t kPresentIbBWords = 512;   // its IB: the second half of the IB BO (the copy-back job uses the first)
uint32_t gPresentWords[GTA4L_PRESENT_IB_MAX_WORDS];   // the job as built, likewise (1.5 KiB with the bands)
static_assert(sizeof gPresentWords <= 4096, "the job fits the 4 KiB IB BO");
static_assert(GTA4L_CS_IB_MAX_WORDS <= GTA4L_PRESENT_IB_MAX_WORDS, "the compute job fits the present job buffer");
uint32_t gFbGpu = 1, gFbGpuTimeoutUs = 50000, gFbGpuAsync = 1;
volatile uint32_t gFrameGapHist[6], gPresentSubmitMaxUs;   // frame pacing (gta4l_gpu_present, touch mode 5)
volatile uint64_t gFrameLastUs, gPresentSubmitUs, gPresentSubmits;
uint32_t gFbPresentThread;   // gta4l-fb-present-thread (presentWorker below)
bool gPresentWorkerStarted;
uint32_t gFbVsync = 1, gFbVsyncBands = 16, gFbVsyncFlip = 2;   // gta4l-fb-vsync, -bands, -flip (scanWait below; 2: the pipe's)
uint32_t gFbWide = 2;   // gta4l-fb-wide: the copies as 8- (1) or 16-byte (2) integer texels (Gta4lGpuPresent.h gta4l_present_formats)
uint32_t gFbCs;     // gta4l-fb-cs=1: compute copy-back in flipBackSubmit (default 0; unsupported copies use A2D)
uint32_t gFbScanTrace;                   // gta4l-fb-scan-trace (scanFinish below)
uint32_t gFbFlip = 1;                    // gta4l-fb-flip (flipInit below)
uint32_t gFbFlipAsync = 1;               // gta4l-fb-flip-async (flipAsync below)
uint32_t gFbFlipBackWait = 2;            // gta4l-fb-flip-back-wait: wait for copy-back retirement before done()
uint32_t gFbFlipExactFence = 1;          // gta4l-fb-flip-exact-fence: use Adreno740 per-surface producer fence
volatile uint32_t gFlipBackCpJobs, gFlipBackCpMaxUs;
volatile uint64_t gFlipBackCpUs;
volatile uint32_t gPresentCsJobs, gPresentCsFallback, gPresentCsFallbackWhy, gPresentCsCpJobs, gPresentCsCpMaxUs;
volatile uint64_t gPresentCsBytes, gPresentCsCpUs;
volatile uint32_t gBackStillRunningOnReuse;
volatile uint32_t gAsyncExactHits, gAsyncExactMisses;
// The asynchronous flip's post-latch path, per frame (us; the monitor's `metal flip post` line and, for touch mode 5's motion
// windows, `touch post loop`): latch to copy-back submission (ls), submission to the swap's retirement, the done() call (sr),
// retirement to the next swap reaching gta4l_gpu_flip_async (rn, gaps over 100 ms left out as idle), latch to retirement (lr),
// the verify hook (vf, mapping included), the display's damage check (dc) and frame audit (fa) inside it, and how long
// flipAsyncFinish held gPresent.lock (lk). gta4l-fb-flip-back-wait=2: swaps retired before their copy-back ran (early), those
// that waited because a condition failed (late) and the last failed condition (why, flipBackEarly).
struct PostTimer {
    volatile uint64_t sum;
    volatile uint32_t n, max;
};
enum : unsigned {kPostLs, kPostSr, kPostRn, kPostLr, kPostVf, kPostDc, kPostFa, kPostLk, kPostTimers};
PostTimer gPost[kPostTimers], gPostAct[kPostTimers];   // whole run; motion windows (gActivePhase != 0), reset per loop
volatile uint64_t gPostRetireUs;
volatile uint32_t gBackEarly, gBackLate, gBackLateWhy, gBackOrdered;
// The flip copy-back's settlement (presentBackSettle below): the last submitted copy-back fence and the recovery count before
// it (gBackWatch*), the last one seen retired on ring 0 with no recovery since (gBackSettledFence), and how many GPU recoveries
// a retire found after its copy-back had already settled (fr: another job's hang, not the copy-back's; gBackForeign tells
// flipAsyncFinish to reset the display's damage history once).
volatile uint64_t gBackWatchFence, gBackSettledFence, gBackSettledUs;
volatile uint32_t gBackWatchRec, gBackForeignRec;
volatile bool gBackForeign;
// From the GPU interrupt and the vsync interrupt (lock-free): the last copy-back flipBackSubmit queued has retired on ring 0
// and no GPU recovery has started since it was submitted. Ring 1 must be unused (flipBackEarly's condition), so ring 0's
// retired fence orders it. A restart that strands a job and moves the retired fence past it counts the hang first
// (nativeAdrenoHangcheck), so the count is read after the fences: a fence forced past by a recovery is never taken as clean.
void presentBackSettle()
{
    const uint64_t fence = __atomic_load_n(&gBackWatchFence, __ATOMIC_ACQUIRE);
    if (!fence || __atomic_load_n(&gBackSettledFence, __ATOMIC_RELAXED) == fence) return;
    const uint32_t recoveries = gBackWatchRec;
    uint32_t f[4] = {};
    if (!native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]) || f[2] || int32_t(f[1] - uint32_t(fence)) < 0) return;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (native_adreno_recovery[0] != recoveries) return;
    // A newer copy-back published meanwhile: its count may be the one read above; leave it to the next interrupt.
    if (__atomic_load_n(&gBackWatchFence, __ATOMIC_ACQUIRE) != fence) return;
    __atomic_store_n(&gBackSettledUs, naNow(nullptr), __ATOMIC_RELAXED);
    __atomic_store_n(&gBackSettledFence, fence, __ATOMIC_RELEASE);
}
static void postNote(unsigned which, uint64_t us)
{
    if (which >= kPostTimers || us >= 1000000) return;
    PostTimer *const sets[2] = {&gPost[which], gActivePhase ? &gPostAct[which] : nullptr};
    for (PostTimer *t : sets) {
        if (!t) continue;
        t->sum = t->sum + us;
        t->n = t->n + 1;
        if (us > t->max) t->max = uint32_t(us);
    }
}
// "ls=n/mean/max ..." for the eight timers.
static void postFormat(char *out, size_t size, const PostTimer *t)
{
    static const char *const kNames[kPostTimers] = {"ls", "sr", "rn", "lr", "vf", "dc", "fa", "lk"};
    size_t used = 0;
    out[0] = 0;
    for (unsigned i = 0; i < kPostTimers && used < size; ++i) {
        const uint32_t n = t[i].n;
        const int w = snprintf(out + used, size - used, "%s%s=%u/%llu/%u", i ? " " : "", kNames[i], n,
                               (unsigned long long)(n ? t[i].sum / n : 0), t[i].max);
        if (w < 0) break;
        used += size_t(w);
    }
}
volatile uint64_t *backStamps() {return reinterpret_cast<volatile uint64_t *>(gSession.ncpu[4] + kPresentBackStampOffset);}
uint32_t gAoKhz = 19200;
// The monitor's `metal present` line: frames the A610 presented, copy-backs it did, frames refused (CPU path), deadline misses,
// recoveries during a job, submissions retried busy, imports and evictions, the last refusal (status, stage), time per frame.
volatile uint32_t gPresentFrames, gPresentBacks, gPresentRefused, gPresentTimeouts, gPresentRecovered, gPresentBusy,
    gPresentImports, gPresentEvictions, gPresentLastStatus, gPresentLastStage, gPresentMaxUs, gPresentLogs;
volatile uint64_t gPresentTotalUs, gPresentRetireUs;
volatile uint32_t gPresentRetireMaxUs;
enum : uint32_t {kStageOff = 1, kStageScanout, kStageSource, kStageBack, kStageGeometry, kStageIb, kStageSubmit, kStageWait,
                 kStageLate, kStageRecovered, kStageNoServer};

int presentRefuse(uint32_t stage, IOReturn status)
{
    gPresentRefused = gPresentRefused + 1;
    gPresentLastStage = stage;
    gPresentLastStatus = uint32_t(status);
    if (gPresentLogs < 16) {
        gPresentLogs = gPresentLogs + 1;
        GN_LOG("present refused stage=%u status=0x%x frames=%u refused=%u", stage, status, gPresentFrames, gPresentRefused);
    }
    return 0;
}

bool presentFree(uint64_t handle)
{
    NativeAdrenoAbiBoFree request{handle};
    return !handle || ucCall(gPresent.uc, NativeAdrenoMethodBoFree, &request, nullptr) == kIOReturnSuccess;
}

void scanFinish(bool done);   // gta4l-fb-scan-trace: the finished job's stamps against the scan (below)

// Waits for the job a gta4l-fb-gpu-async call left running, with the synchronous path's deadline, late wait and recovery check.
// 0 when it finished cleanly or there is none; otherwise the refusal stage, with the path off for good where the synchronous
// path turns it off.
uint32_t presentRetireOne(uint64_t fence, uint32_t recoveries, bool scanJob, bool backStamped, bool settled = false,
                          bool csBack = false);
// Whether the pending flip copy-back (fence) retired on ring 0 before any GPU recovery (presentBackSettle saw it).
bool presentBackSettled(uint64_t fence)
{
    return fence && gPresent.pendingFlipBack && __atomic_load_n(&gBackSettledFence, __ATOMIC_ACQUIRE) == fence;
}
uint32_t presentRetire()
{
    Present &p = gPresent;
    const uint64_t a = p.pendingFence, b = p.pendingFenceB;
    const uint32_t ra = p.pendingRecoveries, rb = p.pendingRecoveriesB;
    const bool backStamped = p.pendingBackStamped;
    const bool csBack = p.pendingFlipCs;
    const bool settled = !b && presentBackSettled(a);
    p.pendingFence = 0;
    p.pendingFenceB = 0;
    p.pendingBackStamped = false;
    p.pendingFlipBack = false;
    p.pendingFlipCs = false;
    // With gta4l-fb-present-thread the copy-back (a) carries no stamps and the scanout copy (b) does; with flipBackSubmit
    // (backStamped) the copy-back carries kPresentBackStampIova; otherwise one job (a).
    const uint32_t stage = a ? presentRetireOne(a, ra, !b && !backStamped, backStamped, settled, csBack) : 0;
    if (a) {
        for (auto &s : p.surf) if (s.writeFence == a) s.writeFence = 0;
    }
    if (stage) return stage;
    return b ? presentRetireOne(b, rb, true, false) : 0;
}
uint32_t presentRetireOne(uint64_t fence, uint32_t recoveries, bool scanJob, bool backStamped, bool settled, bool csBack)
{
    Present &p = gPresent;
    const uint64_t start = naNow(nullptr);
    NativeAdrenoAbiWaitFence wait{fence, uint64_t(gFbGpuTimeoutUs) * 1000};
    IOReturn status = ucCall(p.uc, NativeAdrenoMethodWaitFence, &wait, nullptr);
    if (status == kIOReturnTimeout) {
        gPresentTimeouts = gPresentTimeouts + 1;
        NativeAdrenoAbiWaitFence late{fence, kPresentLateUs * 1000};
        status = ucCall(p.uc, NativeAdrenoMethodWaitFence, &late, nullptr);
        GN_LOG("present timeout fence=%llu after=%uus then=0x%x (async)", (unsigned long long)fence, gFbGpuTimeoutUs, status);
    }
    const uint64_t took = naNow(nullptr) - start;
    gPresentRetireUs = gPresentRetireUs + took;
    if (took > gPresentRetireMaxUs) gPresentRetireMaxUs = uint32_t(took);
    if (status) {
        p.dead = true;   // it may still write the scanout and the surfaces: never submit again
        if (scanJob) scanFinish(false);
        return kStageLate;
    }
    if (native_adreno_recovery[0] != recoveries && settled) {
        // gta4l-fb-flip-back-wait=2 leaves the copy-back pending until the next flip's finish, a frame or an idle spell later.
        // It had retired before the recovery (presentBackSettle), so the hang was another job's (gpu116: copy 240 retired,
        // fence 241 hung, and this path turned GPU presentation off for good). Keep the path; the flip that finds this
        // reports its frame with ok 2 so the display copies whole frames until its damage history is rebuilt.
        gBackForeignRec = gBackForeignRec + 1;
        gBackForeign = true;
        if (gBackForeignRec <= 4)
            GN_LOG("present: GPU recovery after copy-back fence=%llu had retired; not this job's, presentation stays on",
                   (unsigned long long)fence);
    } else if (native_adreno_recovery[0] != recoveries) {
        gPresentRecovered = gPresentRecovered + 1;
        p.dead = true;
        if (scanJob) scanFinish(false);
        GN_LOG("present: GPU recovery during the job (fence=%llu, async); GPU presentation off", (unsigned long long)fence);
        return kStageRecovered;
    }
    if (backStamped && gSession.ncpu[4] && gAoKhz) {
        __asm__ volatile("dsb sy" ::: "memory");
        volatile uint64_t *st = backStamps();
        const uint64_t t0 = st[0], t1 = st[1];
        if (t0 && t1 >= t0) {
            const uint64_t us = (t1 - t0) * 1000ull / gAoKhz;
            if (us < 1000000) {
                gFlipBackCpJobs = gFlipBackCpJobs + 1;
                gFlipBackCpUs = gFlipBackCpUs + us;
                if (us > gFlipBackCpMaxUs) gFlipBackCpMaxUs = uint32_t(us);
                if (csBack) {
                    gPresentCsCpJobs = gPresentCsCpJobs + 1;
                    gPresentCsCpUs = gPresentCsCpUs + us;
                    if (us > gPresentCsCpMaxUs) gPresentCsCpMaxUs = uint32_t(us);
                }
            }
        }
    }
    if (scanJob) scanFinish(true);
    return 0;
}

// Imports desc's first `bytes` and maps them at iova (GPU read and write, non-coherent). 0 and no handle on failure.
IOReturn presentImport(IOMemoryDescriptor *desc, uint64_t bytes, uint64_t iova, uint64_t *handle)
{
    *handle = 0;
    uint64_t imported = 0;
    IOReturn status = native_adreno_kernel_import(gPresent.uc, desc, bytes, 0, &imported);
    if (!status) {
        NativeAdrenoAbiBoMap map{imported, iova, 3, 0, 2, 0};
        NativeAdrenoAbiBoMapReply reply{};
        status = ucCall(gPresent.uc, NativeAdrenoMethodBoMap, &map, &reply);
    }
    if (status) {
        (void)presentFree(imported);
        return status;
    }
    gPresentImports = gPresentImports + 1;
    *handle = imported;
    return kIOReturnSuccess;
}

// The slot holding desc with at least `need` bytes mapped, importing it into a free slot or the least recently used one.
// Null when it cannot: the frame then goes to the CPU. A slot whose free fails (a job still holds it) stays as it was.
PresentSurface *presentSurface(IOMemoryDescriptor *desc, uint64_t need, IOReturn *status)
{
    Present &p = gPresent;
    PresentSurface *slot = nullptr;
    for (auto &s : p.surf) if (s.desc == desc) slot = &s;
    if (slot && slot->bytes >= need) {slot->use = ++p.clock; return slot;}
    if (!slot) for (auto &s : p.surf) if (!s.desc) {slot = &s; break;}
    if (!slot) {
        slot = &p.surf[0];
        for (auto &s : p.surf) if (s.use < slot->use) slot = &s;
    }
    if (slot->desc) {
        if (!presentFree(slot->handle)) {*status = kIOReturnBusy; return nullptr;}
        OSSafeReleaseNULL(slot->wcMap);
        slot->desc->release();
        *slot = PresentSurface{};
        gPresentEvictions = gPresentEvictions + 1;
    }
    const uint64_t length = desc->getLength() & ~uint64_t(4095);
    const uint64_t bytes = (need + 4095) & ~uint64_t(4095);
    if (bytes > length || bytes > kPresentSlotBytes) {*status = kIOReturnNoSpace; return nullptr;}
    uint64_t handle = 0;
    *status = presentImport(desc, bytes, kPresentSurfaceIova + uint64_t(slot - p.surf) * kPresentSlotBytes, &handle);
    if (*status) return nullptr;
    desc->retain();
    *slot = PresentSurface{desc, handle, bytes, ++p.clock, 0, nullptr};
    return slot;
}

// Lazily maps a PresentSurface read-only write-combined for async display verification (only created when verify != nullptr).
const void *presentWcMap(PresentSurface *s, uint64_t need)
{
    if (!s || !s->desc) return nullptr;
    if (s->wcMap && s->wcMap->getLength() >= need)
        return reinterpret_cast<const void *>(s->wcMap->getVirtualAddress());
    OSSafeReleaseNULL(s->wcMap);
    IOMemoryMap *map = s->desc->createMappingInTask(kernel_task, 0,
        kIOMapAnywhere | kIOMapReadOnly | kIOMapWriteCombineCache);
    if (!map || !map->getVirtualAddress() || map->getLength() < need) {
        OSSafeReleaseNULL(map);
        return nullptr;
    }
    s->wcMap = map;
    return reinterpret_cast<const void *>(map->getVirtualAddress());
}

uint64_t presentIova(const PresentSurface *s)
{
    return kPresentSurfaceIova + uint64_t(s - gPresent.surf) * kPresentSlotBytes;
}

// Whether desc already holds a slot with `need` bytes mapped, so presentSurface neither imports nor evicts for it.
bool presentResident(IOMemoryDescriptor *desc, uint64_t need)
{
    for (const auto &s : gPresent.surf) if (s.desc == desc) return s.bytes >= need;
    return false;
}

// The flip copy-back (pendingFence from flipBackSubmit, nothing else pending) retired with gPresent.lock dropped for the
// wait; the lock is held on entry and on return. Only for flipAsyncFinish while gAsync is not idle: every other user of the
// slots, the IB and the pending fences drains the flip first (flipAsyncDrain), so nothing submits, evicts or retires meanwhile.
// Anything else pending goes to presentRetire under the lock.
uint32_t presentRetireUnlocked()
{
    Present &p = gPresent;
    if (!p.pendingFence || !p.pendingFlipBack || p.pendingFenceB) return presentRetire();
    const uint64_t fence = p.pendingFence;
    const uint32_t recoveries = p.pendingRecoveries;
    const bool stamped = p.pendingBackStamped;
    const bool csBack = p.pendingFlipCs;
    const bool settled = presentBackSettled(fence);
    p.pendingFence = 0;
    p.pendingBackStamped = false;
    p.pendingFlipBack = false;
    p.pendingFlipCs = false;
    IOLockUnlock(p.lock);
    const uint32_t stage = presentRetireOne(fence, recoveries, false, stamped, settled, csBack);
    IOLockLock(p.lock);
    for (auto &s : p.surf) if (s.writeFence == fence) s.writeFence = 0;
    return stage;
}

// gta4l-fb-flip-back-wait=2: whether the swap whose copy-back (fence) writes dst may retire before that copy has run. The
// compositor then gets dst back while the A610 may still be writing it, which is safe only while every access to dst that
// could conflict with the copy is ordered behind it:
// - GPU writers and readers. NativeAdreno attaches one ring on this board (NativeAdrenoSubmit::attach; setPreemption is never
//   called), so the compositor's jobs and the kernel's copy-back share ring 0 and the CP runs them in submission order; the
//   copy-back ends with a colour CCU flush and a WFI, and its CACHE_FLUSH_TS fence follows it, before the CP starts the next
//   job. A compositor job that renders into dst (or samples it) is submitted after the swap retires, so after the copy: it can
//   neither be overwritten by the copy nor read the surface half-copied. native_adreno_both_rings_fences must show ring 1
//   unused (r1_sub 0) and the copy on ring 0 (r0_sub at or past its fence), or the swap waits.
// - Who writes dst. Adreno740's producer table (native_adreno_surface_fence: (phys0, bytes) -> ring, last write fence,
//   generation, the ring's completed fence; it records userspace jobs only, never the kernel's copy-back) must know dst, with
//   its last userspace write on ring 0, older than the copy and completed. A surface it does not know (never GPU-written,
//   evicted from its 64 entries, invalidated by a recovery) may have a CPU or other producer, so the swap waits.
// - CPU access. gta4l-fb-gpu=2 maintains dst's CPU caches when the job completes (scoped import mode 3), a CPU-side step the
//   compositor must not overtake, so it waits. Every CPU access of the display's own (the verify hook, the CPU copy path, the
//   synchronous present) retires the copy first (flipAsyncFinish, gta4l_gpu_swap_wait, presentLocked).
// - Slots and the IB. The pending fence stays in gPresent (pendingFence, dst's writeFence) until the next presentRetire:
//   flipAsyncLocked retires it before any import or eviction and before a flip of dst itself is armed on an older fence, and
//   flipAsyncFinish before the next verify and the next copy-back overwrite the IB. A late or recovered copy is found there
//   and turns the path off as before (that frame's done() reports 2, so the display resets the damage history).
// 0 when it may; otherwise the failed condition (1 mode, 2 rings, 3 unknown producer, 4 producer ring or order, 5 producer
// still running).
uint32_t flipBackEarly(const PresentSurface *dst, uint64_t fence)
{
    if (gFbGpu != 1 || !dst || !dst->desc) return 1;
    uint32_t f[4] = {};
    if (!native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]) || f[2] || int32_t(f[0] - uint32_t(fence)) < 0)
        return 2;
    if (!&native_adreno_surface_fence) return 3;
    IOByteCount segLen = 0;
    const addr64_t phys0 = dst->desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    uint32_t ring = 0, wrote = 0, gen = 0, hwDone = 0;
    if (!phys0 || !native_adreno_surface_fence(uint64_t(phys0), dst->desc->getLength(), &ring, &wrote, &gen, &hwDone))
        return 3;
    if (ring != 0 || int32_t(uint32_t(fence) - wrote) <= 0) return 4;
    if (int32_t(hwDone - wrote) < 0) return 5;
    return 0;
}

// Whether the render server holds a GPU connection: without one its frames are drawn by the CPU, whose cached writes the A610
// would not see, so those go to the CPU path.
bool presentServerLive()
{
    const unsigned rows = native_adreno_client_rows < 16 ? native_adreno_client_rows : 16;
    for (unsigned i = 0; i < rows; ++i) {
        const Gta4lClientRecord &c = native_adreno_client_log[i];
        if (!strncmp(c.name, "backboardd", sizeof c.name)) return c.opens > c.closes;
    }
    return false;
}

// At publication: the kernel connection and its IB BO with a write-combined kernel view.
void presentWorker(void *, wait_result_t);   // gta4l-fb-present-thread (below)
void presentOpen()
{
    Present &p = gPresent;
    PE_parse_boot_argn("gta4l-nm-work", &gWork, sizeof gWork);
    if (gWork != 1 && gWork != 2) gWork = 0;
    if (!gWork2Lock) gWork2Lock = IOSimpleLockAlloc();
    PE_parse_boot_argn("gta4l-fb-gpu", &gFbGpu, sizeof gFbGpu);
    PE_parse_boot_argn("gta4l-fb-gpu-timeout-us", &gFbGpuTimeoutUs, sizeof gFbGpuTimeoutUs);
    PE_parse_boot_argn("gta4l-fb-gpu-async", &gFbGpuAsync, sizeof gFbGpuAsync);
    PE_parse_boot_argn("gta4l-fb-vsync", &gFbVsync, sizeof gFbVsync);
    PE_parse_boot_argn("gta4l-fb-present-thread", &gFbPresentThread, sizeof gFbPresentThread);
    PE_parse_boot_argn("gta4l-fb-vsync-bands", &gFbVsyncBands, sizeof gFbVsyncBands);
    PE_parse_boot_argn("gta4l-fb-wide", &gFbWide, sizeof gFbWide);
    if (gFbWide > 2) gFbWide = 0;
    PE_parse_boot_argn("gta4l-fb-cs", &gFbCs, sizeof gFbCs);
    if (gFbCs > 1) gFbCs = 0;
    PE_parse_boot_argn("gta4l-fb-vsync-flip", &gFbVsyncFlip, sizeof gFbVsyncFlip);
    PE_parse_boot_argn("gta4l-fb-scan-trace", &gFbScanTrace, sizeof gFbScanTrace);
    PE_parse_boot_argn("gta4l-fb-flip", &gFbFlip, sizeof gFbFlip);
    PE_parse_boot_argn("gta4l-fb-flip-async", &gFbFlipAsync, sizeof gFbFlipAsync);
    const bool backWaitGiven = PE_parse_boot_argn("gta4l-fb-flip-back-wait", &gFbFlipBackWait, sizeof gFbFlipBackWait);
    if (gFbFlipBackWait > 2) gFbFlipBackWait = 1;
    PE_parse_boot_argn("gta4l-fb-flip-exact-fence", &gFbFlipExactFence, sizeof gFbFlipExactFence);
    {
        // The damage checker turns the back wait on only when gta4l-fb-flip-back-wait is absent: an explicit value (0 included)
        // is kept, so the checker's cost can be measured with and without the wait.
        uint32_t dmgCheck = 0;
        if (!backWaitGiven && PE_parse_boot_argn("gta4l-fb-damage-check", &dmgCheck, sizeof dmgCheck) && dmgCheck == 1)
            gFbFlipBackWait = 1;
    }
    if (!gFbVsyncBands || gFbVsyncBands > GTA4L_PRESENT_MAX_STRIPS) gFbVsyncBands = 16;
    if (gFbVsyncFlip > 2) gFbVsyncFlip = 2;
    if (gFbGpuTimeoutUs < 1000 || gFbGpuTimeoutUs > 1000000) gFbGpuTimeoutUs = 50000;
    if (!gFbGpu || p.uc) return;
    if (gFbGpu > 2) gFbGpu = 1;
    IOService *svc = native_adreno_published_service();
    p.lock = IOLockAlloc();
    constexpr UInt32 kPluginOpenType = 0x4147;   // NativeAdrenoPublish.cpp NativeAdrenoPluginOpenType
    IOReturn status = svc && p.lock ? svc->newUserClient(kernel_task, nullptr, kPluginOpenType, nullptr, &p.uc) : kIOReturnNotReady;
    NativeAdrenoAbiBoAlloc alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ib{};
    if (!status && p.uc) status = ucCall(p.uc, NativeAdrenoMethodBoAlloc, &alloc, &ib);
    if (!status) {
        p.ibHandle = ib.handle;
        NativeAdrenoAbiBoMap map{ib.handle, kPresentIbIova, 1, 0, 2, 0};
        NativeAdrenoAbiBoMapReply reply{};
        status = ucCall(p.uc, NativeAdrenoMethodBoMap, &map, &reply);
    }
    NativeAdrenoAbiBoCpuMap cpu{ib.handle};
    NativeAdrenoAbiBoCpuMapReply view{};
    if (!status) status = ucCall(p.uc, NativeAdrenoMethodBoCpuMap, &cpu, &view);
    IOOptionBits options = 0;
    if (!status) status = p.uc->clientMemoryForType(view.token, &options, &p.ibDesc);
    if (!status && p.ibDesc) p.ibMap = p.ibDesc->createMappingInTask(kernel_task, 0, options);
    if (!status && p.ibMap) p.ib = reinterpret_cast<volatile uint32_t *>(p.ibMap->getVirtualAddress());
    if (status || !p.ib) {
        // Never used: the connection stays open with whatever it holds; the display keeps its CPU copy.
        p.dead = true;
        GN_LOG("present open failed status=0x%x uc=%d ib=%d", status, p.uc != nullptr, p.ib != nullptr);
        return;
    }
    if (gFbCs) {
        // The fixed shader is uploaded once into its own 4 KiB BO; any failure leaves csHandle 0 and flipBackSubmit falls
        // back to the A2D copy for the boot.
        IOReturn csStatus = kIOReturnNotReady;
        NativeAdrenoAbiBoAlloc csAlloc{4096, 12, 0};
        NativeAdrenoAbiBoAllocReply csReply{};
        if (p.uc) csStatus = ucCall(p.uc, NativeAdrenoMethodBoAlloc, &csAlloc, &csReply);
        uint64_t csHandle = 0;
        if (!csStatus && csReply.handle) csHandle = csReply.handle;
        if (!csStatus && csHandle) {
            NativeAdrenoAbiBoMap map{csHandle, kPresentCsIova, 1, 0, 2, 0};
            NativeAdrenoAbiBoMapReply mapReply{};
            csStatus = ucCall(p.uc, NativeAdrenoMethodBoMap, &map, &mapReply);
        }
        NativeAdrenoAbiBoCpuMap csCpu{csHandle};
        NativeAdrenoAbiBoCpuMapReply csView{};
        if (!csStatus && csHandle) csStatus = ucCall(p.uc, NativeAdrenoMethodBoCpuMap, &csCpu, &csView);
        IOMemoryDescriptor *csDesc = nullptr;
        IOOptionBits csOptions = 0;
        if (!csStatus && csHandle) csStatus = p.uc->clientMemoryForType(csView.token, &csOptions, &csDesc);
        IOMemoryMap *csMap = nullptr;
        if (!csStatus && csDesc) csMap = csDesc->createMappingInTask(kernel_task, 0, csOptions);
        if (!csStatus && csMap) {
            volatile uint32_t *cs = reinterpret_cast<volatile uint32_t *>(csMap->getVirtualAddress());
            if (!cs) csStatus = kIOReturnNoMemory;
            else {
                for (uint32_t i = 0; i < GTA4L_CS_SIZEDWORDS; ++i) cs[i] = gta4l_cs_bin[i];
                __asm__ volatile("dsb sy" ::: "memory");
                for (uint32_t i = 0; i < GTA4L_CS_SIZEDWORDS; ++i)
                    if (cs[i] != gta4l_cs_bin[i]) { csStatus = kIOReturnIOError; break; }
            }
        }
        if (csStatus || !csMap) {
            GN_LOG("present cs unavailable status=0x%x fallback=a2d", csStatus);
            if (csMap) csMap->release();
            if (csDesc) csDesc->release();
            if (csHandle) presentFree(csHandle);
        } else {
            p.csHandle = csHandle;
            p.csDesc = csDesc;
            p.csMap = csMap;
            GN_LOG("present cs shader iova=%llx words=%u", (unsigned long long)kPresentCsIova, GTA4L_CS_SIZEDWORDS);
        }
    }
    GN_LOG("present open mode=%u timeout=%uus async=%u thread=%u ib=%llx", gFbGpu, gFbGpuTimeoutUs, gFbGpuAsync, gFbPresentThread,
           (unsigned long long)kPresentIbIova);
    if (gFbPresentThread) {
        thread_t worker = THREAD_NULL;
        if (kernel_thread_start(presentWorker, nullptr, &worker) == KERN_SUCCESS) {
            thread_deallocate(worker);
            gPresentWorkerStarted = true;
        } else {
            gFbPresentThread = 0;
        }
    }
}

// Tear-free start (gta4l-fb-vsync=1, default 0). The panel takes the GOP framebuffer once per refresh (video mode, 1200x2000 at
// 60 Hz, 2116 lines of 7.876 us), and the job's scanout copy, which runs first, writes it about three times faster than that.
// A refresh shows parts of two frames when the copy writes some of its rows before the display fetches them and others after.
// It does not when the copy starts late enough in refresh n that the fetch passes every row before the copy reaches it, and
// early enough that every row is written before refresh n + 1 fetches it. The scan position is the DPU's INTF_1 line counter
// (upstream dpu_6_3_sm6115.h: mdp 0x05e01000 + 0x6a800; dpu_hw_intf.c offsets), read only, with the mapping and the clock gate
// of gta4l-mdp-probe; the timing comes from its programmed HSYNC_CTL, VSYNC_PERIOD_F0 and DISPLAY_V_START/END_F0.
// gpu76/gpu77o waited for active row 1340 with one top-to-bottom copy and the owner saw no less tearing. The stock XBL display
// sets this panel up with PanelOrientation 2 (Panel_hx83102e_djn_jdi_video.xml), a vertical flip: if the pipe fetches the frame
// bottom to top, a top-to-bottom copy meets the fetch wherever it starts (gta4l_present_scan_tear). So the scanout copy now
// runs in gta4l-fb-vsync-bands bands (default 16) in the pipe's fetch order, bottom band first when SSPP_SRC_OP_MODE has
// FLIP_UD (pipeRead below; gta4l-fb-vsync-flip=0|1 overrides it), and the start window comes from the band model
// (gta4l_present_scan_window) with the scanout copy times and the submission lags the job's own always-on stamps measured
// (scanFinish). The wait sleeps on the compositor's swap thread, at most about one refresh.
volatile uint32_t gVsyncWaits, gVsyncNow, gVsyncMaxUs;
volatile uint64_t gVsyncWaitUs;
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);   // as Gta4lDsiBrightness.c
struct Scan {vm_offset_t intf; uint32_t total, start, end, lineNs; bool ready, failed;};
Scan gScan;
uint32_t scanRead(uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(gScan.intf + 0x800 + off);}
bool scanInit()
{
    Scan &c = gScan;
    if (c.ready || c.failed) return c.ready;
    c.failed = true;
    const gta4l_gpu_native_io *io = gSession.io;
    const uint32_t gccAhb = io ? ccRead(io->gcc, io->gcc_bytes, 0x1700c) : 0xdeadu;
    if (!io || gccAhb == 0xdeadu || !(gccAhb & 1u) || ((gccAhb & 0x80000000u) && !(gccAhb & 2u))) return false;
    const vm_offset_t dispcc = ml_io_map(0x05f02000u, 0x1000u);
    if (!dispcc) return false;
    const uint32_t ahb = *reinterpret_cast<volatile uint32_t *>(dispcc + 0x044), mdp = *reinterpret_cast<volatile uint32_t *>(dispcc + 0x008);
    if ((ahb | mdp) & 0x80000000u) return false;
    c.intf = ml_io_map(0x05e6b000u, 0x1000u);
    if (!c.intf) return false;
    const uint32_t hper = scanRead(0x008) >> 16, vper = scanRead(0x00c), dvs = scanRead(0x01c), dve = scanRead(0x024);
    if (!(scanRead(0x000) & 1u) || hper < 100 || vper < hper * 1000 || dve <= dvs) {
        GN_LOG("present vsync off: en=%08x hsync=%u vper=%u dvs=%u dve=%u", scanRead(0x000), hper, vper, dvs, dve);
        return false;
    }
    c.total = vper / hper;
    c.start = dvs / hper;
    c.end = dve / hper;
    c.lineNs = uint32_t(1000000000ull / 60u / c.total);
    c.ready = c.end > c.start && c.end <= c.total;
    c.failed = !c.ready;
    GN_LOG("present vsync total=%u active=%u..%u line=%uns ready=%d", c.total, c.start, c.end, c.lineNs, c.ready);
    return c.ready;
}
// Scan trace (gta4l-fb-scan-trace=1, default 0): where the scan was while the A610 wrote the scanout, to tell scan-out tearing
// from the job's timing and from compositor artifacts. Read only, through the gta4l-fb-vsync mapping and clock checks.
// Once: the DPU source pipe that scans the GOP framebuffer. SM6115 has one CTL and two pipes (upstream dpu_6_3_sm6115.h: mdp
// 0x05e01000, CTL_0 + 0x1000, VIG0 + 0x4000, DMA0 + 0x24000); CTL_LAYER(LM_0) (+ 0x000) stages VIG0 in bits 2:0 and DMA0 in
// bits 20:18, CTL_LAYER_EXT (+ 0x040) adds bits 0 and 16 (dpu_hw_ctl.c ctl_blend_config); the pipe's SRC_SIZE + 0x00, SRC0_ADDR
// + 0x14, SRC_YSTRIDE0 + 0x24, SRC_FORMAT + 0x30 and SRC_OP_MODE + 0x38, FLIP_LR bit 13 and FLIP_UD bit 14 (dpu_hw_sspp.c;
// a flipped pipe keeps the frame's first-row address). The stock XBL display set the panel up from
// Panel_hx83102e_djn_jdi_video.xml (the timing INTF_1 runs: h 20/20/12, v 70/38/8), whose PanelOrientation is 2: if that is
// FLIP_UD, the pipe fetches the frame bottom to top and a top-to-bottom copy meets the scan wherever it starts. With it,
// INTF_1's CONFIG (+ 0x004, bit 31 programmable fetch) and PROG_FETCH_START (+ 0x170): how far ahead of the line counter the
// pipe may fetch.
// Per job: the line counter, the GPU always-on counter (NativeAdrenoTimer, CP_ALWAYS_ON_COUNTER) and the uptime, read together
// just before and just after the submission, and the job's own always-on stamps (Gta4lGpuPresent.h). At retire: where the scan
// was when the scanout copy started and ended, and which refreshes the scan model (gta4l_present_scan_tear, row-by-row copy,
// no fetch lead) shows with parts of two frames, for the pipe's orientation and for the other one, and at which active row the
// first torn refresh changes frame. The first eight jobs are logged; the monitor logs totals and the last four.
// gta4l-fb-vsync reads the pipe too (its band order follows the fetch) and stamps every job as well: its start window needs the
// measured copy times and lags.
struct Pipe {uint32_t layer, ext, which, size, addr, stride, format, op; int flipUd;};   // which: 1 VIG0, 2 DMA0, 0 not found
Pipe gPipe{0, 0, 0, 0, 0, 0, 0, 0, -1};
bool gPipeRead;
void pipeRead(uint64_t scanoutPhys, uint64_t scanoutBytes)
{
    Pipe &q = gPipe;
    gPipeRead = true;
    auto rd = [](vm_offset_t base, uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(base + off);};
    const vm_offset_t ctl = ml_io_map(0x05e02000u, 0x1000u);
    if (!ctl) {GN_LOG("present scan pipe: ctl map failed"); return;}
    q.layer = rd(ctl, 0x000);
    q.ext = rd(ctl, 0x040);
    const bool staged[2] = {(q.layer & 7u) || (q.ext & 1u), ((q.layer >> 18) & 7u) || ((q.ext >> 16) & 1u)};
    static const uint32_t bases[2] = {0x05e05000u, 0x05e25000u};
    for (unsigned i = 0; i < 2 && !q.which; ++i) {
        // Only a staged pipe is read: it is fetching, so its registers are clocked.
        if (!staged[i]) continue;
        const vm_offset_t sspp = ml_io_map(bases[i], 0x1000u);
        if (!sspp) continue;
        const uint32_t addr = rd(sspp, 0x14);
        if (addr < scanoutPhys || addr >= scanoutPhys + scanoutBytes) {
            GN_LOG("present scan pipe %u addr=%08x: not the scanout", i, addr);
            continue;
        }
        q = Pipe{q.layer, q.ext, i + 1, rd(sspp, 0x00), addr, rd(sspp, 0x24), rd(sspp, 0x30), rd(sspp, 0x38), 0};
        q.flipUd = int((q.op >> 14) & 1u);
    }
    GN_LOG("present scan pipe=%s layer=%08x ext=%08x size=%08x addr=%08x stride=%08x format=%08x op=%08x flip_ud=%d flip_lr=%u "
           "intf_config=%08x prog_fetch=%08x", q.which == 1 ? "vig0" : q.which == 2 ? "dma0" : "none", q.layer, q.ext, q.size,
           q.addr, q.stride, q.format, q.op, q.flipUd, (q.op >> 13) & 1u, scanRead(0x004), scanRead(0x170));
}
struct ScanSample {uint64_t ns, ao; uint32_t pos;};   // pos: lines after the current refresh's first active line
struct ScanJob {ScanSample pre, post; uint32_t rows, strips; bool bottomUp, armed;};
ScanJob gScanJob;
ScanSample gScanFirst;   // the always-on counter's rate against the uptime
volatile uint32_t gScanJobs, gScanBad, gScanClean, gScanTorn[3], gScanAltTorn, gScanHist[9], gScanAt[8], gScanLagMaxUs,
    gScanCopyMinUs = ~0u, gScanCopyMaxUs, gScanAoKhz;
volatile uint64_t gScanLagUs, gScanCopyUs, gScanBackUs, gScanKickUs;
char gScanLast[4][40];
unsigned gScanLastAt;
volatile uint64_t *scanStamps() {return reinterpret_cast<volatile uint64_t *>(gSession.ncpu[4] + kPresentStampOffset);}
bool scanSample(ScanSample *s)
{
    const Scan &c = gScan;
    uint64_t ao = 0;
    // The three reads within a few microseconds of each other.
    const boolean_t on = ml_set_interrupts_enabled(FALSE);
    const uint32_t line = scanRead(0x0b0);
    const IOReturn status = gTimer ? gTimer->read(&ao) : kIOReturnNotReady;
    const uint64_t t = mach_absolute_time();
    ml_set_interrupts_enabled(on);
    absolutetime_to_nanoseconds(t, &s->ns);
    s->ao = ao;
    s->pos = (line % c.total + c.total - c.start) % c.total;
    return !status && ao;
}
// The band order gta4l-fb-vsync uses: bottom band first when the pipe flips the frame vertically (or gta4l-fb-vsync-flip=1).
bool scanFlip() {return gFbVsyncFlip < 2 ? gFbVsyncFlip == 1 : gPipe.flipUd > 0;}
// The last kScanKeep scanout copy times and submission lags (ns) the stamps measured, for the start window: the fastest copy
// bounds its start, the slowest its end, and the CPU submits early enough for the longest lag and late enough for the shortest.
// Until four jobs are measured, a wide guess: 2.5..7 ms (gpu69: two copies in about 11 ms at 320 MHz) and 50..500 us.
constexpr unsigned kScanKeep = 16;
constexpr uint64_t kScanLagCapNs = 2000000;   // one job queued behind another client's work does not close the window
struct ScanStats {uint32_t copyNs[kScanKeep], lagNs[kScanKeep]; unsigned count;};
ScanStats gScanStats;
void scanKeep(uint64_t copyNs, uint64_t lagNs)
{
    ScanStats &t = gScanStats;
    const unsigned i = t.count++ % kScanKeep;
    t.copyNs[i] = uint32_t(copyNs < 1000000000ull ? copyNs : 1000000000ull);
    t.lagNs[i] = uint32_t(lagNs < kScanLagCapNs ? lagNs : kScanLagCapNs);
}
void scanRange(uint64_t *copyMin, uint64_t *copyMax, uint64_t *lagMin, uint64_t *lagMax)
{
    const ScanStats &t = gScanStats;
    if (t.count < 4) {*copyMin = 2500000; *copyMax = 7000000; *lagMin = 50000; *lagMax = 500000; return;}
    *copyMin = *lagMin = ~0ull;
    *copyMax = *lagMax = 0;
    for (unsigned i = 0; i < (t.count < kScanKeep ? t.count : kScanKeep); ++i) {
        if (t.copyNs[i] < *copyMin) *copyMin = t.copyNs[i];
        if (t.copyNs[i] > *copyMax) *copyMax = t.copyNs[i];
        if (t.lagNs[i] < *lagMin) *lagMin = t.lagNs[i];
        if (t.lagNs[i] > *lagMax) *lagMax = t.lagNs[i];
    }
}
// Just before the submission: the stamps cleared (a missing one stays 0) and the first sample.
void scanArm(uint32_t rows, uint32_t strips, bool bottomUp)
{
    ScanJob &j = gScanJob;
    volatile uint64_t *st = scanStamps();
    for (unsigned i = 0; i < GTA4L_PRESENT_STAMPS; ++i) st[i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    j.rows = rows;
    j.strips = strips;
    j.bottomUp = bottomUp;
    j.armed = scanSample(&j.pre);
    if (j.armed && !gScanFirst.ao) gScanFirst = j.pre;
}
void scanFinish(bool done)
{
    ScanJob &j = gScanJob;
    if (!j.armed) return;
    j.armed = false;
    if (!done) return;
    const Scan &c = gScan;
    volatile uint64_t *st = scanStamps();
    const uint64_t a = st[0], b = st[1], e = st[2];
    if (!a || b < a || e < b || a < j.pre.ao || a - j.pre.ao > uint64_t(gAoKhz) * 1000u) {gScanBad = gScanBad + 1; return;}
    // The always-on counter's rate (19.2 MHz expected) once two samples are 2 s apart; an implausible one is logged, not used.
    if (j.pre.ns > gScanFirst.ns + 2000000000ull && j.pre.ao > gScanFirst.ao) {
        const uint64_t khz = (j.pre.ao - gScanFirst.ao) * 1000000ull / (j.pre.ns - gScanFirst.ns);
        gScanAoKhz = uint32_t(khz);
        if (khz >= 15000 && khz <= 25000) gAoKhz = uint32_t(khz);
    }
    const uint32_t khz = gAoKhz;
    auto ns = [khz](uint64_t ticks) {return ticks * 1000000ull / khz;};
    const uint64_t lag = ns(a - j.pre.ao), copy = ns(b - a), backNs = ns(e - b), kick = j.post.ns - j.pre.ns;
    const uint64_t frame = uint64_t(c.total) * c.lineNs, start = (uint64_t(j.pre.pos) * c.lineNs + lag) % frame;
    const uint32_t startLine = uint32_t(start / c.lineNs), endLine = uint32_t((start + copy) % frame / c.lineNs);
    const uint32_t active = c.end - c.start + 1;
    // The pipe's own orientation where it was read (gta4l-fb-vsync-flip may differ from it), the job's bands.
    const int flip = gPipe.flipUd >= 0 ? gPipe.flipUd : scanFlip();
    const gta4l_present_scan model{j.rows < active ? j.rows : active, c.total, c.lineNs, 0, flip, j.strips, j.bottomUp};
    gta4l_present_scan other = model;
    other.flip_ud = !model.flip_ud;
    uint32_t at = 0, otherAt = 0;
    const uint32_t torn = gta4l_present_scan_tear(&model, start, copy, &at);
    const uint32_t otherTorn = gta4l_present_scan_tear(&other, start, copy, &otherAt);
    scanKeep(copy, lag);
    gScanJobs = gScanJobs + 1;
    gScanKickUs = gScanKickUs + kick / 1000;
    gScanLagUs = gScanLagUs + lag / 1000;
    if (lag / 1000 > gScanLagMaxUs) gScanLagMaxUs = uint32_t(lag / 1000);
    gScanCopyUs = gScanCopyUs + copy / 1000;
    if (copy / 1000 < gScanCopyMinUs) gScanCopyMinUs = uint32_t(copy / 1000);
    if (copy / 1000 > gScanCopyMaxUs) gScanCopyMaxUs = uint32_t(copy / 1000);
    gScanBackUs = gScanBackUs + backNs / 1000;
    for (unsigned r = 0; r < 3; ++r) if (torn & (1u << r)) gScanTorn[r] = gScanTorn[r] + 1;
    if (!torn) gScanClean = gScanClean + 1;
    else {
        // The frame row the tear shows at (the frame's top first, as it appears on the panel).
        const uint32_t row = model.flip_ud ? model.rows - 1u - at : at, bin = row * 8u / model.rows;
        gScanAt[bin] = gScanAt[bin] + 1;
    }
    if (otherTorn) gScanAltTorn = gScanAltTorn + 1;
    gScanHist[startLine / 256 < 9 ? startLine / 256 : 8] = gScanHist[startLine / 256 < 9 ? startLine / 256 : 8] + 1;
    snprintf(gScanLast[gScanLastAt++ & 3], sizeof gScanLast[0], "%u-%u:%x@%u", startLine, endLine, torn, at);
    if (gScanJobs <= 8)
        GN_LOG("present scan n=%u pre=%u post=%u kick=%lluus start=%u end=%u lag=%lluus copy=%lluus back=%lluus torn=%x at=%u "
               "flip_ud=%d alt=%x@%u", gScanJobs, j.pre.pos, j.post.pos, (unsigned long long)(kick / 1000), startLine, endLine,
               (unsigned long long)(lag / 1000), (unsigned long long)(copy / 1000), (unsigned long long)(backNs / 1000), torn,
               at, gPipe.flipUd, otherTorn, otherAt);
}

// The wait for gta4l-fb-vsync. [lo, hi] is where the copy may start (ns after the first active line); kScanLeadLines is how far
// ahead of the line counter the pipe may fetch (upstream prog_fetch_lines_worst_case for SM6115), and kScanMarginLines on each
// side covers the band boundaries and the even-rate model. The CPU submits inside [lo - shortest lag, hi - longest lag], with
// both margins; it sleeps until that opens when the scan is outside it. A late wake-up still goes if the copy then starts
// inside [lo, hi] with the shortest lag; otherwise it waits once more, then goes anyway.
constexpr uint32_t kScanLeadLines = 24, kScanMarginLines = 16;
volatile uint32_t gVsyncRetries, gVsyncNone, gVsyncLo, gVsyncHi, gVsyncCopyMinUs, gVsyncCopyMaxUs, gVsyncLagMinUs,
    gVsyncLagMaxUs;
void scanWait(const gta4l_present_scan &model)
{
    const Scan &c = gScan;
    const int64_t line = c.lineNs, frame = int64_t(c.total) * line, margin = int64_t(kScanMarginLines) * line;
    uint64_t copyMin, copyMax, lagMin, lagMax;
    scanRange(&copyMin, &copyMax, &lagMin, &lagMax);
    gVsyncCopyMinUs = uint32_t(copyMin / 1000);
    gVsyncCopyMaxUs = uint32_t(copyMax / 1000);
    gVsyncLagMinUs = uint32_t(lagMin / 1000);
    gVsyncLagMaxUs = uint32_t(lagMax / 1000);
    int64_t lo = 0, hi = 0;
    if (!gta4l_present_scan_window(&model, copyMin, copyMax, &lo, &hi) || hi - lo < 2 * margin) {
        // No start keeps every row on one side of the fetch (one band on a flipped pipe, or copy times too far apart): no wait.
        gVsyncNone = gVsyncNone + 1;
        return;
    }
    gVsyncLo = uint32_t(lo / line);
    gVsyncHi = uint32_t(hi / line);
    const int64_t a = lo + margin - int64_t(lagMin), late = hi - margin - int64_t(lagMin) - a;
    const int64_t fit = hi - margin - int64_t(lagMax) - a > 0 ? hi - margin - int64_t(lagMax) - a : 0;
    const uint64_t t0 = naNow(nullptr);
    unsigned waits = 0;
    for (;;) {
        const int64_t pos = int64_t((scanRead(0x0b0) % c.total + c.total - c.start) % c.total) * line;
        const int64_t into = ((pos - a) % frame + frame) % frame;   // ns since the CPU window last opened
        if (into <= (waits ? late : fit) || waits == 2) break;
        if (waits) gVsyncRetries = gVsyncRetries + 1;
        IODelay(uint32_t((frame - into + 999) / 1000));
        ++waits;
    }
    if (!waits) {
        gVsyncNow = gVsyncNow + 1;
        return;
    }
    const uint64_t took = naNow(nullptr) - t0;
    gVsyncWaits = gVsyncWaits + 1;
    gVsyncWaitUs = gVsyncWaitUs + took;
    if (took > gVsyncMaxUs) gVsyncMaxUs = uint32_t(took);
}

// gta4l-fb-present-thread=1 (with gta4l-fb-gpu-async and gta4l-fb-vsync): the tear-free wait leaves the compositor's swap.
// gpu80: the swap spent 5-6 ms in scanWait on most frames, and the loops presented about 13% more frames with the wait off.
// The swap now submits the copy-back at once and queues the banded scanout copy; presentWorker sleeps until the scan window
// and submits it. Ordering: the copy-back writes the compositor's next target and is submitted before the swap returns, so
// the compositor's next rendering follows it in the FIFO ring; the scanout copy only reads the swapped surface, which the
// compositor draws into again after the next swap at the earliest, and the next swap submits a still-queued copy first
// (presentFlushScan), before its own copy-back can write that surface.
volatile uint32_t gPresentScanFlushed, gPresentScanByWorker, gPresentScanFail, gPresentWorkerDefer;
void scanArm(uint32_t rows, uint32_t strips, bool bottomUp);
bool presentSubmitScan()   // under gPresent.lock, with p.scanQueued
{
    Present &p = gPresent;
    p.scanQueued = false;
    if (p.scanStamped) scanArm(p.scanRows, p.scanStrips, p.scanBottomUp);
    const uint32_t recoveries = native_adreno_recovery[0];
    NativeAdrenoAbiSubmitReply reply{};
    IOReturn status = ucCall(p.uc, NativeAdrenoMethodSubmit, &gPresentSubmitB, &reply);
    for (unsigned retry = 0; status == kIOReturnBusy && retry < 5; ++retry) {
        gPresentBusy = gPresentBusy + 1;
        IOSleep(1);
        status = ucCall(p.uc, NativeAdrenoMethodSubmit, &gPresentSubmitB, &reply);
    }
    if (p.scanStamped && gScanJob.armed && (status || !scanSample(&gScanJob.post))) gScanJob.armed = false;
    if (status) {
        gPresentScanFail = gPresentScanFail + 1;
        presentRefuse(kStageSubmit, status);
        return false;
    }
    p.pendingFenceB = reply.fence;
    p.pendingRecoveriesB = recoveries;
    return true;
}
void presentFlushScan()   // under gPresent.lock: a scanout copy the worker has not submitted yet goes now
{
    Present &p = gPresent;
    if (!p.scanQueued) return;
    gPresentScanFlushed = gPresentScanFlushed + 1;
    (void)presentSubmitScan();
}
void presentWorker(void *, wait_result_t)
{
    Present &p = gPresent;
    for (;;) {
        IOLockLock(p.lock);
        while (!p.scanQueued) IOLockSleep(p.lock, &p.scanQueued, THREAD_UNINT);
        const gta4l_present_scan model = p.scanModel;
        IOLockUnlock(p.lock);
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            scanWait(model);   // sleeps until the window (it reads only the line counter and the stamp history)
            if (attempt == 2) break;
            uint32_t f[4] = {};
            const bool busy = native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]) &&
                              (f[0] != f[1] || f[2] != f[3]);
            if (!busy) break;
            gPresentWorkerDefer = gPresentWorkerDefer + 1;
            const uint64_t waitStart = naNow(nullptr);
            while (__atomic_load_n(&p.scanQueued, __ATOMIC_ACQUIRE) && naNow(nullptr) - waitStart < 35000) {
                naIdle(nullptr);
                if (!native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]) ||
                    (f[0] == f[1] && f[2] == f[3]))
                    break;
            }
            if (!__atomic_load_n(&p.scanQueued, __ATOMIC_ACQUIRE)) break;
        }
        IOLockLock(p.lock);
        if (p.scanQueued && presentSubmitScan()) gPresentScanByWorker = gPresentScanByWorker + 1;
        IOLockUnlock(p.lock);
    }
}

// MDSS vsync interrupt (gta4l-dpu-vsync=1, default 0). The MDSS line (stock mdss_mdp: SPI 186, INTID 218, level high) carries
// the DPU's interrupts and DSI0's; MDSS itself has only a status word (HW_INTR_STATUS, +0x10) and no enable (msm_mdss.c). In
// the MDP top block (0x05e01000; dpu_hw_interrupts.c MDP_SSPP_TOP0: INTR_EN +0x10, INTR_STATUS +0x14, INTR_CLEAR +0x18) INTF_1's
// VSYNC is bit 27 (dpu_6_3_sm6115.h intf_1: .intr_vsync = DPU_IRQ_IDX(MDP_SSPP_TOP0_INTR, 27); gpu96 saw the status 0x08000100).
// The status bits latch whether enabled or not; the line follows the enabled ones. Once, from presentOpen, behind scanInit's
// clock checks and a running INTF_1 timing engine: the other MDP banks (INTR2_EN +0x08, HIST_INTR_EN +0x1c, INTF_1's
// INTF_INTR_EN +0x1c0) and DSI0's interrupt masks (DSI_INTR_CTRL, 0x05e94000 + 0x110) must be off and MDSS must show nothing
// but the MDP. Then INTR_EN (kept; dpuVsyncOff restores it) goes to 0, the VSYNC status is cleared, ArmCpu attaches the line
// (with gta4l-irq-affinity's route) and INTR_EN gets the VSYNC bit alone; with no vsync 100 ms later the bank is restored.
// The handler clears the enabled status first, as dpu_core_irq does, so the level drops before the EOI. A vsync is
// timestamped and counted; it wakes flipLatch's waiters, advances the asynchronous flip (flipAsyncVsync) and calls the
// display's hook (gta4l_dpu_vsync_register). A DSI0 source with its mask set is the brightness backend's command (it sets
// CMD_DMA_DONE's mask and polls the status, Gta4lDsiBrightness.c): its mask is cleared and its status kept, so the poll
// still sees it and the line drops.
constexpr uint32_t kDpuIntid = 32 + 186;
constexpr uint32_t kMdssHwIntr = 0x10, kMdpIntr2En = 0x1008, kMdpIntrEn = 0x1010, kMdpIntrStatus = 0x1014,
                   kMdpIntrClear = 0x1018, kMdpHistEn = 0x101c, kMdpVsyncIntf1 = 1u << 27;
// DSI_INTR_CTRL: status bits (write one to clear) CMD_DMA_DONE 0, CMD_MDP_DONE 8, VIDEO_DONE 16, BTA_DONE 20, ERROR 24 and 28,
// each with its mask one bit above (Linux dsi.xml).
constexpr uint32_t kDsiIntrCtrl = 0x110, kDsiIntrStatus = 0x11110101u, kDsiIntrMask = 0x22220202u;
struct DpuVsync {
    bool tried;
    volatile bool on;
    vm_offset_t mdss, dsi;   // 0x05e00000 (MDSS, MDP top at +0x1000), DSI0
    uint32_t origEn;
    IOSimpleLock *lock;      // the asynchronous flip's state (flipAsync below); both interrupts take it
    void (*volatile hook)(void *, uint64_t, uint64_t);
    void *volatile hookCtx;
};
DpuVsync gDpu{};
uint32_t gDpuVsync = 1;   // gta4l-dpu-vsync
volatile uint32_t gVsyncIrqs, gVsyncIrqOther, gVsyncIrqRun, gVsyncDsiMasks, gVsyncIrqMaxGapUs, gFlipLatchIrqWaits;
volatile uint64_t gVsyncIrqUs;
uint32_t dpuRd(uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(gDpu.mdss + off);}
void dpuWr(uint32_t off, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(gDpu.mdss + off) = v;}
void flipAsyncVsync(uint64_t us);   // below
// The interrupt is on and has marked a vsync within the last 50 ms (three refreshes): the panel scans.
bool dpuVsyncLive()
{
    return gDpu.on && gVsyncIrqUs && naNow(nullptr) - gVsyncIrqUs < 50000;
}
void dpuVsyncOff(const char *why)
{
    DpuVsync &d = gDpu;
    if (!d.on) return;
    d.on = false;
    dpuWr(kMdpIntrEn, d.origEn);
    __asm__ volatile("dsb sy" ::: "memory");
    GN_LOG("dpu vsync off: %s irqs=%u other=%u en=%08x restored", why, gVsyncIrqs, gVsyncIrqOther, d.origEn);
}
void dpuIrq(void *)
{
    DpuVsync &d = gDpu;
    const uint32_t status = dpuRd(kMdpIntrStatus) & dpuRd(kMdpIntrEn);
    if (status) {
        dpuWr(kMdpIntrClear, status);
        (void)dpuRd(kMdpIntrStatus);
    }
    volatile uint32_t *dsi = reinterpret_cast<volatile uint32_t *>(d.dsi + kDsiIntrCtrl);
    const uint32_t intr = *dsi, asserted = ((intr & kDsiIntrStatus) << 1) & intr & kDsiIntrMask;
    if (asserted) {
        *dsi = intr & ~kDsiIntrStatus & ~asserted;
        gVsyncDsiMasks = gVsyncDsiMasks + 1;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (!(status & kMdpVsyncIntf1)) {
        gVsyncIrqOther = gVsyncIrqOther + 1;
        // A line that stays up with no vsync among 10000 interrupts: no MDP source of this code's is left enabled.
        gVsyncIrqRun = gVsyncIrqRun + 1;
        if (gVsyncIrqRun > 10000 && d.on) {d.on = false; dpuWr(kMdpIntrEn, 0);}
        return;
    }
    gVsyncIrqRun = 0;
    const uint64_t abs = mach_absolute_time(), cont = mach_continuous_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(abs, &ns);
    const uint64_t us = ns / 1000, gap = us - gVsyncIrqUs;
    if (gVsyncIrqUs && gap > gVsyncIrqMaxGapUs && gap < 1000000) gVsyncIrqMaxGapUs = uint32_t(gap);
    gVsyncIrqUs = us;
    gVsyncIrqs = gVsyncIrqs + 1;
    if (gTouchScript == 5)
        __atomic_store_n(&gTickUs[gVsyncIrqs % kTickHistory], us, __ATOMIC_RELEASE);
    flipAsyncVsync(us);
    thread_wakeup(event_t(&gVsyncIrqs));
    void (*hook)(void *, uint64_t, uint64_t) = d.hook;
    __asm__ volatile("dmb ishld" ::: "memory");   // the hook before its context (gta4l_dpu_vsync_register's order)
    if (hook) hook(d.hookCtx, abs, cont);
}
void dpuVsyncStart()
{
    DpuVsync &d = gDpu;
    PE_parse_boot_argn("gta4l-dpu-vsync", &gDpuVsync, sizeof gDpuVsync);
    if (gDpuVsync != 1 || d.tried) return;
    d.tried = true;
    if (!scanInit()) {GN_LOG("dpu vsync off: no scan timing (display clocks or INTF_1 timing engine)"); return;}
    d.mdss = ml_io_map(0x05e00000u, 0x3000u);
    d.dsi = ml_io_map(0x05e94000u, 0x400u);
    d.lock = IOSimpleLockAlloc();
    if (!d.mdss || !d.dsi || !d.lock) {GN_LOG("dpu vsync off: map failed"); return;}
    const uint32_t top = dpuRd(kMdssHwIntr), en = dpuRd(kMdpIntrEn), status = dpuRd(kMdpIntrStatus),
                   en2 = dpuRd(kMdpIntr2En), hist = dpuRd(kMdpHistEn), intf = scanRead(0x1c0),
                   dsi = *reinterpret_cast<volatile uint32_t *>(d.dsi + kDsiIntrCtrl);
    GN_LOG("dpu vsync preflight hw=%08x mdss_intr=%08x en=%08x status=%08x en2=%08x hist=%08x intf1_en=%08x dsi_intr=%08x",
           dpuRd(0x0), top, en, status, en2, hist, intf, dsi);
    if ((top & ~1u) || en2 || hist || intf || (dsi & kDsiIntrMask)) {
        GN_LOG("dpu vsync off: another MDSS interrupt source is enabled");
        return;
    }
    d.origEn = en;
    dpuWr(kMdpIntrEn, 0);
    dpuWr(kMdpIntrClear, kMdpVsyncIntf1 | en);
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t readback = 0;
    uint64_t router = ~0ull;
    const IOReturn attached = armcpu_spi_attach(kDpuIntid, false, dpuIrq, nullptr, &readback, &router);
    if (attached) {
        dpuWr(kMdpIntrEn, d.origEn);
        GN_LOG("dpu vsync off: attach=0x%x", attached);
        return;
    }
    d.on = true;
    dpuWr(kMdpIntrEn, kMdpVsyncIntf1);
    __asm__ volatile("dsb sy" ::: "memory");
    IOSleep(100);   // about six refreshes
    GN_LOG("dpu vsync attach=0x%x readback=%x router=%llx irqs=%u other=%u dsi=%u gap=%uus en=%08x", attached, readback, router,
           gVsyncIrqs, gVsyncIrqOther, gVsyncDsiMasks, gVsyncIrqMaxGapUs, dpuRd(kMdpIntrEn));
    if (!gVsyncIrqs) dpuVsyncOff("no vsync in 100 ms");
}

// Display page flip (gta4l-fb-flip=1, default 0; needs gta4l-fb-gpu and gta4l-fb-gpu-async). The DPU scans the compositor's
// surface itself instead of the A610 copying it into the GOP framebuffer (gpu97-gpu104: about 5.3 ms of GPU time and 19 MB of
// DRAM traffic a frame). The surfaces are scattered pages, some above 4 GiB, and the display's stream (SIDs 0x420/0x422) goes
// through apps_smmu (0x0c600000, MMU-500) to context bank 3 with translation off (gpu96 dpu preflight: S2CR 0x3, CB3 SCTLR
// 0xe0), so the DPU reads physical addresses. Once, the bank gets a 32-bit stage-1 table (LPAE descriptors, 4 KiB granule,
// three levels from level 1): the GOP framebuffer identity-mapped in 2 MiB blocks, so turning translation on changes nothing
// on screen, and kFlipSlots surface windows of 16 MiB from 0x80000000. Only the bank's own registers are written (TCR2, TTBR0,
// TTBR1, TCR, MAIR, SCTLR; Linux arm_smmu_write_context_bank's order); the stream match and CBAR stay as the boot firmware left
// them, and the format follows CBA2R.VA64. Faults terminate (CFCFG 0: a stalled fetch would hang the pipe) and raise no
// interrupt. A fault or a refused write turns translation back off and the path stays off.
// Per frame, after gta4l_gpu_swap_wait: the surface is mapped into a window (prepared, retained, kept like the GPU's slots),
// the scanning pipe (pipeRead: VIG0 at 0x05e05000) gets the window as SSPP_SRC0_ADDR (+0x14) and the surface's stride in
// SRC_YSTRIDE0 (+0x24, plane 0 in bits 15:0), and CTL_0's FLUSH (+0x18) the pipe's, LM0's and the CTL's bits (dpu_hw_ctl.c:
// VIG0 0, DMA0 11, LM0 6, CTL 17). The video-mode timing engine applies them at the next frame start and clears the bits,
// so a flip never tears. The call waits for that (at most 50 ms); only then is the previous surface off screen, and the
// copy-back (the compositor's reused surface must hold the shown frame, gpu62) writes it. A frame the path cannot flip goes
// back to the GOP framebuffer (the pipe re-pointed at it) and to the copy path, and the flip stays off.
constexpr unsigned kFlipSlots = 4;
constexpr uint64_t kFlipWindow = 0x80000000ull, kFlipWindowBytes = 0x1000000ull;   // 16 MiB a slot
constexpr uint32_t kFlipTablePages = 1 + 2 + kFlipSlots * 8;   // L1, L2 for 1-2 GiB (the GOP framebuffer) and 2-3 GiB, L3s
constexpr uint64_t kPteValid = 1, kPteTable = 3, kPtePage = 3, kPteAf = 1ull << 10, kPteUser = 1ull << 6, kPteNg = 1ull << 11;
struct FlipSlot {IOMemoryDescriptor *desc; uint64_t bytes, use; uint32_t stride, width, height;};
struct Flip {
    bool tried, ready, va64;
    vm_offset_t smmu, cb, ctl, sspp;
    IOBufferMemoryDescriptor *tables;
    volatile uint64_t *t;   // the table pages: [0] L1, [1] L2 (1-2 GiB), [2] L2 (2-3 GiB), [3 + 8 * slot + i] L3
    uint64_t tablesPhys;
    uint32_t sctlr0, flushBits, origAddr, origStride, cbStreams;
    uint32_t srcWidth, srcHeight, targetWidth, targetHeight, origFormat;
    uint32_t zoomOrig[GTA4L_ZOOM_REG_COUNT];
    bool zoom, zoomSaved, zoomApplied, zoomLogged, zoomVerified;
    FlipSlot slot[kFlipSlots];
    uint64_t clock;
    int shown;   // the slot on screen, -1 the GOP framebuffer
};
Flip gFlip{};
volatile uint32_t gFlipFrames, gFlipMaps, gFlipEvictions, gFlipLatchTimeouts, gFlipLatchMaxUs, gFlipOff, gFlipOffStage;
volatile uint64_t gFlipLatchUs;
volatile uint32_t gFlipFsr, gFlipFar;
uint32_t flipRd(vm_offset_t base, uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(base + off);}
void flipWr(vm_offset_t base, uint32_t off, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(base + off) = v;}
volatile uint64_t *flipPage(unsigned i) {return gFlip.t + i * 512u;}
uint64_t flipPagePhys(unsigned i) {return gFlip.tablesPhys + uint64_t(i) * 4096u;}
void flipClean(const volatile void *at, size_t bytes)
{
    __asm__ volatile("dsb ishst" ::: "memory");
    (void)NativeAdrenoMaintainOwnedPages(const_cast<void *>(at), bytes, NativeAdrenoClean);
    __asm__ volatile("dsb sy" ::: "memory");
}
bool flipTlbSync()
{
    Flip &f = gFlip;
    flipWr(f.cb, 0x618, 0);   // CB_TLBIALL
    flipWr(f.cb, 0x7f0, 0);   // CB_TLBSYNC
    for (unsigned i = 0; i < 1000; ++i) {
        if (!(flipRd(f.cb, 0x7f4) & 1u)) return true;   // CB_TLBSTATUS.SACTIVE
        IODelay(10);
    }
    return false;
}
// The bank's fault state, cleared (FSR is write-one-to-clear). 0 when there is none.
uint32_t flipFault()
{
    Flip &f = gFlip;
    const uint32_t fsr = flipRd(f.cb, 0x58) & ~0x600u;
    if (fsr) {
        gFlipFsr = fsr;
        gFlipFar = flipRd(f.cb, 0x60);
        flipWr(f.cb, 0x58, flipRd(f.cb, 0x58));
    }
    return fsr;
}
void flipOff(uint32_t stage);
bool flipLatch(uint32_t addr, uint32_t stride);
// Write a known full-panel VIG0 state: the GOP/native configuration (scaler disabled, 1:1 1200x2000 geometry and pixel
// extension) or the zoom configuration. Explicit native values avoid depending on unreadable/reserved boot scaler registers
// when the pipe returns to the GOP. The writes are staged and take effect with the CTL FLUSH of flipLatch/flipAsyncArm.
bool flipZoomWrite(bool original)
{
    Flip &f = gFlip;
    const bool alpha = (f.origFormat & 0x100u) != 0;
    struct Gta4lVigZoomReg regs[GTA4L_ZOOM_REG_COUNT];
    if (original) {
        gta4l_vig_zoom_build(1200, 2000, 1200, 2000, alpha, regs);
        regs[4].val = (1u << 14) | (alpha ? (1u << 10) : 0u);   // QSEED disabled (dpu_hw_setup_scaler3 !enable path)
        for (uint32_t i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) flipWr(f.sspp, regs[i].off, regs[i].val);
    } else {
        if (!f.zoomSaved) return false;
        gta4l_vig_zoom_build(f.srcWidth, f.srcHeight, f.targetWidth, f.targetHeight, alpha, regs);
        for (uint32_t i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i)
            if (i != 4) flipWr(f.sspp, regs[i].off, regs[i].val);   // op mode (index 4) last
        GN_LOG("present zoom pre a4c=%08x", flipRd(f.sspp, GTA4L_ZOOM_LUT_CTRL_OFF));
        const uint32_t *lut = gta4l_zoom_lut_words();
        for (uint32_t i = 0; i < GTA4L_ZOOM_LUT_WORDS; ++i) flipWr(f.sspp, GTA4L_ZOOM_LUT_Y_OFF + 4u * i, lut[i]);
        for (uint32_t i = 0; i < GTA4L_ZOOM_LUT_WORDS; ++i) flipWr(f.sspp, GTA4L_ZOOM_LUT_UV_OFF + 4u * i, lut[i]);
        flipWr(f.sspp, GTA4L_ZOOM_LUT_CTRL_OFF, 1u);   // swap in the new LUT bank
        flipWr(f.sspp, regs[4].off, regs[4].val);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    f.zoomApplied = !original;
    return true;
}
bool flipZoomApply()
{
    Flip &f = gFlip;
    if (!f.zoom) return true;
    if (!f.zoomSaved) return false;
    if (f.zoomApplied) return true;
    if (!flipZoomWrite(false)) return false;
    if (!f.zoomLogged) {
        f.zoomLogged = true;
        struct Gta4lVigZoomReg regs[GTA4L_ZOOM_REG_COUNT];
        gta4l_vig_zoom_build(f.srcWidth, f.srcHeight, f.targetWidth, f.targetHeight, (f.origFormat & 0x100u) != 0, regs);
        GN_LOG("present zoom %ux%u->%ux%u op=%08x filter=%u de=%u step=%08x/%08x preload=%08x src=%08x dst=%08x alpha=%u", f.srcWidth,
               f.srcHeight, f.targetWidth, f.targetHeight, regs[4].val, (regs[4].val >> 16) & 3u, (regs[4].val >> GTA4L_ZOOM_DE_BIT) & 1u,
               regs[5].val, regs[6].val, regs[9].val, regs[0].val, regs[2].val, (f.origFormat & 0x100u) ? 1u : 0u);
    }
    return true;
}
void flipZoomRestore()
{
    Flip &f = gFlip;
    if (f.zoomSaved && f.zoomApplied) (void)flipZoomWrite(true);
}
// Save the original VIG0 registers and mark the scale this flip will present. The caller already restored the original
// zoom registers when changing scale, so the saved bank is the GOP/native state.
bool flipZoomPrepare(uint32_t srcWidth, uint32_t srcHeight, uint32_t dstWidth, uint32_t dstHeight)
{
    Flip &f = gFlip;
    f.zoomSaved = false;
    f.zoomApplied = false;
    f.zoomLogged = false;
    f.zoomVerified = false;
    f.zoom = srcWidth != dstWidth || srcHeight != dstHeight;
    if (!f.zoom) return true;
    if (gPipe.which != 1) return false;
    struct Gta4lVigZoomReg regs[GTA4L_ZOOM_REG_COUNT];
    gta4l_vig_zoom_build(srcWidth, srcHeight, dstWidth, dstHeight, (f.origFormat & 0x100u) != 0, regs);
    for (uint32_t i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) f.zoomOrig[i] = flipRd(f.sspp, regs[i].off);
    f.zoomSaved = true;
    return true;
}
// Runtime Display Zoom canvas change: restore the previous zoom state and show the GOP framebuffer until the next flip
// reconfigures VIG0 for the new canvas. Keeps the flip path ready (unlike flipOff, which permanently disables it).
void flipCanvasResetLocked()
{
    Flip &f = gFlip;
    if (!f.ready) return;
    const bool restoreZoom = f.zoomSaved && f.zoomApplied;
    const bool latchGop = f.shown >= 0 || restoreZoom;
    if (restoreZoom) (void)flipZoomWrite(true);
    if (latchGop) (void)flipLatch(f.origAddr, f.origStride);
    f.shown = -1;
    f.zoom = false;
    f.zoomSaved = false;
    f.zoomApplied = false;
    f.zoomLogged = false;
    f.srcWidth = f.srcHeight = f.targetWidth = f.targetHeight = 0;   // next flip re-prepares VIG0
}
// Blank swap (panel off/sleep): point the pipe at the GOP framebuffer for the black blank frame but keep the current
// VIG0 scaler geometry (the source box fits inside the GOP identity map), so the next nonblank swap with the same canvas
// only re-arms the surface address/stride instead of rewriting scaler state across a panel power transition.
void flipSuspendLocked()
{
    Flip &f = gFlip;
    if (!f.ready) return;
    (void)flipLatch(f.origAddr, f.origStride);
    f.shown = -1;
    f.zoomVerified = false;
}
bool flipInit(uint64_t scanoutPhys, uint64_t scanoutBytes, uint32_t srcWidth, uint32_t srcHeight, uint32_t dstWidth,
              uint32_t dstHeight)
{
    Flip &f = gFlip;
    if (f.tried) {
        if (!f.ready) return false;
        if (f.srcWidth == srcWidth && f.srcHeight == srcHeight && f.targetWidth == dstWidth &&
            f.targetHeight == dstHeight) return true;
        if (!gta4l_zoom_scale_supported(srcWidth, srcHeight, dstWidth, dstHeight)) {
            GN_LOG("present flip off: unsupported scale change %ux%u->%ux%u", srcWidth, srcHeight, dstWidth, dstHeight);
            return false;
        }
        if (f.shown >= 0 || (f.zoomSaved && f.zoomApplied)) flipCanvasResetLocked();
        if (!flipZoomPrepare(srcWidth, srcHeight, dstWidth, dstHeight)) {
            GN_LOG("present flip off: zoom needs VIG0 (%u)", gPipe.which);
            return false;
        }
        f.srcWidth = srcWidth;
        f.srcHeight = srcHeight;
        f.targetWidth = dstWidth;
        f.targetHeight = dstHeight;
        GN_LOG("present flip scale %ux%u->%ux%u zoom=%u", srcWidth, srcHeight, dstWidth, dstHeight, f.zoom ? 1u : 0u);
        return true;
    }
    f.tried = true;
    f.shown = -1;
    if (!gta4l_zoom_scale_supported(srcWidth, srcHeight, dstWidth, dstHeight)) {
        GN_LOG("present flip off: unsupported scale %ux%u->%ux%u", srcWidth, srcHeight, dstWidth, dstHeight);
        return false;
    }
    if (gPipe.which != 1 && gPipe.which != 2) {GN_LOG("present flip off: no scanning pipe (%u)", gPipe.which); return false;}
    if (scanoutPhys < 0x40000000ull || scanoutPhys + scanoutBytes > 0x80000000ull) {
        GN_LOG("present flip off: scanout %llx+%llx outside 1-2 GiB", (unsigned long long)scanoutPhys,
               (unsigned long long)scanoutBytes);
        return false;
    }
    f.smmu = ml_io_map(0x0c600000u, 0x80000u);
    f.ctl = ml_io_map(0x05e02000u, 0x1000u);
    f.sspp = ml_io_map(gPipe.which == 1 ? 0x05e05000u : 0x05e25000u, 0x1000u);
    if (!f.smmu || !f.ctl || !f.sspp) {GN_LOG("present flip off: map failed"); return false;}
    const uint32_t id1 = flipRd(f.smmu, 0x24), cbs = id1 & 0xffu, smrs = flipRd(f.smmu, 0x20) & 0xffu;
    const uint32_t pg = (id1 & (1u << 31)) ? 0x10000u : 0x1000u, numpage = 1u << (((id1 >> 28) & 7u) + 1u);
    constexpr uint32_t kCb = 3;
    if (pg != 0x1000u || kCb >= cbs || uint64_t(numpage + kCb + 1) * pg > 0x80000u) {
        GN_LOG("present flip off: smmu id1=%08x", id1);
        return false;
    }
    // The display's stream must reach bank 3, and the bank must be a stage-1 bank with translation off, as gpu96 saw.
    bool display = false;
    for (uint32_t i = 0; i < smrs && i < 128; ++i) {
        const uint32_t smr = flipRd(f.smmu, 0x800 + 4 * i), s2cr = flipRd(f.smmu, 0xc00 + 4 * i);
        if (!(smr & (1u << 31)) || ((s2cr >> 16) & 3u) || (s2cr & 0xffu) != kCb) continue;
        ++f.cbStreams;
        const uint32_t id = smr & 0xffffu, mask = (smr >> 16) & 0x7fffu;
        if (!((0x420u ^ id) & ~mask)) display = true;
    }
    f.cb = f.smmu + numpage * pg + kCb * pg;
    const uint32_t cbar = flipRd(f.smmu, pg + 4 * kCb), cba2r = flipRd(f.smmu, pg + 0x800 + 4 * kCb);
    f.sctlr0 = flipRd(f.cb, 0x0);
    f.va64 = cba2r & 1u;
    GN_LOG("present flip smmu cb=%u streams=%u display=%d cbar=%08x cba2r=%08x sctlr=%08x tcr=%08x", kCb, f.cbStreams, display,
           cbar, cba2r, f.sctlr0, flipRd(f.cb, 0x30));
    if (!display || ((cbar >> 16) & 3u) != 1u || (f.sctlr0 & 1u)) {GN_LOG("present flip off: bank not as expected"); return false;}
    f.tables = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone) | kIOMemoryPhysicallyContiguous,
        kFlipTablePages * 4096u, 0x000000fffffff000ull);
    if (!f.tables || f.tables->prepare() != kIOReturnSuccess) {GN_LOG("present flip off: no table memory"); return false;}
    IOByteCount length = 0;
    f.tablesPhys = f.tables->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    f.t = static_cast<volatile uint64_t *>(f.tables->getBytesNoCopy());
    if (!f.tablesPhys || (f.tablesPhys & 4095) || length < kFlipTablePages * 4096u || !f.t) {
        GN_LOG("present flip off: table memory %llx+%llx", (unsigned long long)f.tablesPhys, (unsigned long long)length);
        return false;
    }
    memset(const_cast<uint64_t *>(f.t), 0, kFlipTablePages * 4096u);
    // L1: 1 GiB each; the GOP framebuffer's GiB and the windows' GiB point at their L2s.
    flipPage(0)[1] = flipPagePhys(1) | kPteTable;
    flipPage(0)[2] = flipPagePhys(2) | kPteTable;
    // The GOP framebuffer, identity, 2 MiB blocks (normal non-cacheable, attribute 0). Cover at least 16 MiB so a
    // transient QSEED/pixel-extension prefetch past the 9.6 MiB 1200x2000 frame stays inside the translation.
    const uint64_t first = scanoutPhys & ~0x1fffffull;
    uint64_t last = (scanoutPhys + scanoutBytes + 0x1fffffull) & ~0x1fffffull;
    if (last < first + 0x1000000ull) last = first + 0x1000000ull;
    for (uint64_t a = first; a < last; a += 0x200000ull)
        flipPage(1)[(a >> 21) & 511u] = a | kPteAf | kPteUser | kPteNg | kPteValid;
    // The windows' L3 tables, empty.
    for (unsigned s = 0; s < kFlipSlots; ++s)
        for (unsigned i = 0; i < 8; ++i)
            flipPage(2)[((kFlipWindow + s * kFlipWindowBytes) >> 21) % 512u + i] = flipPagePhys(3 + 8 * s + i) | kPteTable;
    flipClean(f.t, kFlipTablePages * 4096u);
    // The bank: 32-bit input, walks non-cacheable, TTBR1 walks off (EPD1), 40-bit output.
    const uint32_t tcr = f.va64 ? (32u | (1u << 23)) : ((1u << 31) | (1u << 23));
    if (f.va64) flipWr(f.cb, 0x10, (7u << 15) | 2u);   // TCR2: SEP upstream, PASize 40 bits
    *reinterpret_cast<volatile uint64_t *>(f.cb + 0x20) = f.tablesPhys;   // TTBR0, ASID 0
    *reinterpret_cast<volatile uint64_t *>(f.cb + 0x28) = 0;
    flipWr(f.cb, 0x30, tcr);
    flipWr(f.cb, 0x38, 0x0004ff44u);   // MAIR0: 0 normal non-cacheable, 1 write-back, 2 device
    flipWr(f.cb, 0x3c, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    const uint64_t ttbr = *reinterpret_cast<volatile uint64_t *>(f.cb + 0x20);
    if (ttbr != f.tablesPhys || flipRd(f.cb, 0x30) != tcr || flipRd(f.cb, 0x38) != 0x0004ff44u) {
        GN_LOG("present flip off: bank writes refused ttbr=%llx tcr=%08x mair=%08x", (unsigned long long)ttbr, flipRd(f.cb, 0x30),
               flipRd(f.cb, 0x38));
        return false;
    }
    (void)flipFault();
    if (!flipTlbSync()) {GN_LOG("present flip off: tlb sync"); return false;}
    f.origAddr = flipRd(f.sspp, 0x14);
    f.origStride = flipRd(f.sspp, 0x24);
    f.origFormat = flipRd(f.sspp, 0x30);
    f.srcWidth = srcWidth;
    f.srcHeight = srcHeight;
    f.targetWidth = dstWidth;
    f.targetHeight = dstHeight;
    if (!flipZoomPrepare(srcWidth, srcHeight, dstWidth, dstHeight)) {
        GN_LOG("present flip off: zoom needs VIG0 (%u)", gPipe.which);
        return false;
    }
    f.flushBits = (gPipe.which == 1 ? 1u << 0 : 1u << 11) | (1u << 6) | (1u << 17);
    // Translation on: M, TRE, AFE, CFRE; no CFIE, CFCFG 0.
    flipWr(f.cb, 0x0, 0x27u);
    __asm__ volatile("dsb sy" ::: "memory");
    IOSleep(60);   // a few refreshes through the identity map
    const uint32_t fsr = flipFault();
    GN_LOG("present flip on: tables=%llx va64=%d sctlr=%08x fsr=%08x far=%08x pipe=%u addr=%08x stride=%08x flush=%08x zoom=%u",
           (unsigned long long)f.tablesPhys, f.va64, flipRd(f.cb, 0x0), fsr, gFlipFar, gPipe.which, f.origAddr, f.origStride,
           f.flushBits, f.zoom ? 1u : 0u);
    if (fsr) {
        flipWr(f.cb, 0x0, f.sctlr0);
        (void)flipTlbSync();
        GN_LOG("present flip off: fault through the identity map; translation off again");
        return false;
    }
    f.ready = true;
    return true;
}
void flipUnmapSlot(unsigned s)
{
    Flip &f = gFlip;
    FlipSlot &q = f.slot[s];
    if (!q.desc) return;
    for (unsigned i = 0; i < 8; ++i) memset(const_cast<uint64_t *>(flipPage(3 + 8 * s + i)), 0, 4096);
    flipClean(flipPage(3 + 8 * s), 8 * 4096);
    (void)flipTlbSync();
    q.desc->complete();
    q.desc->release();
    q = FlipSlot{};
    gFlipEvictions = gFlipEvictions + 1;
}
// The slot holding desc, mapping it into a free or the least recently used slot that is not on screen. -1 when it cannot.
int flipSlot(IOMemoryDescriptor *desc, uint64_t need, uint32_t stride, uint32_t width, uint32_t height)
{
    Flip &f = gFlip;
    int at = -1;
    for (unsigned s = 0; s < kFlipSlots; ++s) if (f.slot[s].desc == desc) at = int(s);
    if (at >= 0 && f.slot[at].bytes >= need) {
        f.slot[at].use = ++f.clock;
        f.slot[at].stride = stride;
        f.slot[at].width = width;
        f.slot[at].height = height;
        return at;
    }
    if (at >= 0 && at == f.shown) return -1;
    if (at < 0) for (unsigned s = 0; s < kFlipSlots; ++s) if (!f.slot[s].desc) {at = int(s); break;}
    if (at < 0)
        for (unsigned s = 0; s < kFlipSlots; ++s)
            if (int(s) != f.shown && (at < 0 || f.slot[s].use < f.slot[at].use)) at = int(s);
    if (at < 0) return -1;
    flipUnmapSlot(unsigned(at));
    const uint64_t bytes = (need + 4095) & ~uint64_t(4095);
    if (bytes > kFlipWindowBytes || bytes > (desc->getLength() & ~uint64_t(4095))) return -1;
    if (desc->prepare() != kIOReturnSuccess) return -1;
    for (uint64_t off = 0; off < bytes;) {
        IOByteCount len = 0;
        const addr64_t pa = desc->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
        if (!pa || (pa & 4095) || !len) {
            for (unsigned i = 0; i < 8; ++i) memset(const_cast<uint64_t *>(flipPage(3 + 8 * at + i)), 0, 4096);
            desc->complete();
            return -1;
        }
        for (uint64_t o = 0; o < len && off < bytes; o += 4096, off += 4096) {
            const uint64_t page = off >> 12;
            flipPage(3 + 8 * at + unsigned(page >> 9))[page & 511u] = (pa + o) | kPteAf | kPteUser | kPteNg | kPtePage;
        }
    }
    flipClean(flipPage(3 + 8 * at), 8 * 4096);
    (void)flipTlbSync();
    desc->retain();
    f.slot[at] = FlipSlot{desc, bytes, ++f.clock, stride, width, height};
    gFlipMaps = gFlipMaps + 1;
    return at;
}
// Points the pipe at addr/stride and waits for the frame start that applies it. False on a timeout (the bits stay pending).
// With the vsync interrupt delivering (gta4l-dpu-vsync), the wait sleeps until the next vsync (at most 20 ms a time) and
// checks the flush bits after each one, instead of polling them.
bool flipLatch(uint32_t addr, uint32_t stride)
{
    Flip &f = gFlip;
    flipWr(f.sspp, 0x14, addr);
    flipWr(f.sspp, 0x24, (f.origStride & 0xffff0000u) | (stride & 0xffffu));
    __asm__ volatile("dsb sy" ::: "memory");
    flipWr(f.ctl, 0x18, f.flushBits);
    const uint64_t start = naNow(nullptr);
    const bool irq = dpuVsyncLive() && ml_get_interrupts_enabled() && !ml_at_interrupt_context() && get_preemption_level() == 0;
    for (;;) {
        if (!(flipRd(f.ctl, 0x18) & f.flushBits)) break;
        const uint64_t took = naNow(nullptr) - start;
        if (took > 50000) {gFlipLatchTimeouts = gFlipLatchTimeouts + 1; return false;}
        if (irq) {
            assert_wait_timeout(event_t(&gVsyncIrqs), THREAD_UNINT, 20, NSEC_PER_MSEC);
            if (!(flipRd(f.ctl, 0x18) & f.flushBits)) {clear_wait(current_thread(), THREAD_AWAKENED); break;}
            thread_block(THREAD_CONTINUE_NULL);
            gFlipLatchIrqWaits = gFlipLatchIrqWaits + 1;
        } else if (took < 12000) {
            IOSleep(1);
        } else {
            IODelay(100);
        }
    }
    const uint64_t took = naNow(nullptr) - start;
    gFlipLatchUs = gFlipLatchUs + took;
    if (took > gFlipLatchMaxUs) gFlipLatchMaxUs = uint32_t(took);
    return true;
}
// Back to the GOP framebuffer for good (the copy path presents again); the windows stay mapped but unused.
void flipAsyncCancel();   // below
void flipOff(uint32_t stage)
{
    Flip &f = gFlip;
    if (!f.ready) return;
    flipAsyncCancel();
    f.ready = false;
    gFbFlip = 0;
    gFlipOff = gFlipOff + 1;
    gFlipOffStage = stage;
    const bool zoomRestored = f.zoomSaved && f.zoomApplied;
    flipZoomRestore();
    const bool latched = flipLatch(f.origAddr, f.origStride);
    f.shown = -1;
    GN_LOG("present flip off: stage=%u latched=%d frames=%u fsr=%08x far=%08x zoom_restored=%u", stage, latched, gFlipFrames,
           gFlipFsr, gFlipFar, zoomRestored ? 1u : 0u);
}
// The frame on screen for the screenshots: the shown surface retained (caller releases) and its stride; null for the GOP
// framebuffer.
IOMemoryDescriptor *flipShownSurface(uint32_t *stride, uint32_t *width = nullptr, uint32_t *height = nullptr)
{
    Flip &f = gFlip;
    if (!gPresent.lock) return nullptr;
    IOLockLock(gPresent.lock);
    IOMemoryDescriptor *d = f.ready && f.shown >= 0 ? f.slot[f.shown].desc : nullptr;
    if (d) {
        d->retain();
        *stride = f.slot[f.shown].stride;
        if (width) *width = f.slot[f.shown].width;
        if (height) *height = f.slot[f.shown].height;
    }
    IOLockUnlock(gPresent.lock);
    return d;
}

// The flip paths' copy-back alone (the first half of the IB BO), once the flip has applied, retired like the async job by
// the next presentRetire. True when submitted; false when IB construction or submission failed (the caller resets damage state
// instead of trusting a stale copy-back target).
bool flipBackSubmit(PresentSurface *src, PresentSurface *dst, const gta4l_present_copy *copy)
{
    Present &p = gPresent;
    const uint32_t recoveries = native_adreno_recovery[0];
    const bool stampBack = gSession.ncpu[4] != nullptr;
    if (stampBack) {
        volatile uint64_t *st = backStamps();
        for (unsigned i = 0; i < GTA4L_PRESENT_STAMPS; ++i) st[i] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool cs = false;
    uint32_t n = 0;
    if (gFbCs) {
        if (!p.csHandle) {
            gPresentCsFallback = gPresentCsFallback + 1;
            gPresentCsFallbackWhy = 2;
        } else if (!gta4l_cs_eligible(copy)) {
            gPresentCsFallback = gPresentCsFallback + 1;
            gPresentCsFallbackWhy = 3;
        } else {
            const gta4l_cs_opts csOpts{kPresentTsIova, stampBack ? kPresentBackStampIova : 0};
            n = gta4l_cs_job(gPresentWords, GTA4L_CS_IB_MAX_WORDS, copy, kPresentCsIova, &csOpts);
            if (n) cs = true;
            else {
                gPresentCsFallback = gPresentCsFallback + 1;
                gPresentCsFallbackWhy = 4;
            }
        }
    }
    if (!cs) {
        const gta4l_present_opts backOpts{kPresentTsIova, stampBack ? kPresentBackStampIova : 0, 1u, 0};
        n = gta4l_present_job(gPresentWords, GTA4L_PRESENT_IB_MAX_WORDS, copy, 1u, &backOpts);
    }
    if (!n) {presentRefuse(kStageIb, kIOReturnBadArgument); return false;}
    for (uint32_t i = 0; i < n; ++i) p.ib[i] = gPresentWords[i];
    __asm__ volatile("dsb sy" ::: "memory");
    NativeAdrenoAbiSubmit &submit = gPresentSubmit;
    memset(&submit, 0, sizeof submit);
    submit.buffer_count = 1;
    submit.reserved = NativeAdrenoSubmitScopedImports | 2u;
    submit.buffers[0] = {p.ibHandle, kPresentIbIova, uint64_t(n) * 4};
    submit.buffers[1] = {src->handle, 0, gFbGpu == 2 ? NativeAdrenoScopedImportRead : NativeAdrenoScopedImportScanoutWrite};
    submit.buffers[2] = {dst->handle, 0, gFbGpu == 2 ? NativeAdrenoScopedImportReadWrite : NativeAdrenoScopedImportScanoutWrite};
    NativeAdrenoAbiSubmitReply reply{};
    const uint64_t submitStart = naNow(nullptr);
    IOReturn status = ucCall(p.uc, NativeAdrenoMethodSubmit, &submit, &reply);
    for (unsigned retry = 0; status == kIOReturnBusy && retry < 5; ++retry) {
        gPresentBusy = gPresentBusy + 1;
        IOSleep(1);
        status = ucCall(p.uc, NativeAdrenoMethodSubmit, &submit, &reply);
    }
    const uint64_t took = naNow(nullptr) - submitStart;
    gPresentSubmitUs = gPresentSubmitUs + took;
    gPresentSubmits = gPresentSubmits + 1;
    if (took > gPresentSubmitMaxUs) gPresentSubmitMaxUs = uint32_t(took);
    if (status) {presentRefuse(kStageSubmit, status); return false;}
    p.pendingFence = reply.fence;
    p.pendingRecoveries = recoveries;
    p.pendingBackStamped = stampBack;
    p.pendingFlipBack = true;
    p.pendingFlipCs = cs;
    if (cs) {
        gPresentCsJobs = gPresentCsJobs + 1;
        gPresentCsBytes = gPresentCsBytes + uint64_t(copy->width) * copy->height * 4u;
    }
    dst->writeFence = reply.fence;
    // presentBackSettle pairs the count with the fence: the count first, the fence released after it.
    gBackWatchRec = recoveries;
    __atomic_store_n(&gBackWatchFence, reply.fence, __ATOMIC_RELEASE);
    gPresentBacks = gPresentBacks + 1;
    return true;
}

// Asynchronous flip (gta4l-fb-flip-async=1, default 0; with gta4l-fb-flip, used while the vsync interrupt delivers:
// gta4l-dpu-vsync=1). The swap waits neither for the compositor's GPU work nor for the latch. gta4l_gpu_flip_async maps the
// surface (flipSlot) and imports the copy-back surfaces on the swap's thread, notes the fences both rings have issued, and
// returns. The flip (SRC0_ADDR, SRC_YSTRIDE0 and CTL_0 FLUSH, as flipLatch writes them) is armed at once when those fences
// have retired; otherwise by the GPU interrupt that retires them (flipAsyncGpu), or by the next vsync or the worker finding
// them retired (no GPU interrupt), and at the latest 100 ms after the swap (gta4l_gpu_swap_wait's limit). The first vsync
// that finds the flush bits clear (dpu_encoder_phys_vid_vblank_irq's test) has the surface on screen and the previous one off
// it. Only then does the worker retire the previous copy-back, submit this frame's copy-back into the previous swap's surface
// and call the display back, which retires the swap under its work loop, so the compositor never gets back a surface still
// scanned out or one that does not hold the frame shown last. A flip not applied 50 ms after it was armed, or an SMMU fault,
// points the pipe back at the GOP framebuffer (flipOff) and the display presents that swap again through the copy path.
// One flip is in flight at a time: the display keeps later swaps queued in IOMFB order until it retires, so a swap that a
// newer one waits behind is shown for one refresh and then retired (the display counts it superseded); none is retired
// unseen. The state moves under gDpu.lock, which both interrupts take.
enum : uint32_t {kAsyncIdle, kAsyncGpu, kAsyncArmed, kAsyncLatched, kAsyncFailed};
struct FlipAsync {
    volatile uint32_t state;
    int slot;
    uint32_t addr, stride, want0, want1;
    bool exactFence;
    uint32_t exactRing, exactWant, exactGen, recovery0;
    uint64_t swapUs, armUs, latchUs, latchVsync, inputUs, needBytes, backNeedBytes;
    uint64_t reqUs;      // the display's validateSwap of this swap (gta4l_gpu_present_req), 0 unknown
    int32_t reqArea;     // its damage rectangle in thousands of pixels, 0 the whole frame, -1 unknown
    uint64_t submitUs;   // when flipAsyncFinish submitted the copy-back (kPostSr), 0 without one
    uint32_t inputSeq;
    // gta4l-nm-work=1 (gpu188): previous copy-back state captured at swap, and the phase-1 decoded workload summary.
    uint64_t copyFence;
    uint32_t copyEpoch;
    bool copyPendingSw, copyHwIncomplete;
    uint32_t workValid, workClass, workSeqKind;
    uint32_t workSeq;            // gpu194: schema 3 Note sequence of the latched producer
    uint32_t workPattern;        // gpu194: pattern class 0 remaining / 1 pair / 2 single blend / 3 mid chain
    uint64_t workCpUs;           // gpu194: CP timeline duration (us)
    uint8_t workCpOk;            // gpu194: strict CP timeline slot valid
    uint8_t workCopyGapBucket;   // 0..2 valid CP gap bucket, 3 invalid
    uint8_t workCandidate;       // Note is a full-panel blend consuming a mid target
    uint8_t workCopyCat;         // 0 no copy / 1 forward / 2 reverse / 3 same / 4 invalid
    bool workCopyBlocked;        // producer submitted while the previous copy-back still ran (observed fence)
    PresentSurface *src, *dst;
    gta4l_present_copy back;
    void (*done)(void *, int);
    void *ctx;
    gta4l_gpu_flip_verify_fn verify;
    void *verifyCtx;
    bool worker;
};
FlipAsync gAsync{};
// gta4l-nm-work=1: newest-first bounded lookback over the 512-row Note ring. Validates magic, checksum, duplicate guards,
// count and a stable snapshot of the guard words; tracks missing/torn/exhausted/stale/duplicate matches separately.
static bool workLookupNote(const FlipAsync &a, struct gta4l_work_record *out)
{
    if (!gWork) return false;
    if (!a.exactFence || a.exactRing != 0u || a.exactWant == 0u ||
        a.recovery0 != native_adreno_recovery[0]) {
        gWorkMissing = gWorkMissing + 1;
        return false;
    }
    volatile uint32_t *const rows = native_adreno_pass_log;
    if (!rows) {gWorkMissing = gWorkMissing + 1; return false;}
    const uint32_t epoch = native_adreno_recovery[0];
    if (gWorkSeqEpoch != epoch) {gWorkSeqEpoch = epoch; gWorkLastMatchedSeq = 0;}
    const uint32_t count = native_adreno_pass_count;
    if (!count) {gWorkMissing = gWorkMissing + 1; return false;}
    const uint32_t look = count < 256u ? count : 256u;
    struct gta4l_work_record best{};
    uint32_t torn = 0u, dup = 0u, conf = 0u;
    const int ok = gta4l_work_scan_rows(rows, count, look, a.exactWant, &best, &torn, &dup, &conf);
    if (torn) gWorkTorn = gWorkTorn + torn;
    if (dup) gWorkDup = gWorkDup + dup;
    if (conf) {gWorkConflict = gWorkConflict + conf; return false;}
    if (ok != 0) {
        if (!torn) {
            if (look < count) gWorkExhausted = gWorkExhausted + 1;
            else gWorkMissing = gWorkMissing + 1;
        }
        return false;
    }
    const uint32_t last = gWorkLastMatchedSeq;
    if (last != 0u && (int32_t)(best.seq - last) <= 0) {
        gWorkStale = gWorkStale + 1;
        return false;
    }
    gWorkLastMatchedSeq = best.seq;
    *out = best;
    return true;
}
// Strict CP-timeline slot ownership check (gpu188): exact ring 0 fence, unchanged recovery epoch, hardware completion,
// submitted fence <64 ahead checked before and after the read, status 31, nonzero start/end and plausible duration.
static bool workTimelineUs(uint32_t fence, uint32_t epoch0, uint64_t *outStart, uint64_t *outEnd, uint64_t *outUs)
{
    if (!gRing || !fence) return false;
    uint32_t done[2] = {}, f0[4] = {}, ep = 0;
    if (!native_adreno_ring_done_lockfree(done, &ep)) return false;
    if (!native_adreno_both_rings_fences(&f0[0], &f0[1], &f0[2], &f0[3]) || f0[2] || f0[3]) return false;
    uint64_t start = 0, end = 0;
    const uint32_t status = gRing->timeline(fence, &start, &end);
    uint32_t done2[2] = {}, f1[4] = {}, ep2 = 0;
    if (!native_adreno_both_rings_fences(&f1[0], &f1[1], &f1[2], &f1[3]) || f1[2] || f1[3]) return false;
    if (!native_adreno_ring_done_lockfree(done2, &ep2)) return false;
    uint64_t us = 0;
    if (!gta4l_work_timeline_ok(fence, epoch0, ep, ep2, done[0], done2[0], f0[0], f1[0],
                                status, start, end, &us))
        return false;
    *outStart = start;
    *outEnd = end;
    *outUs = us;
    return true;
}
static void workResetLoop()
{
    gWorkFrames = 0; gWorkMatched = 0; gWorkTorn = 0; gWorkMissing = 0;
    gWorkExhausted = 0; gWorkStale = 0; gWorkDup = 0; gWorkConflict = 0; gWorkOvf = 0;
    gWorkOvfEmit = 0; gWorkOvfSat16 = 0; gWorkOvfSat8 = 0; gWorkOvfMidCap = 0; gWorkAmbFrames = 0;
    gWorkCpValid = 0; gWorkCpInvalid = 0;
    gWorkMidPasses = 0; gWorkMidDraws = 0; gWorkMidTargets = 0; gWorkMidUnresolved = 0;
    gWorkMidSampledGfx = 0; gWorkMidSampledComp = 0; gWorkMidPriv = 0; gWorkMidExt = 0;
    gWorkMidMaxW = 0; gWorkMidMaxH = 0; gWorkMidFlags = 0;
    gWorkCandPasses = 0; gWorkCandDraws = 0; gWorkCandStrict = 0; gWorkCandAmbig = 0;
    gWorkCandSrcW = 0; gWorkCandSrcH = 0; gWorkCandDstW = 0; gWorkCandDstH = 0;
    gWorkMidAreaSum = 0; gWorkCandAreaSum = 0;
    gWorkReuseChk = 0; gWorkReuseHits = 0; gWorkReuseMissSig = 0; gWorkReuseMissGen = 0;
    gWorkReuseRejExt = 0; gWorkReuseRejLoad = 0; gWorkReuseRejBody = 0; gWorkReuseRejUntracked = 0;
    gWorkReuseHitsDraws = 0; gWorkReuseHitsKpx = 0; gWorkReuseHitMid = 0; gWorkReuseHitFull = 0;
    for (unsigned c = 0; c < GTA4L_WORK_CLASS_COUNT; ++c) {
        gWorkClsFrames[c] = 0; gWorkClsMiss[c] = 0; gWorkClsLate2[c] = 0; gWorkClsLate5[c] = 0;
        gWorkClsArmed[c] = 0; gWorkClsCpN[c] = 0;
        gWorkClsCpUs[c] = 0; gWorkClsArea[c] = 0; gWorkClsBlend[c] = 0;
        gWorkClsCandFrames[c] = 0; gWorkClsCandMiss[c] = 0; gWorkClsCandCpN[c] = 0;
        gWorkClsCandCpUs[c] = 0; gWorkClsInt[c] = 0; gWorkClsMulti[c] = 0;
        gWorkClsCandInt[c] = 0; gWorkClsCandMulti[c] = 0;
        for (unsigned g = 0; g < 5u; ++g) gWorkGestMiss[g][c] = 0;
    }
    for (unsigned g = 0; g < 5u; ++g) {
        gWorkGestFrames[g] = 0; gWorkGestMatch[g] = 0; gWorkGestInt[g] = 0; gWorkGestMulti[g] = 0;
        gWorkGestCandInt[g] = 0; gWorkGestCandMulti[g] = 0; gWorkGestCandFrames[g] = 0;
        gWorkGestCandMiss[g] = 0; gWorkGestCandCpN[g] = 0; gWorkGestCandCpUs[g] = 0;
        gWorkGestCpN[g] = 0; gWorkGestCpUs[g] = 0;
    }
    for (unsigned b = 0; b < 3u; ++b) {gWorkCopySeq[b] = 0; gWorkCopyGap[b] = 0; gWorkCopyGapMiss[b] = 0;}
    for (unsigned b = 0; b < 5u; ++b) {gWorkCopyOrder[b] = 0; gWorkCopyOrderMiss[b] = 0;}
    for (unsigned b = 0; b < 6u; ++b) gWorkCopyInv[b] = 0;
    gWorkCopySubFrames = 0; gWorkCopySubMiss = 0; gWorkCopySubAdjFrames = 0; gWorkCopySubAdjMiss = 0;
    gWorkCopySwPend = 0; gWorkCopyHwInc = 0;
}
// gta4l-nm-work=2 (gpu194): pattern classification shared with NativeMetal's GWP4 packer.
static uint32_t work2Pattern(const struct gta4l_work_record *wr)
{
    if (!wr) return 0u;
    if (wr->mid_passes != 0u && (wr->mid_flags & GTA4L_WORK_MID_F_CHAIN) != 0u) return 3u;
    if ((wr->features & GTA4L_WORK_F_PAIR) != 0u) return 1u;
    if ((wr->full_main_passes + wr->full_small_passes) == 1u && wr->large_blend_draws != 0u) return 2u;
    return 0u;
}
static void work2Lock(void) { if (gWork2Lock) IOSimpleLockLock(gWork2Lock); }
static void work2Unlock(void) { if (gWork2Lock) IOSimpleLockUnlock(gWork2Lock); }
static void work2JoinLocked(const struct gta4l_work2_record *rec, const Work2Latch *la)
{
    Work2LoopStats &s = gWork2Cur;
    const uint32_t pat = rec->pattern < 5u ? rec->pattern : 0u;
    const uint32_t mode = rec->sample_mode < 4u ? rec->sample_mode : 0u;
    const uint32_t gest = la->gesture < 5u ? la->gesture : 0u;
    if (la->loop != gWork2LoopNow) {
        s.late_samples = s.late_samples + 1u;
        gWork2LateLogs = gWork2LateLogs + 1u;
        Work2LateEntry *le = nullptr;
        for (unsigned i = 0; i < 8u; ++i) {
            if (gWork2Late[i].valid && gWork2Late[i].origin == la->loop) {le = &gWork2Late[i]; break;}
        }
        if (!le) for (unsigned i = 0; i < 8u; ++i) {
            if (!gWork2Late[i].valid) {
                le = &gWork2Late[i];
                le->valid = 1u;
                le->origin = la->loop;
                le->samples = 0u; le->detail = 0u;
                le->body_us = 0ull; le->cp_us = 0ull; le->d0_us = 0ull; le->d1_us = 0ull;
                break;
            }
        }
        if (le) {
            le->samples = le->samples + 1u;
            le->gest = gest; le->pat = pat; le->mode = mode;
            if (rec->flags & GTA4L_WORK2_META_DETAIL_VALID) le->detail = le->detail + 1u;
            le->body_us += rec->body_us;
            le->cp_us += la->cp_us;
            le->d0_us += rec->d0_us;
            le->d1_us += rec->d1_us;
        }
        return;
    }
    s.samples = s.samples + 1u;
    s.pat_samples[pat] = s.pat_samples[pat] + 1u;
    s.mode_samples[mode] = s.mode_samples[mode] + 1u;
    s.gest_samples[gest] = s.gest_samples[gest] + 1u;
    s.mode_body[mode] = s.mode_body[mode] + rec->body_us;
    s.gest_body[gest] = s.gest_body[gest] + rec->body_us;
    s.body_us += rec->body_us;
    s.timed_us += rec->timed_pass_us;
    s.full_us += rec->full_us;
    s.mid_us += rec->mid_us;
    s.tail_us += rec->tail_us;
    s.slow_us += rec->slow_us;
    s.d0_us += rec->d0_us;
    s.d1_us += rec->d1_us;
    s.pair_tail_us += rec->pair_tail_us;
    s.pat_body[pat] += rec->body_us;
    s.pat_timed[pat] += rec->timed_pass_us;
    s.pat_full[pat] += rec->full_us;
    s.pat_mid[pat] += rec->mid_us;
    s.pat_tail[pat] += rec->tail_us;
    s.pat_slow[pat] += rec->slow_us;
    s.pat_d0[pat] += rec->d0_us;
    s.pat_d1[pat] += rec->d1_us;
    s.pat_pair_tail[pat] += rec->pair_tail_us;
    s.cp_samp_n[pat] = s.cp_samp_n[pat] + 1u;
    s.cp_samp_us[pat] = s.cp_samp_us[pat] + la->cp_us;
    s.gest_samp_n[gest] = s.gest_samp_n[gest] + 1u;
    s.gest_samp_us[gest] = s.gest_samp_us[gest] + la->cp_us;
    if (gest < 5u && pat < 5u) {
        s.gp_samples[gest][pat] = s.gp_samples[gest][pat] + 1u;
        s.gp_body[gest][pat] += rec->body_us;
        s.gp_cp_n[gest][pat] = s.gp_cp_n[gest][pat] + 1u;
        s.gp_cp_us[gest][pat] += la->cp_us;
        s.gpm_samples[gest][pat][mode] = s.gpm_samples[gest][pat][mode] + 1u;
        s.gpm_body[gest][pat][mode] += rec->body_us;
    }
    {
        const uint32_t sel = (rec->flags >> GTA4L_WORK2_META_SEL_SHIFT) & GTA4L_WORK2_META_SEL_MASK;
        if (sel < 16u) s.sel_counts[sel] = s.sel_counts[sel] + 1u;
    }
    if (rec->flags & GTA4L_WORK2_META_ENTRY_TRUNC) {
        s.entry_trunc = s.entry_trunc + 1u;
        s.pat_entry_trunc[pat] = s.pat_entry_trunc[pat] + 1u;
    }
    if (rec->flags & GTA4L_WORK2_META_DRAW_TRUNC) {
        s.draw_trunc = s.draw_trunc + 1u;
        s.pat_draw_trunc[pat] = s.pat_draw_trunc[pat] + 1u;
    }
    if (rec->flags & GTA4L_WORK2_META_SECOND_DRAW) {
        s.second_draw = s.second_draw + 1u;
        s.pat_second[pat] = s.pat_second[pat] + 1u;
    }
    if (rec->flags & GTA4L_WORK2_META_D0_TS_VALID) {
        s.d0_valid = s.d0_valid + 1u;
        s.pat_d0_valid[pat] = s.pat_d0_valid[pat] + 1u;
    }
    if (rec->flags & GTA4L_WORK2_META_D1_TS_VALID) {
        s.d1_valid = s.d1_valid + 1u;
        s.pat_d1_valid[pat] = s.pat_d1_valid[pat] + 1u;
    }
    if (rec->flags & GTA4L_WORK2_META_DETAIL_VALID) {
        s.detail = s.detail + 1u;
        s.pat_detail[pat] = s.pat_detail[pat] + 1u;
        const bool occ_valid = (rec->flags & GTA4L_WORK2_META_OCC_VALID) != 0u;
        const uint32_t of = rec->occ_flags;
        for (unsigned b = 0; b < 12u; ++b) {
            if (of & (1u << b)) s.pat_occ_flag[pat][b] = s.pat_occ_flag[pat][b] + 1u;
        }
        if (of & GTA4L_WORK2_OCC_PASS_NONZERO) {
            const uint32_t why = (of >> GTA4L_WORK2_OCC_WHY_SHIFT) & 0xFu;
            s.pat_occ_why[pat][why] = s.pat_occ_why[pat][why] + 1u;
        }
        if (occ_valid) {
            s.occ_valid = s.occ_valid + 1u;
            s.pat_occ_valid[pat] = s.pat_occ_valid[pat] + 1u;
            s.gp_occ_valid[gest][pat] = s.gp_occ_valid[gest][pat] + 1u;
            s.pat_occ_surv[pat] += rec->n_surv;
            s.pat_occ_geom[pat] += rec->n_geom;
            s.pat_occ_cand[pat] += rec->n_cand;
            s.pat_occ_opt[pat] += rec->n_opt;
            s.pat_occ_cov[pat] += rec->n_cov;
            s.pat_occ_union[pat] += rec->n_union;
            s.pat_occ_cap[pat] += rec->n_cap;
            s.pat_occ_save[pat] += rec->save_kpx;
            s.pat_occ_save_opt[pat] += rec->save_opt_kpx;
            s.pat_occ_cover[pat] += rec->cover_kpx;
            s.pat_occ_wstrict[pat] += rec->w_strict_us;
            s.pat_occ_wopt[pat] += rec->w_opt_us;
            s.pat_occ_tsbad[pat] += rec->ts_bad;
            s.pat_occ_alignbad[pat] += rec->align_bad;
            s.gp_occ_surv[gest][pat] += rec->n_surv;
            s.gp_occ_geom[gest][pat] += rec->n_geom;
            s.gp_occ_cand[gest][pat] += rec->n_cand;
            s.gp_occ_opt[gest][pat] += rec->n_opt;
            s.gp_occ_save[gest][pat] += rec->save_kpx;
            s.gp_occ_save_opt[gest][pat] += rec->save_opt_kpx;
            s.gp_occ_wstrict[gest][pat] += rec->w_strict_us;
            s.gp_occ_wopt[gest][pat] += rec->w_opt_us;
        } else {
            s.occ_bad = s.occ_bad + 1u;
            s.pat_occ_bad[pat] = s.pat_occ_bad[pat] + 1u;
            s.gp_occ_bad[gest][pat] = s.gp_occ_bad[gest][pat] + 1u;
            if (of & GTA4L_WORK2_OCC_FALLBACK) {
                s.occ_fallback = s.occ_fallback + 1u;
                s.pat_occ_fallback[pat] = s.pat_occ_fallback[pat] + 1u;
            }
        }
        if (s.occ_log_n < GTA4L_WORK2_OCC_LOG_MAX) {
            Work2OccSample &e = s.occ_log[s.occ_log_n++];
            e.valid = occ_valid ? 1u : 0u;
            e.loop = la->loop;
            e.gesture = gest;
            e.pattern = pat;
            e.mode = mode;
            e.missed = la->missed;
            e.cp_us = la->cp_us;
            e.interval_us = la->interval_us;
            e.occ_flags = of;
            e.ts_bad = rec->ts_bad;
            e.align_bad = rec->align_bad;
            e.top_ord = rec->top_ord;
            e.top_flags = rec->top_flags;
            e.top_us = rec->top_us;
            e.top_save_kpx = rec->top_save_kpx;
            e.top_region_kpx = rec->top_region_kpx;
            e.n_surv = rec->n_surv;
            e.n_geom = rec->n_geom;
            e.n_cand = rec->n_cand;
            e.n_opt = rec->n_opt;
            e.n_cov = rec->n_cov;
            e.n_union = rec->n_union;
            e.n_cap = rec->n_cap;
            e.save_kpx = rec->save_kpx;
            e.save_opt_kpx = rec->save_opt_kpx;
            e.cover_kpx = rec->cover_kpx;
            e.w_strict_us = rec->w_strict_us;
            e.w_opt_us = rec->w_opt_us;
            e.fence = rec->fence;
        } else {
            s.occ_log_drop = s.occ_log_drop + 1u;
        }
    }
    if ((rec->flags & GTA4L_WORK2_META_TIMING_OK) == 0u) s.timing_bad = s.timing_bad + 1u;
    if ((rec->flags & GTA4L_WORK2_META_CENSUS_OVF) != 0u) s.census_ovf = s.census_ovf + 1u;
    if (rec->pattern != la->pattern) s.pattern_mismatch = s.pattern_mismatch + 1u;
}
static void work2OnSampleLocked(const struct gta4l_work2_record *rec)
{
    if (rec->sample_seq == 0u) {gWork2Torn = gWork2Torn + 1u; return;}
    if (gWork2LastSeq != 0u && (int32_t)(rec->sample_seq - gWork2LastSeq) <= 0) {
        if (rec->sample_seq == gWork2LastSeq) gWork2Dup = gWork2Dup + 1u;
        else gWork2Stale = gWork2Stale + 1u;
        return;
    }
    gWork2LastSeq = rec->sample_seq;
    gWork2Cur.samples_seen = gWork2Cur.samples_seen + 1u;
    if (rec->fence == 0ull) {gWork2DropSample = gWork2DropSample + 1u; return;}
    for (uint32_t i = 0; i < GTA4L_WORK2_LATCH_MAX; ++i) {
        if (gWork2Latches[i].valid && gWork2Latches[i].fence == rec->fence) {
            Work2Latch la = gWork2Latches[i];
            gWork2Latches[i].valid = 0u;
            if (la.sub_seq != rec->sample_seq) gWork2Cur.seq_mismatch = gWork2Cur.seq_mismatch + 1u;
            work2JoinLocked(rec, &la);
            return;
        }
    }
    uint32_t slot = GTA4L_WORK2_SAMPLE_MAX;
    for (uint32_t i = 0; i < GTA4L_WORK2_SAMPLE_MAX; ++i) {
        if (gWork2Wait[i].valid && gWork2Wait[i].rec.fence == rec->fence) {
            gWork2Dup = gWork2Dup + 1u;
            return;
        }
        if (!gWork2Wait[i].valid && slot == GTA4L_WORK2_SAMPLE_MAX) slot = i;
    }
    if (slot == GTA4L_WORK2_SAMPLE_MAX) {
        // Unmatched notes from outside phase 1 must not block a new sampled latch: evict the oldest.
        slot = 0u;
        for (uint32_t i = 1; i < GTA4L_WORK2_SAMPLE_MAX; ++i) {
            if ((int32_t)(gWork2Wait[i].seq - gWork2Wait[slot].seq) < 0) slot = i;
        }
        gWork2EvictSample = gWork2EvictSample + 1u;
    }
    gWork2Wait[slot].valid = 1u;
    gWork2Wait[slot].gen = gWork2Gen;
    gWork2Wait[slot].seq = ++gWork2WaitSeq;
    gWork2Wait[slot].rec = *rec;
}
static void work2InvalidatePendingLocked(void)
{
    uint32_t n = 0u;
    for (uint32_t i = 0; i < GTA4L_WORK2_LATCH_MAX; ++i) {
        if (gWork2Latches[i].valid) {gWork2Latches[i].valid = 0u; ++n;}
    }
    for (uint32_t i = 0; i < GTA4L_WORK2_SAMPLE_MAX; ++i) {
        if (gWork2Wait[i].valid) {gWork2Wait[i].valid = 0u; ++n;}
    }
    gWork2EpochInvalid = gWork2EpochInvalid + n;
}
static void work2ScanNotesLocked(void)
{
    if (gWork != 2) return;
    volatile uint32_t *rows = native_adreno_pass_log;
    if (!rows) return;
    const uint32_t total = __atomic_load_n(&native_adreno_pass_count, __ATOMIC_ACQUIRE);
    const uint32_t epoch = native_adreno_recovery[0];
    if (!gWork2Init) {
        gWork2ScanTotal = total; gWork2Init = 1u; gWork2Epoch = epoch; gWork2Pid = 0u;
        return;
    }
    if (epoch != gWork2Epoch) {
        gWork2Epoch = epoch;
        gWork2LastSeq = 0u;
        gWork2Pid = 0u;
        work2InvalidatePendingLocked();
    }
    uint32_t last = gWork2ScanTotal;
    if (total < last) last = 0u;
    uint32_t delta = total - last;
    if (delta > GTA4L_WORK_ROWS) {
        gWork2DropSample = gWork2DropSample + (delta - GTA4L_WORK_ROWS);
        last = total - GTA4L_WORK_ROWS;
    }
    for (uint32_t n = last; n < total; ++n) {
        volatile uint32_t *row = rows + (n % GTA4L_WORK_ROWS) * (2u + GTA4L_WORK2_WORDS);
        // The writer reserves a row (count increment) before filling it. A row that is not a
        // finished GWP4 yet stays pending; only repeated failure retires it as torn.
        if (row[0] == 0u) {
            if (gWork2RetryRow == n + 1u && ++gWork2RetryN >= 8u) {
                gWork2Torn = gWork2Torn + 1u;
                gWork2ScanTotal = n + 1u;
                gWork2RetryRow = gWork2RetryN = 0u;
                continue;
            }
            gWork2RetryRow = n + 1u;
            break;
        }
        if (row[0] != GTA4L_WORK2_WORDS) {gWork2ScanTotal = n + 1u; continue;}
        const uint32_t pid = row[1];
        if (pid && gWork2Pid && pid != gWork2Pid) {gWork2LastSeq = 0u; work2InvalidatePendingLocked();}
        if (pid) gWork2Pid = pid;
        uint32_t words[GTA4L_WORK2_WORDS];
        for (unsigned i = 0; i < GTA4L_WORK2_WORDS; ++i) words[i] = row[2u + i];
        if (words[0] != GTA4L_WORK2_MAGIC) {
            if (words[0] == GTA4L_WORK_MAGIC) {
                // A finished schema 3 census row sharing the ring: skip without touching counters.
                gWork2RetryRow = gWork2RetryN = 0u;
                gWork2ScanTotal = n + 1u;
                continue;
            }
            // Magic not written yet (old row or reserved slot): bounded retry.
            if (gWork2RetryRow == n + 1u && ++gWork2RetryN >= 8u) {
                gWork2Torn = gWork2Torn + 1u;
                gWork2ScanTotal = n + 1u;
                gWork2RetryRow = gWork2RetryN = 0u;
                continue;
            }
            gWork2RetryRow = n + 1u;
            break;
        }
        struct gta4l_work2_record rec;
        if (gta4l_work2_decode(words, 0u, &rec) != 0) {
            __asm__ volatile("dmb ish" ::: "memory");
            for (unsigned i = 0; i < GTA4L_WORK2_WORDS; ++i) words[i] = row[2u + i];
            if (gta4l_work2_decode(words, 0u, &rec) != 0) {
                if (gWork2RetryRow == n + 1u && ++gWork2RetryN >= 8u) {
                    gWork2Torn = gWork2Torn + 1u;
                    gWork2ScanTotal = n + 1u;
                    gWork2RetryRow = gWork2RetryN = 0u;
                    continue;
                }
                gWork2RetryRow = n + 1u;
                break;
            }
        }
        gWork2RetryRow = gWork2RetryN = 0u;
        work2OnSampleLocked(&rec);
        gWork2ScanTotal = n + 1u;
    }
}
static void work2AddLatch(const FlipAsync &a, uint32_t intervalUs, uint32_t missed)
{
    if (gWork != 2) return;
    work2Lock();
    Work2Latch l{};
    l.fence = (a.exactFence && a.exactRing == 0u && a.exactWant != 0u &&
               a.recovery0 == native_adreno_recovery[0]) ? uint64_t(a.exactWant) : 0ull;
    l.loop = gWork2LoopNow;
    l.gesture = gGestureIdx <= 4u ? gGestureIdx : 0u;
    l.pattern = a.workPattern;
    l.class_id = a.workValid ? a.workClass : 0u;
    l.interval_us = intervalUs;
    l.missed = missed;
    l.cp_us = a.workCpOk ? (uint32_t)(a.workCpUs > 0xFFFFFFFFull ? 0xFFFFFFFFull : a.workCpUs) : 0u;
    l.copy_cat = a.workCopyCat;
    l.copy_gap = a.workCopyGapBucket;
    l.copy_blocked = a.workCopyBlocked ? 1u : 0u;
    l.arm_wait_us = (uint32_t)((a.armUs > a.swapUs ? a.armUs - a.swapUs : 0ull) > 0xFFFFFFFFull
                               ? 0xFFFFFFFFull : (a.armUs > a.swapUs ? a.armUs - a.swapUs : 0ull));
    l.latch_us = (uint32_t)(a.latchUs > 0xFFFFFFFFull ? 0xFFFFFFFFull : a.latchUs);
    l.gen = gWork2Gen;
    l.seq = ++gWork2LatchSeq;
    l.sub_seq = a.workSeq;
    l.expected = (a.workValid && a.workSeq != 0u &&
                  ((a.workSeq - 1u) % GTA4L_WORK2_SAMPLE_STEP) == 0u) ? 1u : 0u;
    l.valid = 1u;
    if (l.expected) gWork2Cur.expected = gWork2Cur.expected + 1u;
    work2ScanNotesLocked();
    if (l.fence != 0ull) {
        for (uint32_t i = 0; i < GTA4L_WORK2_SAMPLE_MAX; ++i) {
            if (gWork2Wait[i].valid && gWork2Wait[i].rec.fence == l.fence) {
                struct gta4l_work2_record rec = gWork2Wait[i].rec;
                gWork2Wait[i].valid = 0u;
                if (l.sub_seq != rec.sample_seq) gWork2Cur.seq_mismatch = gWork2Cur.seq_mismatch + 1u;
                work2JoinLocked(&rec, &l);
                work2Unlock();
                return;
            }
        }
        uint32_t slot = GTA4L_WORK2_LATCH_MAX;
        for (uint32_t i = 0; i < GTA4L_WORK2_LATCH_MAX; ++i) {
            if (!gWork2Latches[i].valid) {slot = i; break;}
        }
        if (slot == GTA4L_WORK2_LATCH_MAX) {
            // Prefer evicting the oldest unsampled latch so a sampled latch can wait for its Note.
            uint32_t oldest_any = 0u, oldest_unexpected = GTA4L_WORK2_LATCH_MAX;
            for (uint32_t i = 1; i < GTA4L_WORK2_LATCH_MAX; ++i) {
                if ((int32_t)(gWork2Latches[i].seq - gWork2Latches[oldest_any].seq) < 0) oldest_any = i;
            }
            for (uint32_t i = 0; i < GTA4L_WORK2_LATCH_MAX; ++i) {
                if (!gWork2Latches[i].expected &&
                    (oldest_unexpected == GTA4L_WORK2_LATCH_MAX ||
                     (int32_t)(gWork2Latches[i].seq - gWork2Latches[oldest_unexpected].seq) < 0))
                    oldest_unexpected = i;
            }
            if (oldest_unexpected != GTA4L_WORK2_LATCH_MAX) {
                slot = oldest_unexpected;
            } else {
                slot = oldest_any;
                if (gWork2Latches[slot].expected) gWork2EvictExpected = gWork2EvictExpected + 1u;
            }
            gWork2EvictLatch = gWork2EvictLatch + 1u;
        }
        gWork2Latches[slot] = l;
        work2Unlock();
        return;
    }
    gWork2DropLatch = gWork2DropLatch + 1u;
    work2Unlock();
}
static void work2AttributeFrame(uint32_t pattern, bool cpOk, uint64_t cpUs)
{
    if (gWork != 2 || !cpOk) return;
    if (pattern >= 5u) pattern = 0u;
    work2Lock();
    gWork2Cur.cp_all_n[pattern] = gWork2Cur.cp_all_n[pattern] + 1u;
    gWork2Cur.cp_all_us[pattern] = gWork2Cur.cp_all_us[pattern] + cpUs;
    work2Unlock();
}
static void work2ResetLoop(uint32_t loop)
{
    if (gWork != 2) return;
    work2Lock();
    gWork2LoopNow = loop;
    gWork2Gen = gWork2Gen + 1u;
    memset(&gWork2Cur, 0, sizeof gWork2Cur);
    for (uint32_t i = 0; i < GTA4L_WORK2_LATCH_MAX; ++i) {
        if (gWork2Latches[i].valid && gWork2Gen > gWork2Latches[i].gen + GTA4L_WORK2_TTL) {
            gWork2Latches[i].valid = 0u;
            gWork2ExpiredLatch = gWork2ExpiredLatch + 1u;
        }
    }
    for (uint32_t i = 0; i < GTA4L_WORK2_SAMPLE_MAX; ++i) {
        if (gWork2Wait[i].valid && gWork2Gen > gWork2Wait[i].gen + GTA4L_WORK2_TTL) {
            gWork2Wait[i].valid = 0u;
            gWork2ExpiredSample = gWork2ExpiredSample + 1u;
        }
    }
    work2ScanNotesLocked();
    work2Unlock();
}
static void work2LogLoop(uint32_t loop)
{
    if (gWork != 2) return;
    work2Lock();
    work2ScanNotesLocked();
    gWork2LogCopy = gWork2Cur;
    uint32_t pendL = 0u, pendS = 0u;
    for (uint32_t i = 0; i < GTA4L_WORK2_LATCH_MAX; ++i) if (gWork2Latches[i].valid) ++pendL;
    for (uint32_t i = 0; i < GTA4L_WORK2_SAMPLE_MAX; ++i) if (gWork2Wait[i].valid) ++pendS;
    const uint32_t dropL = gWork2DropLatch, dropS = gWork2DropSample, torn = gWork2Torn,
        dup = gWork2Dup, stale = gWork2Stale, expL = gWork2ExpiredLatch, expS = gWork2ExpiredSample,
        lateLogs = gWork2LateLogs, evictL = gWork2EvictLatch, evictE = gWork2EvictExpected,
        evictS = gWork2EvictSample, inv = gWork2EpochInvalid;
    memcpy(gWork2LogLate, gWork2Late, sizeof gWork2Late);
    memset(gWork2Late, 0, sizeof gWork2Late);
    work2Unlock();
    Work2LoopStats &s = gWork2LogCopy;
    GN_LOG("touch work2 loop %u exp=%u seen=%u s=%u late=%u seqm=%u detail=%u occv=%u occb=%u ofb=%u olog=%u/%u truncE=%u truncD=%u d1p=%u d0v=%u d1v=%u inv=%u dropL=%u dropS=%u evictL=%u evictE=%u evictS=%u torn=%u dup=%u stale=%u expL=%u expS=%u pendL=%u pendS=%u lateLog=%u mode=%u/%u/%u/%u",
           loop, s.expected, s.samples_seen, s.samples, s.late_samples, s.seq_mismatch, s.detail,
           s.occ_valid, s.occ_bad, s.occ_fallback, s.occ_log_n, s.occ_log_drop,
           s.entry_trunc, s.draw_trunc, s.second_draw, s.d0_valid, s.d1_valid, inv,
           dropL, dropS, evictL, evictE, evictS, torn, dup, stale, expL, expS, pendL, pendS, lateLogs,
           s.mode_samples[0], s.mode_samples[1], s.mode_samples[2], s.mode_samples[3]);
    GN_LOG("touch work2 mode loop %u m0=%u/%llu m1=%u/%llu m2=%u/%llu m3=%u/%llu",
           loop, s.mode_samples[0], (unsigned long long)s.mode_body[0], s.mode_samples[1],
           (unsigned long long)s.mode_body[1], s.mode_samples[2], (unsigned long long)s.mode_body[2],
           s.mode_samples[3], (unsigned long long)s.mode_body[3]);
    GN_LOG("touch work2 gest loop %u g1=%u/%llu/%u/%llu g2=%u/%llu/%u/%llu g3=%u/%llu/%u/%llu g4=%u/%llu/%u/%llu",
           loop, s.gest_samples[1], (unsigned long long)s.gest_body[1], s.gest_samp_n[1],
           (unsigned long long)s.gest_samp_us[1], s.gest_samples[2], (unsigned long long)s.gest_body[2],
           s.gest_samp_n[2], (unsigned long long)s.gest_samp_us[2], s.gest_samples[3],
           (unsigned long long)s.gest_body[3], s.gest_samp_n[3], (unsigned long long)s.gest_samp_us[3],
           s.gest_samples[4], (unsigned long long)s.gest_body[4], s.gest_samp_n[4],
           (unsigned long long)s.gest_samp_us[4]);
    {
        char wl[512];
        size_t used = (size_t)snprintf(wl, sizeof wl, "touch work2 cp loop %u", loop);
        for (unsigned p = 0; p < 5u && used < sizeof wl; ++p) {
            used += (size_t)snprintf(wl + used, sizeof wl - used, " p%u=%llu/%llu/%llu/%llu", p,
                (unsigned long long)s.cp_all_n[p], (unsigned long long)s.cp_samp_n[p],
                (unsigned long long)s.cp_all_us[p], (unsigned long long)s.cp_samp_us[p]);
        }
        if (used < sizeof wl) GN_LOG("%s", wl);
    }
    for (unsigned p = 0; p < 5u; ++p) {
        if (!s.pat_samples[p] && !s.cp_all_n[p]) continue;
        GN_LOG("touch work2 pat loop %u p%u s=%u det=%u ov=%u ob=%u n=%llu ng=%llu nc=%llu no=%llu cv=%llu un=%llu cap=%llu sk=%llu so=%llu ck=%llu ws=%llu wo=%llu tsb=%llu alb=%llu b=%llu t=%llu f=%llu m=%llu tl=%llu sl=%llu d0=%llu d1=%llu pt=%llu",
               loop, p, s.pat_samples[p], s.pat_detail[p], s.pat_occ_valid[p], s.pat_occ_bad[p],
               (unsigned long long)s.pat_occ_surv[p], (unsigned long long)s.pat_occ_geom[p],
               (unsigned long long)s.pat_occ_cand[p], (unsigned long long)s.pat_occ_opt[p],
               (unsigned long long)s.pat_occ_cov[p], (unsigned long long)s.pat_occ_union[p],
               (unsigned long long)s.pat_occ_cap[p], (unsigned long long)s.pat_occ_save[p],
               (unsigned long long)s.pat_occ_save_opt[p], (unsigned long long)s.pat_occ_cover[p],
               (unsigned long long)s.pat_occ_wstrict[p], (unsigned long long)s.pat_occ_wopt[p],
               (unsigned long long)s.pat_occ_tsbad[p], (unsigned long long)s.pat_occ_alignbad[p],
               (unsigned long long)s.pat_body[p], (unsigned long long)s.pat_timed[p],
               (unsigned long long)s.pat_full[p], (unsigned long long)s.pat_mid[p],
               (unsigned long long)s.pat_tail[p], (unsigned long long)s.pat_slow[p],
               (unsigned long long)s.pat_d0[p], (unsigned long long)s.pat_d1[p],
               (unsigned long long)s.pat_pair_tail[p]);
        if (!s.pat_samples[p]) continue;
        GN_LOG("touch work2 qual loop %u p%u tr=%u/%u d1p=%u d0v=%u d1v=%u fb=%u",
               loop, p, s.pat_entry_trunc[p], s.pat_draw_trunc[p], s.pat_second[p],
               s.pat_d0_valid[p], s.pat_d1_valid[p], s.pat_occ_fallback[p]);
        GN_LOG("touch work2 occf loop %u p%u f0=%u f1=%u f2=%u f3=%u f4=%u f5=%u f6=%u f7=%u f8=%u f9=%u f10=%u f11=%u",
               loop, p, s.pat_occ_flag[p][0], s.pat_occ_flag[p][1], s.pat_occ_flag[p][2],
               s.pat_occ_flag[p][3], s.pat_occ_flag[p][4], s.pat_occ_flag[p][5],
               s.pat_occ_flag[p][6], s.pat_occ_flag[p][7], s.pat_occ_flag[p][8],
               s.pat_occ_flag[p][9], s.pat_occ_flag[p][10], s.pat_occ_flag[p][11]);
        GN_LOG("touch work2 ocwhy loop %u p%u w1=%u w2=%u w3=%u w4=%u w5=%u w6=%u w7=%u w8=%u",
               loop, p, s.pat_occ_why[p][1], s.pat_occ_why[p][2], s.pat_occ_why[p][3],
               s.pat_occ_why[p][4], s.pat_occ_why[p][5], s.pat_occ_why[p][6],
               s.pat_occ_why[p][7], s.pat_occ_why[p][8]);
    }
    {
        char sl[384];
        size_t used = (size_t)snprintf(sl, sizeof sl, "touch work2 sel loop %u", loop);
        for (unsigned c = 0; c < 16u && used < sizeof sl; ++c)
            used += (size_t)snprintf(sl + used, sizeof sl - used, " c%u=%u", c, s.sel_counts[c]);
        if (used < sizeof sl) GN_LOG("%s", sl);
    }
    for (unsigned g = 1; g < 5u; ++g) {
        for (unsigned p = 0; p < 5u; ++p) {
            const unsigned missTotal = s.gp_miss[g][p][0] + s.gp_miss[g][p][1] + s.gp_miss[g][p][2] +
                                       s.gp_miss[g][p][3] + s.gp_miss[g][p][4];
            if (!s.gp_samples[g][p] && !missTotal) continue;
            GN_LOG("touch work2 gp loop %u g%u p%u s=%u b=%llu cpn=%llu cpu=%llu m0=%u/%llu m1=%u/%llu m2=%u/%llu m3=%u/%llu ms=%u/%u/%u/%u/%u",
                   loop, g, p, s.gp_samples[g][p], (unsigned long long)s.gp_body[g][p],
                   (unsigned long long)s.gp_cp_n[g][p], (unsigned long long)s.gp_cp_us[g][p],
                   s.gpm_samples[g][p][0], (unsigned long long)s.gpm_body[g][p][0],
                   s.gpm_samples[g][p][1], (unsigned long long)s.gpm_body[g][p][1],
                   s.gpm_samples[g][p][2], (unsigned long long)s.gpm_body[g][p][2],
                   s.gpm_samples[g][p][3], (unsigned long long)s.gpm_body[g][p][3],
                   s.gp_miss[g][p][0], s.gp_miss[g][p][1], s.gp_miss[g][p][2],
                   s.gp_miss[g][p][3], s.gp_miss[g][p][4]);
        }
    }
    for (unsigned g = 1; g < 5u; ++g) {
        for (unsigned p = 0; p < 5u; ++p) {
            if (!s.gp_samples[g][p]) continue;
            GN_LOG("touch work2 occgp loop %u g%u p%u v=%u b=%u n=%llu ng=%llu nc=%llu no=%llu sk=%llu so=%llu ws=%llu wo=%llu",
                   loop, g, p, s.gp_occ_valid[g][p], s.gp_occ_bad[g][p],
                   (unsigned long long)s.gp_occ_surv[g][p], (unsigned long long)s.gp_occ_geom[g][p],
                   (unsigned long long)s.gp_occ_cand[g][p], (unsigned long long)s.gp_occ_opt[g][p],
                   (unsigned long long)s.gp_occ_save[g][p], (unsigned long long)s.gp_occ_save_opt[g][p],
                   (unsigned long long)s.gp_occ_wstrict[g][p], (unsigned long long)s.gp_occ_wopt[g][p]);
        }
    }
    for (uint32_t i = 0; i < s.occ_log_n && i < GTA4L_WORK2_OCC_LOG_MAX; ++i) {
        const Work2OccSample &e = s.occ_log[i];
        GN_LOG("touch work2 occ loop %u g%u p%u m%u fence=%llu v=%u fl=%04x n=%u ng=%u nc=%u no=%u cv=%u un=%u cap=%u sk=%u so=%u ck=%u ws=%u wo=%u ord=%u tf=%02x tus=%u tsk=%u trk=%u tsb=%u alb=%u miss=%u cp=%u int=%u",
               e.loop, e.gesture, e.pattern, e.mode, (unsigned long long)e.fence, e.valid,
               e.occ_flags & 0xFFFFu, e.n_surv, e.n_geom, e.n_cand, e.n_opt, e.n_cov, e.n_union,
               e.n_cap, e.save_kpx, e.save_opt_kpx, e.cover_kpx, e.w_strict_us, e.w_opt_us,
               e.top_ord, e.top_flags & 0xFFu, e.top_us, e.top_save_kpx, e.top_region_kpx,
               e.ts_bad, e.align_bad, e.missed, e.cp_us, e.interval_us);
    }
    for (unsigned i = 0; i < 8u; ++i) {
        if (!gWork2LogLate[i].valid) continue;
        GN_LOG("touch work2 late origin=%u now=%u n=%u det=%u g=%u p=%u m=%u body=%llu cp=%llu d0=%llu d1=%llu",
               gWork2LogLate[i].origin, loop, gWork2LogLate[i].samples, gWork2LogLate[i].detail,
               gWork2LogLate[i].gest, gWork2LogLate[i].pat, gWork2LogLate[i].mode,
               (unsigned long long)gWork2LogLate[i].body_us, (unsigned long long)gWork2LogLate[i].cp_us,
               (unsigned long long)gWork2LogLate[i].d0_us, (unsigned long long)gWork2LogLate[i].d1_us);
    }
}
// The IRQ records just its timestamp. The finish worker classifies only actual
// skipped refreshes. No inferred vsync times on the polled fallback path.
static void workAttributeMiss(const FlipAsync &a, uint32_t stage, uint32_t lateUs, uint32_t n)
{
    if (!gWork || !n) return;
    const uint32_t cls = a.workValid && a.workClass < GTA4L_WORK_CLASS_COUNT ? a.workClass : 0u;
    const uint32_t gi = gGestureIdx <= 4u ? gGestureIdx : 0u;
    if (gWork == 2) {
        const uint32_t pat = a.workPattern < 5u ? a.workPattern : 0u;
        const uint32_t st = stage < GTA4L_WAIT_COUNT ? stage : uint32_t(GTA4L_WAIT_UNKNOWN);
        work2Lock();
        if (gi < 5u && pat < 5u && st < 5u) gWork2Cur.gp_miss[gi][pat][st] += n;
        work2Unlock();
    }
    for (uint32_t i = 0; i < n; ++i) {
        gWorkClsMiss[cls] = gWorkClsMiss[cls] + 1u;
        gWorkGestMiss[gi][cls] = gWorkGestMiss[gi][cls] + 1u;
        if (a.workCandidate) {
            gWorkClsCandMiss[cls] = gWorkClsCandMiss[cls] + 1u;
            gWorkGestCandMiss[gi] = gWorkGestCandMiss[gi] + 1u;
        }
        if (a.workCopyCat < 5u) gWorkCopyOrderMiss[a.workCopyCat] = gWorkCopyOrderMiss[a.workCopyCat] + 1u;
        if (stage == GTA4L_WAIT_LATCH) gWorkClsArmed[cls] = gWorkClsArmed[cls] + 1u;
        if (stage == GTA4L_WAIT_ARM && lateUs <= 2000u) gWorkClsLate2[cls] = gWorkClsLate2[cls] + 1u;
        if (stage == GTA4L_WAIT_ARM && lateUs <= 5000u) gWorkClsLate5[cls] = gWorkClsLate5[cls] + 1u;
        if (a.workCopyGapBucket < 3u) gWorkCopyGapMiss[a.workCopyGapBucket] = gWorkCopyGapMiss[a.workCopyGapBucket] + 1u;
        if (a.workCopyBlocked) {
            gWorkCopySubMiss = gWorkCopySubMiss + 1u;
            if (a.workSeqKind == 1u) gWorkCopySubAdjMiss = gWorkCopySubAdjMiss + 1u;
        }
    }
}
static void noteMisses(const FlipAsync &a, uint64_t prevTick, uint64_t prevUs, uint32_t missed)
{
    if (!prevTick || !a.latchVsync || a.latchVsync <= prevTick || missed >= kTickHistory) {
        gMissStage[GTA4L_WAIT_UNKNOWN] = gMissStage[GTA4L_WAIT_UNKNOWN] + missed;
        workAttributeMiss(a, GTA4L_WAIT_UNKNOWN, 0u, missed);
        return;
    }
    for (uint32_t i = 1; i <= missed; ++i) {
        const uint64_t tick = __atomic_load_n(&gTickUs[(prevTick + i) % kTickHistory], __ATOMIC_ACQUIRE);
        const auto stage = gta4l_present_stage_at(prevUs, tick, a.reqUs, a.swapUs, a.armUs, a.latchUs);
        gMissStage[stage] = gMissStage[stage] + 1;
        if (stage == GTA4L_WAIT_ARM) {
            if (a.armUs - tick <= 2000) gArmLate2ms = gArmLate2ms + 1;
            if (a.armUs - tick <= 5000) gArmLate5ms = gArmLate5ms + 1;
        }
        workAttributeMiss(a, uint32_t(stage), stage == GTA4L_WAIT_ARM ? uint32_t(a.armUs - tick) : 0u, 1u);
    }
}
// The monitor's `metal flip async` line: flips shown, armed on the swap, by the GPU interrupt, by a vsync, by the worker, GPU
// waits cut at 100 ms, latch timeouts, failed flips, superseded swaps (the display), drains, and per flip the wait for the GPU
// and the latency from the swap to the vsync that showed it (mean/max).
volatile uint32_t gAsyncFlips, gAsyncNow, gAsyncByGpuIrq, gAsyncByVsync, gAsyncByWorker, gAsyncGpuTimeouts,
    gAsyncLatchTimeouts, gAsyncFails, gAsyncSuperseded, gAsyncDrains, gAsyncLatMaxUs;
volatile uint64_t gAsyncGpuWaitUs, gAsyncLatUs;
// Whether the GPU work issued before the swap has retired (gDpu.lock held). Fail closed when fence state is unavailable.
bool flipAsyncFencesDone()
{
    uint32_t f[4] = {};
    if (!native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3])) return false;
    if (gAsync.exactFence) {
        const uint32_t hw = gAsync.exactRing == 1 ? f[3] : f[1];
        return int32_t(hw - gAsync.exactWant) >= 0;
    }
    return int32_t(f[1] - gAsync.want0) >= 0 && int32_t(f[3] - gAsync.want1) >= 0;
}
// Writes the flip (gDpu.lock held, state kAsyncGpu): flipLatch's register writes without its wait.
void flipAsyncArm(uint64_t us, volatile uint32_t *by)
{
    Flip &f = gFlip;
    FlipAsync &a = gAsync;
    flipWr(f.sspp, 0x14, a.addr);
    flipWr(f.sspp, 0x24, (f.origStride & 0xffff0000u) | (a.stride & 0xffffu));
    __asm__ volatile("dsb sy" ::: "memory");
    flipWr(f.ctl, 0x18, f.flushBits);
    a.armUs = us > a.swapUs ? us : a.swapUs;   // a vsync's time is read before the lock
    a.state = kAsyncArmed;
    gAsyncGpuWaitUs = gAsyncGpuWaitUs + (a.armUs - a.swapUs);
    *by = *by + 1;
}
// From the GPU interrupt (interrupts masked): a flip waiting for its fences is armed as soon as they retire.
void flipAsyncGpu()
{
    if (__atomic_load_n(&gAsync.state, __ATOMIC_ACQUIRE) != kAsyncGpu || !gDpu.lock) return;
    IOSimpleLockLock(gDpu.lock);
    if (gAsync.state == kAsyncGpu && flipAsyncFencesDone()) flipAsyncArm(naNow(nullptr), &gAsyncByGpuIrq);
    IOSimpleLockUnlock(gDpu.lock);
}
// From the vsync interrupt: arms a flip whose fences retired without a GPU interrupt, or finds an armed one applied.
void flipAsyncVsync(uint64_t us)
{
    FlipAsync &a = gAsync;
    presentBackSettle();   // also when no GPU interrupt is delivered
    const uint32_t state = __atomic_load_n(&a.state, __ATOMIC_ACQUIRE);
    if ((state != kAsyncGpu && state != kAsyncArmed) || !gDpu.lock) return;
    IOSimpleLockLock(gDpu.lock);
    if (a.state == kAsyncGpu) {
        if (flipAsyncFencesDone()) flipAsyncArm(us, &gAsyncByVsync);
    } else if (a.state == kAsyncArmed && !(flipRd(gFlip.ctl, 0x18) & gFlip.flushBits)) {
        a.latchUs = us > a.armUs ? us : a.armUs;   // `us` was read before the lock, possibly before another CPU armed it
        a.latchVsync = gVsyncIrqs;
        gLatchSeq = gLatchSeq + 1;
        __asm__ volatile("dmb ish" ::: "memory");
        gLastLatchUs[1] = gLastLatchUs[0];
        gLastLatchUs[0] = a.latchUs;
        __asm__ volatile("dmb ish" ::: "memory");
        gLatchSeq = gLatchSeq + 1;
        a.state = kAsyncLatched;
        thread_wakeup(event_t(&a.state));
    }
    IOSimpleLockUnlock(gDpu.lock);
}
// flipOff with a flip in flight: the worker finishes it as failed (the display then presents the swap through the copy path).
void flipAsyncCancel()
{
    if (!gDpu.lock) return;
    const IOInterruptState is = IOSimpleLockLockDisableInterrupt(gDpu.lock);
    if (gAsync.state == kAsyncGpu || gAsync.state == kAsyncArmed) {
        gAsync.state = kAsyncFailed;
        thread_wakeup(event_t(&gAsync.state));
    }
    IOSimpleLockUnlockEnableInterrupt(gDpu.lock, is);
}
// Before anything else uses the slots (gPresent.lock held): waits for a flip in flight to finish, at most 200 ms, with the
// lock released meanwhile. False when it does not.
bool flipAsyncDrain()
{
    if (__atomic_load_n(&gAsync.state, __ATOMIC_ACQUIRE) == kAsyncIdle) return true;
    gAsyncDrains = gAsyncDrains + 1;
    uint64_t deadline = 0;
    clock_interval_to_deadline(200, kMillisecondScale, &deadline);
    while (__atomic_load_n(&gAsync.state, __ATOMIC_ACQUIRE) != kAsyncIdle)
        if (IOLockSleepDeadline(gPresent.lock, &gAsync, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    return __atomic_load_n(&gAsync.state, __ATOMIC_ACQUIRE) == kAsyncIdle;
}
void flipAsyncFinish()
{
    FlipAsync &a = gAsync;
    Present &p = gPresent;
    IOLockLock(p.lock);
    uint64_t lockUs = naNow(nullptr), heldUs = 0;   // kPostLk: the lock's hold time, without the stretches it is dropped
    bool ok = a.state == kAsyncLatched;   // only this thread moves it on from kAsyncLatched or kAsyncFailed
    if (ok && flipFault()) {
        ok = false;
        flipOff(3);
    }
    int doneOk = ok ? 1 : 0;
    if (ok) {
        if (gFlip.zoom && gFlip.zoomSaved && gFlip.zoomApplied && !gFlip.zoomVerified) {
            gFlip.zoomVerified = true;
            const vm_offset_t s = gFlip.sspp;
            GN_LOG("present zoom check ver=%08x a04=%08x a08=%08x a24=%08x a28=%08x a2c=%08x a30=%08x a34=%08x a38=%08x a3c=%08x a4c=%08x a60=%08x b00=%08x b40=%08x b80=%08x d00=%08x",
                   flipRd(s, 0xa00), flipRd(s, 0xa04), flipRd(s, 0xa08), flipRd(s, 0xa24), flipRd(s, 0xa28),
                   flipRd(s, 0xa2c), flipRd(s, 0xa30), flipRd(s, 0xa34), flipRd(s, 0xa38), flipRd(s, 0xa3c),
                   flipRd(s, 0xa4c), flipRd(s, 0xa60), flipRd(s, GTA4L_ZOOM_LUT_Y_OFF),
                   flipRd(s, GTA4L_ZOOM_LUT_Y_OFF + 4u * 16u), flipRd(s, GTA4L_ZOOM_LUT_Y_OFF + 4u * 32u),
                   flipRd(s, GTA4L_ZOOM_LUT_UV_OFF));
        }
        gFlip.shown = a.slot;
        gFlipFrames = gFlipFrames + 1;
        const uint64_t latch = a.latchUs - a.armUs;   // `metal flip` latch=: from the flush to the vsync that applied it
        gFlipLatchUs = gFlipLatchUs + latch;
        if (latch > gFlipLatchMaxUs) gFlipLatchMaxUs = uint32_t(latch);
        gPresentFrames = gPresentFrames + 1;
        gAsyncFlips = gAsyncFlips + 1;
        const uint64_t latency = a.latchUs - a.swapUs;
        gAsyncLatUs = gAsyncLatUs + latency;
        if (latency > gAsyncLatMaxUs) gAsyncLatMaxUs = uint32_t(latency);
        // Active-window DPU latch cadence, refresh-count histogram and input-to-latch latency.
        const uint32_t phase = gActivePhase;
        if (phase != 0) {
            gActiveLatches = gActiveLatches + 1;
            if (a.slot != gActiveLastSlot) gActiveNewSurfLatches = gActiveNewSurfLatches + 1;
            gActiveLastSlot = a.slot;
            if (phase == 1 && gWork) {
                const uint32_t gi = gGestureIdx <= 4u ? gGestureIdx : 0u;
                gWorkGestFrames[gi] = gWorkGestFrames[gi] + 1u;
                struct gta4l_work_record wr{};
                const bool haveNote = workLookupNote(a, &wr);
                const uint32_t cls = haveNote && wr.primary_class < GTA4L_WORK_CLASS_COUNT
                    ? wr.primary_class : 0u;
                const bool cand = haveNote && (wr.features & GTA4L_WORK_F_CAND_FULL_BLEND) != 0u;
                a.workValid = haveNote ? 1u : 0u;
                a.workClass = cls;
                a.workCandidate = cand ? 1u : 0u;
                a.workSeq = haveNote ? wr.seq : 0u;
                a.workPattern = haveNote ? work2Pattern(&wr) : 0u;
                a.workSeqKind = 0u;
                a.workCopyGapBucket = 3u;
                a.workCopyBlocked = false;
                a.workCopyCat = 4u;
                gWorkFrames = gWorkFrames + 1u;
                gWorkClsFrames[cls] = gWorkClsFrames[cls] + 1u;
                if (cand) {
                    gWorkClsCandFrames[cls] = gWorkClsCandFrames[cls] + 1u;
                    gWorkGestCandFrames[gi] = gWorkGestCandFrames[gi] + 1u;
                }
                if (haveNote) {
                    gWorkMatched = gWorkMatched + 1u;
                    gWorkGestMatch[gi] = gWorkGestMatch[gi] + 1u;
                    gWorkClsArea[cls] = gWorkClsArea[cls] + wr.large_area_kpx;
                    gWorkClsBlend[cls] = gWorkClsBlend[cls] + wr.blend_area_kpx;
                    if (wr.overflow) gWorkOvf = gWorkOvf + 1u;
                    if (wr.features & GTA4L_WORK_F_OVF_EMIT) gWorkOvfEmit = gWorkOvfEmit + 1u;
                    if (wr.features & GTA4L_WORK_F_OVF_SAT16) gWorkOvfSat16 = gWorkOvfSat16 + 1u;
                    if (wr.features & GTA4L_WORK_F_OVF_SAT8) gWorkOvfSat8 = gWorkOvfSat8 + 1u;
                    if (wr.features & GTA4L_WORK_F_OVF_MIDCAP) gWorkOvfMidCap = gWorkOvfMidCap + 1u;
                    if (wr.features & GTA4L_WORK_F_CAND_AMBIG) gWorkAmbFrames = gWorkAmbFrames + 1u;
                    gWorkMidPasses = gWorkMidPasses + wr.mid_passes;
                    gWorkMidDraws = gWorkMidDraws + wr.mid_draws;
                    gWorkMidTargets = gWorkMidTargets + wr.mid_targets;
                    gWorkMidUnresolved = gWorkMidUnresolved + wr.mid_unresolved;
                    gWorkMidSampledGfx = gWorkMidSampledGfx + wr.mid_sampled_gfx;
                    gWorkMidSampledComp = gWorkMidSampledComp + wr.mid_sampled_compute;
                    gWorkMidPriv = gWorkMidPriv + wr.mid_private;
                    gWorkMidExt = gWorkMidExt + wr.mid_external;
                    gWorkMidAreaSum = gWorkMidAreaSum + wr.mid_area_kpx;
                    gWorkMidFlags = gWorkMidFlags | wr.mid_flags;
                    if (wr.mid_max_w > gWorkMidMaxW) gWorkMidMaxW = wr.mid_max_w;
                    if (wr.mid_max_h > gWorkMidMaxH) gWorkMidMaxH = wr.mid_max_h;
                    gWorkCandPasses = gWorkCandPasses + wr.cand_passes;
                    gWorkCandDraws = gWorkCandDraws + wr.cand_draws;
                    gWorkCandStrict = gWorkCandStrict + wr.cand_strict_draws;
                    gWorkCandAmbig = gWorkCandAmbig + wr.cand_ambig_draws;
                    gWorkCandAreaSum = gWorkCandAreaSum + wr.cand_area_kpx;
                    if (uint64_t(wr.cand_src_w) * wr.cand_src_h >
                        uint64_t(gWorkCandSrcW) * gWorkCandSrcH) {
                        gWorkCandSrcW = wr.cand_src_w;
                        gWorkCandSrcH = wr.cand_src_h;
                    }
                    if (uint64_t(wr.cand_dst_w) * wr.cand_dst_h >
                        uint64_t(gWorkCandDstW) * gWorkCandDstH) {
                        gWorkCandDstW = wr.cand_dst_w;
                        gWorkCandDstH = wr.cand_dst_h;
                    }
                    gWorkReuseChk = gWorkReuseChk + wr.reuse_checked;
                    gWorkReuseHits = gWorkReuseHits + wr.reuse_hits;
                    gWorkReuseMissSig = gWorkReuseMissSig + wr.reuse_miss_sig;
                    gWorkReuseMissGen = gWorkReuseMissGen + wr.reuse_miss_gen;
                    gWorkReuseRejExt = gWorkReuseRejExt + wr.reuse_rej_external;
                    gWorkReuseRejLoad = gWorkReuseRejLoad + wr.reuse_rej_load;
                    gWorkReuseRejBody = gWorkReuseRejBody + wr.reuse_rej_body;
                    gWorkReuseRejUntracked = gWorkReuseRejUntracked + wr.reuse_rej_untracked;
                    gWorkReuseHitsDraws = gWorkReuseHitsDraws + wr.reuse_hits_draws;
                    gWorkReuseHitsKpx = gWorkReuseHitsKpx + wr.reuse_hits_kpx;
                    gWorkReuseHitMid = gWorkReuseHitMid + wr.reuse_hit_mid_passes;
                    gWorkReuseHitFull = gWorkReuseHitFull + wr.reuse_hit_full_passes;
                }
                uint64_t cs = 0, ce = 0, cus = 0;
                const bool cpOk = a.exactFence && a.exactRing == 0u &&
                    a.recovery0 == native_adreno_recovery[0] &&
                    workTimelineUs(a.exactWant, a.recovery0, &cs, &ce, &cus);
                if (cpOk) {
                    gWorkCpValid = gWorkCpValid + 1u;
                    gWorkClsCpN[cls] = gWorkClsCpN[cls] + 1u;
                    gWorkClsCpUs[cls] = gWorkClsCpUs[cls] + cus;
                    gWorkGestCpN[gi] = gWorkGestCpN[gi] + 1u;
                    gWorkGestCpUs[gi] = gWorkGestCpUs[gi] + cus;
                    if (cand) {
                        gWorkClsCandCpN[cls] = gWorkClsCandCpN[cls] + 1u;
                        gWorkClsCandCpUs[cls] = gWorkClsCandCpUs[cls] + cus;
                        gWorkGestCandCpN[gi] = gWorkGestCandCpN[gi] + 1u;
                        gWorkGestCandCpUs[gi] = gWorkGestCandCpUs[gi] + cus;
                    }
                } else {
                    gWorkCpInvalid = gWorkCpInvalid + 1u;
                }
                a.workCpOk = cpOk ? 1u : 0u;
                a.workCpUs = cpOk ? cus : 0ull;
                if (gWork == 2) work2AttributeFrame(a.workPattern, cpOk, cus);
                if (a.copyFence) {
                    if (a.copyPendingSw) gWorkCopySwPend = gWorkCopySwPend + 1u;
                    if (a.copyHwIncomplete) gWorkCopyHwInc = gWorkCopyHwInc + 1u;
                    if (a.copyEpoch != a.recovery0) {
                        a.workCopyCat = 4u;
                        gWorkCopyInv[0] = gWorkCopyInv[0] + 1u;
                    } else if (!(a.exactFence && a.exactRing == 0u && a.exactWant != 0u &&
                                 a.recovery0 == native_adreno_recovery[0])) {
                        a.workCopyCat = 4u;
                        gWorkCopyInv[1] = gWorkCopyInv[1] + 1u;
                    } else if (a.copyFence > 0xFFFFFFFFull) {
                        a.workCopyCat = 4u;
                        gWorkCopyInv[2] = gWorkCopyInv[2] + 1u;
                    } else {
                        const uint32_t cf = uint32_t(a.copyFence);
                        if (cf == a.exactWant) {
                            a.workCopyCat = 3u;
                        } else if (gta4l_fence_before(a.exactWant, cf)) {
                            a.workCopyCat = 2u;   // producer fence precedes the previous copy-back fence
                        } else if (!cpOk) {
                            a.workCopyCat = 4u;
                            gWorkCopyInv[3] = gWorkCopyInv[3] + 1u;
                        } else {
                            uint64_t bs = 0, be = 0, bus = 0;
                            if (!workTimelineUs(cf, a.copyEpoch, &bs, &be, &bus)) {
                                a.workCopyCat = 4u;
                                gWorkCopyInv[4] = gWorkCopyInv[4] + 1u;
                            } else if (be > cs) {
                                a.workCopyCat = 4u;
                                gWorkCopyInv[5] = gWorkCopyInv[5] + 1u;
                            } else {
                                a.workCopyCat = 1u;
                                const uint64_t gapUs = ((cs - be) * 10u) / 192u;
                                const int bucket = gta4l_work_gap_bucket(gapUs);
                                const uint32_t seqKind = (a.exactWant - cf) == 1u ? 1u : 2u;
                                gWorkCopySeq[seqKind] = gWorkCopySeq[seqKind] + 1u;
                                gWorkCopyGap[bucket] = gWorkCopyGap[bucket] + 1u;
                                a.workSeqKind = seqKind;
                                a.workCopyGapBucket = uint8_t(bucket);
                                const uint64_t settledFence =
                                    __atomic_load_n(&gBackSettledFence, __ATOMIC_ACQUIRE);
                                const uint64_t settledUs = __atomic_load_n(&gBackSettledUs, __ATOMIC_ACQUIRE);
                                if (haveNote && wr.submit_time_us &&
                                    settledFence == uint64_t(cf) &&
                                    settledUs > wr.submit_time_us &&
                                    a.recovery0 == native_adreno_recovery[0]) {
                                    a.workCopyBlocked = true;
                                    gWorkCopySubFrames = gWorkCopySubFrames + 1u;
                                    if (seqKind == 1u) gWorkCopySubAdjFrames = gWorkCopySubAdjFrames + 1u;
                                }
                            }
                        }
                    }
                } else {
                    a.workCopyCat = 0u;
                }
                if (a.workCopyCat < 5u)
                    gWorkCopyOrder[a.workCopyCat] = gWorkCopyOrder[a.workCopyCat] + 1u;
            }
            uint32_t work2IntUs = 0u, work2Missed = 0u;
            if (gActiveLatchUsPrev && a.latchUs > gActiveLatchUsPrev) {
                const uint64_t dtUs = a.latchUs - gActiveLatchUsPrev;
                if (phase == 1) {
                    work2IntUs = dtUs > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(dtUs);
                    if (gActiveLatchN < 1024) {
                        gActiveLatchGapsUs[gActiveLatchN] = uint32_t(dtUs);
                        gActiveLatchN = gActiveLatchN + 1;
                    }
                    uint64_t dticks = (a.latchVsync && gActiveLatchVsyncPrev && a.latchVsync > gActiveLatchVsyncPrev)
                        ? (a.latchVsync - gActiveLatchVsyncPrev)
                        : ((dtUs + 8333) / 16667);
                    if (dticks < 1) dticks = 1;
                    const unsigned hb = dticks >= 6 ? 5u : unsigned(dticks - 1);
                    gLatchRefreshHist[hb] = gLatchRefreshHist[hb] + 1;
                    {
                        const uint32_t clsI = a.workValid && a.workClass < GTA4L_WORK_CLASS_COUNT
                            ? a.workClass : 0u;
                        const uint32_t giI = gGestureIdx <= 4u ? gGestureIdx : 0u;
                        gWorkClsInt[clsI] = gWorkClsInt[clsI] + 1u;
                        gWorkGestInt[giI] = gWorkGestInt[giI] + 1u;
                        if (a.workCandidate) {
                            gWorkClsCandInt[clsI] = gWorkClsCandInt[clsI] + 1u;
                            gWorkGestCandInt[giI] = gWorkGestCandInt[giI] + 1u;
                        }
                        if (dticks > 1) {
                            gWorkClsMulti[clsI] = gWorkClsMulti[clsI] + 1u;
                            gWorkGestMulti[giI] = gWorkGestMulti[giI] + 1u;
                            if (a.workCandidate) {
                                gWorkClsCandMulti[clsI] = gWorkClsCandMulti[clsI] + 1u;
                                gWorkGestCandMulti[giI] = gWorkGestCandMulti[giI] + 1u;
                            }
                        }
                    }
                    if (dticks > 1) {
                        const uint32_t missed = uint32_t(dticks - 1);
                        work2Missed = missed;
                        gActiveLatchMisses = gActiveLatchMisses + missed;
                        noteMisses(a, gActiveLatchVsyncPrev, gActiveLatchUsPrev, missed);
                    }
                }
            }
            if (phase == 1 && gWork == 2) work2AddLatch(a, work2IntUs, work2Missed);
            gActiveLatchUsPrev = a.latchUs;
            gActiveLatchVsyncPrev = a.latchVsync;
            if (phase == 1 && a.inputUs && a.latchUs >= a.inputUs) {
                const uint64_t inLat = a.latchUs - a.inputUs;
                if (inLat < 2000000 && gActiveInLatN < 1024) {
                    gActiveInLat[gActiveInLatN] = uint32_t(inLat);
                    gActiveInLatN = gActiveInLatN + 1;
                }
            }
            const uint64_t firstDown = gGestureFirstDownUs;
            const uint32_t gi = gGestureIdx, fi = gGestureFrames;
            if (firstDown && a.latchUs >= firstDown && gi >= 1 && gi <= 4 && fi < 3) {
                const int64_t r = a.reqUs ? int64_t(a.reqUs) - int64_t(firstDown) : 0;
                gFrameR[gi - 1][fi] = a.reqUs ? int32_t(r < -2000000 ? -2000000 : r > 2000000 ? 2000000 : r) : 0x7fffffff;
                gFrameL[gi - 1][fi] = int32_t(a.latchUs - firstDown < 2000000 ? a.latchUs - firstDown : 2000000);
                gFrameA[gi - 1][fi] = a.reqArea;
                gGestureFrames = fi + 1;
            }
            if (firstDown && !gGestureGotFirstResp && a.latchUs >= firstDown && a.swapUs < firstDown)
                gGestureQueued = gGestureQueued + 1;
            if (firstDown && !gGestureGotFirstResp && a.swapUs >= firstDown && a.latchUs >= firstDown) {
                gGestureGotFirstResp = 1;
                const uint64_t firstUs = a.latchUs - firstDown;
                if (firstUs < 2000000) {
                    gActiveFirstRespSumUs = gActiveFirstRespSumUs + firstUs;
                    const uint32_t n = gActiveFirstRespN;
                    if (n < 4) {
                        gActiveFirstRespUs[n] = uint32_t(firstUs);
                        gActiveFirstPreUs[n] = gGesturePreUs;
                        gActiveFirstSwUs[n] = uint32_t(a.swapUs - firstDown);
                        gActiveFirstQ[n] = gGestureQueued;
                    }
                    gActiveFirstRespN = n + 1;
                }
            }
        } else {
            gActiveLatchUsPrev = 0;
            gActiveLatchVsyncPrev = 0;
        }
        if (gAsyncFlips == 1)
            GN_LOG("present flip async first frame slot=%d stride=%u back=%d latency=%lluus", a.slot, a.stride,
                   a.dst != nullptr, (unsigned long long)latency);
        // Unconditionally retire any pending copy-back even when a.dst == nullptr. A flip copy-back alone is waited for with
        // the lock dropped (presentRetireUnlocked); with gta4l-fb-flip-back-wait=0 or 2 it is normally done by now.
        uint32_t retireStage = 0;
        if (p.pendingFence || p.pendingFenceB) {
            if (p.pendingFlipBack && !p.pendingFenceB) {
                const uint64_t t0 = naNow(nullptr);
                retireStage = presentRetireUnlocked();
                lockUs += naNow(nullptr) - t0;   // it dropped the lock for the wait: not hold time
            } else {
                retireStage = presentRetire();
            }
            if (retireStage) presentRefuse(retireStage, kIOReturnAborted);
        }
        // Optional display verification hook strictly after previous copy-back retired and before this copy-back or done().
        // The mappings are made under the lock; the hook reads them without it. Meanwhile gAsync stays kAsyncLatched, so every
        // other user of the slots drains the flip first (flipAsyncDrain) and none can evict a mapping or submit.
        if (!retireStage && a.verify) {
            __asm__ volatile("dsb sy" ::: "memory");
            const void *srcPx = presentWcMap(a.src, a.needBytes);
            const void *dstPx = a.dst ? presentWcMap(a.dst, a.backNeedBytes) : nullptr;
            const uint64_t v0 = naNow(nullptr);
            heldUs += v0 - lockUs;
            IOLockUnlock(p.lock);
            a.verify(a.verifyCtx, srcPx, dstPx);
            IOLockLock(p.lock);
            lockUs = naNow(nullptr);
            postNote(kPostVf, lockUs - v0);
        }
        if (a.dst) {
            if (retireStage || !flipBackSubmit(a.src, a.dst, &a.back)) {
                doneOk = 2;   // flipped on screen, but copy-back did not run: display must invalidate damage history
            } else {
                const uint64_t submitted = naNow(nullptr);
                postNote(kPostLs, submitted - a.latchUs);
                a.submitUs = submitted;
                // gta4l-fb-flip-back-wait=2: retire the swap without waiting when the copy is ordered before every
                // conflicting access (flipBackEarly); otherwise, or with 1, wait for it here, without the lock.
                uint32_t why = 1;
                if (gFbFlipBackWait == 2) {
                    why = flipBackEarly(a.dst, p.pendingFence);
                    if (why) {
                        gBackLate = gBackLate + 1;
                        gBackLateWhy = why;
                    } else {
                        gBackEarly = gBackEarly + 1;
                    }
                }
                if (gFbFlipBackWait && why) {
                    const uint64_t t0 = naNow(nullptr);
                    const uint32_t waitStage = presentRetireUnlocked();
                    lockUs += naNow(nullptr) - t0;
                    if (waitStage) {
                        presentRefuse(waitStage, kIOReturnAborted);
                        doneOk = 2;
                    }
                }
            }
        }
        // A recovery in another job after a copy-back had retired (presentRetireOne, here or in an earlier retire): that
        // job's surfaces may be partly drawn, so this frame reports ok 2 and the display copies whole frames until its damage
        // history is rebuilt.
        if (gBackForeign) {
            gBackForeign = false;
            if (doneOk == 1) doneOk = 2;
        }
    } else {
        gAsyncFails = gAsyncFails + 1;
        flipOff(5);
    }
    void (*done)(void *, int) = a.done;
    void *ctx = a.ctx;
    const bool shown = ok;
    const uint64_t latchUs = a.latchUs, submitUs = a.submitUs;
    const IOInterruptState is = IOSimpleLockLockDisableInterrupt(gDpu.lock);
    a.state = kAsyncIdle;
    a.done = nullptr;
    a.verify = nullptr;
    a.verifyCtx = nullptr;
    a.src = a.dst = nullptr;
    a.submitUs = 0;
    IOSimpleLockUnlockEnableInterrupt(gDpu.lock, is);
    IOLockWakeup(p.lock, &gAsync, false);
    heldUs += naNow(nullptr) - lockUs;
    IOLockUnlock(p.lock);
    postNote(kPostLk, heldUs);
    if (done) done(ctx, doneOk);
    if (shown) {
        const uint64_t retired = naNow(nullptr);
        if (submitUs) postNote(kPostSr, retired - submitUs);
        postNote(kPostLr, retired - latchUs);
        gPostRetireUs = retired;
    }
}
// The flip's timeouts, its arming and latch detection without the interrupts, and its finish. Sleeps while idle; polls every
// 20 ms while a flip is in flight.
void flipAsyncWorker(void *, wait_result_t)
{
    FlipAsync &a = gAsync;
    for (;;) {
        const IOInterruptState is = IOSimpleLockLockDisableInterrupt(gDpu.lock);
        const uint64_t now = naNow(nullptr);
        if (a.state == kAsyncGpu) {
            if (flipAsyncFencesDone()) {
                flipAsyncArm(now, &gAsyncByWorker);
            } else if (now - a.swapUs > 100000) {
                gAsyncGpuTimeouts = gAsyncGpuTimeouts + 1;
                flipAsyncArm(now, &gAsyncByWorker);
            }
        } else if (a.state == kAsyncArmed) {
            // The vsync interrupt marks the latch; a refresh later, or once the interrupt stopped, the worker does.
            if (!(flipRd(gFlip.ctl, 0x18) & gFlip.flushBits) && (now - a.armUs > 20000 || !dpuVsyncLive())) {
                a.latchUs = now;
                a.latchVsync = dpuVsyncLive() ? gVsyncIrqs : 0;
                a.state = kAsyncLatched;
            } else if (now - a.armUs > 50000) {
                gAsyncLatchTimeouts = gAsyncLatchTimeouts + 1;
                a.state = kAsyncFailed;
            }
        }
        const bool finish = a.state == kAsyncLatched || a.state == kAsyncFailed;
        if (!finish) {
            if (a.state == kAsyncIdle) assert_wait(event_t(&a.state), THREAD_UNINT);
            else assert_wait_timeout(event_t(&a.state), THREAD_UNINT, 20, NSEC_PER_MSEC);
        }
        IOSimpleLockUnlockEnableInterrupt(gDpu.lock, is);
        if (finish) flipAsyncFinish();
        else thread_block(THREAD_CONTINUE_NULL);
    }
}
// gta4l_gpu_flip_async under gPresent.lock: 1 with the flip in flight, 0 when the swap takes the synchronous paths.
int flipAsyncLocked(IOMemoryDescriptor *source, uint64_t stride, IOMemoryDescriptor *back, uint32_t width, uint32_t height,
                    uint32_t backStride, uint32_t targetWidth, uint32_t targetHeight, uint64_t scanoutPhys,
                    uint64_t scanoutBytes, void (*done)(void *, int), void *ctx, gta4l_gpu_flip_verify_fn verify,
                    void *verifyCtx)
{
    Present &p = gPresent;
    FlipAsync &a = gAsync;
    if (p.dead || !p.ib || !gFbFlip || !flipAsyncDrain() || !presentServerLive()) return 0;
    if (!width || !height || !stride || stride > 0xffffu) return 0;
    const bool hasBack = back && back != source && !gNoBack;
    if (hasBack && (!backStride || backStride > 0xffffu || (backStride & 63u) || (stride & 63u))) return 0;
    // Detect if a previous copy-back into `source` is still running on the GPU when `source` is re-submitted.
    for (const auto &s : p.surf) {
        if (s.desc == source && s.writeFence) {
            uint32_t rf[4] = {};
            if (!native_adreno_both_rings_fences(&rf[0], &rf[1], &rf[2], &rf[3]) ||
                int32_t(rf[1] - uint32_t(s.writeFence)) < 0)
                gBackStillRunningOnReuse = gBackStillRunningOnReuse + 1;
            break;
        }
    }
    // gta4l-nm-work=1 (gpu188): previous copy-back state at swap (recorded before presentRetire below clears it).
    bool prevCopyPendingSw = false, prevCopyHwIncomplete = false;
    uint64_t prevCopyFence = 0;
    uint32_t prevCopyEpoch = 0;
    if (p.pendingFence && p.pendingFlipBack) {
        prevCopyPendingSw = true;
        prevCopyFence = p.pendingFence;
        prevCopyEpoch = p.pendingRecoveries;
        uint32_t pcF[4] = {};
        if (!native_adreno_both_rings_fences(&pcF[0], &pcF[1], &pcF[2], &pcF[3]))
            prevCopyHwIncomplete = true;
        else
            prevCopyHwIncomplete = int32_t(pcF[1] - uint32_t(prevCopyFence)) < 0;
    }
    // Retire any in-flight copy-back before touching slots so eviction never races p.pendingFence. gta4l-fb-flip-back-wait=2
    // leaves a flip copy-back alone pending when both surfaces already hold slots (no import, no eviction): this flip is then
    // ordered behind it by its fences below (flipBackEarly), and flipAsyncFinish retires it before the next verify.
    const uint64_t need = stride * (height - 1) + uint64_t(width) * 4;
    const uint64_t needBack = hasBack ? uint64_t(backStride) * (height - 1) + uint64_t(width) * 4 : 0;
    IOMemoryDescriptor *const backUsed = gNoBack ? nullptr : back;
    const uint64_t overlapFence = gFbFlipBackWait == 2 && p.pendingFence && p.pendingFlipBack && !p.pendingFenceB &&
                                          presentResident(source, need) &&
                                          (!backUsed || backUsed == source || presentResident(backUsed, needBack))
                                      ? p.pendingFence : 0;
    if ((p.pendingFence || p.pendingFenceB) && !overlapFence) {
        if (const uint32_t stage = presentRetire()) {
            presentRefuse(stage, kIOReturnAborted);
            return 0;
        }
    }
    IOReturn status = kIOReturnSuccess;
    PresentSurface *src = presentSurface(source, need, &status);
    if (!src) return 0;
    if (gNoBack) back = nullptr;
    PresentSurface *dst = back && back != source ? presentSurface(back, needBack, &status) : nullptr;
    if ((back && back != source && !dst) || dst == src) return 0;
    if (!gPipeRead && scanInit()) pipeRead(scanoutPhys, scanoutBytes);
    if (!flipInit(scanoutPhys, scanoutBytes, width, height, targetWidth, targetHeight)) return 0;
    // A surface the flip cannot map goes to the synchronous path, which refuses it the same way and turns the flip off.
    const int slot = flipSlot(source, need, uint32_t(stride), width, height);
    if (slot < 0) return 0;
    if (!a.worker) {
        thread_t worker = THREAD_NULL;
        if (kernel_thread_start(flipAsyncWorker, nullptr, &worker) != KERN_SUCCESS) return 0;
        thread_deallocate(worker);
        a.worker = true;
        GN_LOG("present flip async worker started");
    }
    bool exactFence = false;
    uint32_t exactRing = 0, exactWant = 0, exactGen = 0;
    if (gFbFlipExactFence == 1 && &native_adreno_surface_fence) {
        IOByteCount segLen = 0;
        const addr64_t phys0 = source->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        const uint64_t totalLen = source->getLength();
        uint32_t ring = 0, fence = 0, gen = 0, hwDone = 0;
        if (phys0 && totalLen &&
            native_adreno_surface_fence(uint64_t(phys0), totalLen, &ring, &fence, &gen, &hwDone)) {
            exactFence = true;
            exactRing = ring;
            exactWant = fence;
            exactGen = gen;
            gAsyncExactHits = gAsyncExactHits + 1;
        } else {
            gAsyncExactMisses = gAsyncExactMisses + 1;
        }
    }
    // gta4l-fb-flip-back-wait=2 with the copy-back still pending: when it writes this very surface (the compositor reuses the
    // copy-back target), the flip must not be armed before the copy has run. A producer fence on ring 0 newer than the copy
    // follows it in the ring; otherwise the flip waits for everything issued so far, the copy included (want0/want1 below).
    if (overlapFence) {
        gBackOrdered = gBackOrdered + 1;
        if (exactFence && src->writeFence == overlapFence &&
            (exactRing != 0 || int32_t(exactWant - uint32_t(overlapFence)) <= 0))
            exactFence = false;
    }
    uint32_t f[4] = {};
    const bool fenced = native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
    if (!fenced) return 0;   // fail closed: take the synchronous path if ring fence state is unavailable
    if (!flipZoomApply()) return 0;
    const uint32_t wide = gFbWide && !(width & ((1u << gFbWide) - 1u)) ? gFbWide : 0u;
    a.slot = slot;
    a.addr = uint32_t(kFlipWindow + uint64_t(slot) * kFlipWindowBytes);
    a.stride = uint32_t(stride);
    a.want0 = f[0];
    a.want1 = f[2];
    a.exactFence = exactFence;
    a.exactRing = exactRing;
    a.exactWant = exactWant;
    a.exactGen = exactGen;
    a.recovery0 = native_adreno_recovery[0];
    a.copyFence = prevCopyFence;
    a.copyEpoch = prevCopyEpoch;
    a.copyPendingSw = prevCopyPendingSw;
    a.copyHwIncomplete = prevCopyHwIncomplete;
    a.workValid = 0u;
    a.workClass = 0u;
    a.workSeqKind = 0u;
    a.workCopyGapBucket = 3u;
    a.workCopyBlocked = false;
    a.src = src;
    a.dst = dst;
    a.back = presentCut({presentIova(src), dst ? presentIova(dst) : 0, uint32_t(stride),
                         dst ? backStride : uint32_t(stride), width, height, wide}, 0);
    a.done = done;
    a.ctx = ctx;
    a.verify = verify;
    a.verifyCtx = verifyCtx;
    a.needBytes = need;
    a.backNeedBytes = dst ? needBack : 0;
    a.inputUs = gTouchLastEventUs;
    a.inputSeq = gTouchEventSeq;
    a.latchVsync = 0;
    {
        uint64_t ns = 0;
        const uint64_t at = gPresentReqAbs;
        if (at) absolutetime_to_nanoseconds(at, &ns);
        a.reqUs = ns / 1000;
        a.reqArea = gPresentReqArea;
        gPresentReqAbs = 0;
        gPresentReqArea = -1;
    }
    a.swapUs = naNow(nullptr);
    const IOInterruptState is = IOSimpleLockLockDisableInterrupt(gDpu.lock);
    a.state = kAsyncGpu;
    if (flipAsyncFencesDone()) flipAsyncArm(a.swapUs, &gAsyncNow);
    thread_wakeup(event_t(&a.state));
    IOSimpleLockUnlockEnableInterrupt(gDpu.lock, is);
    return 1;
}

int presentLocked(IOMemoryDescriptor *source, uint64_t stride, IOMemoryDescriptor *back, uint32_t width, uint32_t height,
                  uint32_t backStride, uint32_t targetWidth, uint32_t targetHeight, uint64_t scanoutPhys,
                  uint64_t scanoutBytes, uint32_t scanoutPitch)
{
    Present &p = gPresent;
    if (p.dead) return presentRefuse(kStageOff, kIOReturnNotReady);
    // The A2D engine copies 1:1 only; scaled canvases use the DPU VIG0 flip path or the scaled CPU fallback.
    if (width != targetWidth || height != targetHeight) return presentRefuse(kStageGeometry, kIOReturnUnsupported);
    presentFlushScan();
    if (const uint32_t stage = presentRetire()) return presentRefuse(stage, kIOReturnAborted);
    if (!presentServerLive()) return presentRefuse(kStageNoServer, kIOReturnNotReady);
    // The scanout never changes: imported once (whole 4 KiB pages: the framebuffer's last page is shared with what follows it,
    // which the copy rectangle never reaches).
    if (!p.scanoutHandle || p.scanoutPhys != scanoutPhys || p.scanoutBytes != scanoutBytes) {
        if (p.scanoutHandle && !presentFree(p.scanoutHandle)) return presentRefuse(kStageScanout, kIOReturnBusy);
        OSSafeReleaseNULL(p.scanoutDesc);
        p.scanoutHandle = 0;
        const uint64_t bytes = (scanoutBytes + 4095) & ~uint64_t(4095);
        if (!scanoutPhys || (scanoutPhys & 4095) || !bytes || bytes > kPresentSurfaceIova - kPresentScanoutIova)
            return presentRefuse(kStageScanout, kIOReturnBadArgument);
        p.scanoutDesc = IOMemoryDescriptor::withPhysicalAddress(IOPhysicalAddress(scanoutPhys), IOByteCount(bytes),
                                                                kIODirectionInOut);
        if (!p.scanoutDesc) return presentRefuse(kStageScanout, kIOReturnNoMemory);
        const IOReturn status = presentImport(p.scanoutDesc, bytes, kPresentScanoutIova, &p.scanoutHandle);
        if (status) return presentRefuse(kStageScanout, status);
        p.scanoutPhys = scanoutPhys;
        p.scanoutBytes = scanoutBytes;
        GN_LOG("present scanout %llx+%llx at %llx", (unsigned long long)scanoutPhys, (unsigned long long)bytes,
               (unsigned long long)kPresentScanoutIova);
    }
    if (!width || !height || !stride || stride > UINT32_MAX || stride > UINT64_MAX / height ||
        uint64_t(scanoutPitch) * (height - 1) + uint64_t(width) * 4 > scanoutBytes)
        return presentRefuse(kStageGeometry, kIOReturnBadArgument);
    const uint64_t need = stride * (height - 1) + uint64_t(width) * 4;
    const bool hasBack = back && back != source && !gNoBack;
    if (hasBack && (!backStride || (backStride & 63u) || uint64_t(width) * 4 > backStride))
        return presentRefuse(kStageGeometry, kIOReturnBadArgument);
    const uint64_t needBack = hasBack ? uint64_t(backStride) * (height - 1) + uint64_t(width) * 4 : 0;
    IOReturn status = kIOReturnSuccess;
    PresentSurface *src = presentSurface(source, need, &status);
    if (!src) return presentRefuse(kStageSource, status);
    // gta4l-fb-noback-ab=1 (gpu97, diagnostic): touch mode 5's odd loops present without the copy-back (gNoBack), to measure
    // what 5.4 ms less GPU work a frame does to the pacing. The compositor may show stale regions in those loops.
    if (gNoBack) back = nullptr;
    PresentSurface *dst = back && back != source ? presentSurface(back, needBack, &status) : nullptr;
    if (back && back != source && !dst) return presentRefuse(kStageBack, status);
    if (dst == src) return presentRefuse(kStageBack, kIOReturnInternalError);   // the import evicted the source
    const uint32_t wide = gFbWide && !(width & ((1u << gFbWide) - 1u)) ? gFbWide : 0u;
    // gta4l-fb-damage: the copy-back cut to the display's rectangle (presentCut); the scanout copy only in the plain job below.
    const gta4l_present_copy copies[2] = {
        {presentIova(src), kPresentScanoutIova, uint32_t(stride), scanoutPitch, width, height, wide},
        presentCut({presentIova(src), dst ? presentIova(dst) : 0, uint32_t(stride),
                    dst ? backStride : uint32_t(stride), width, height, wide}, 0)};
    // gta4l-fb-flip: the pipe scans the surface (flipInit above); only the copy-back runs, once the flip has applied.
    if (gFbFlip && gFbGpuAsync && p.ib) {
        if (!gPipeRead && scanInit()) pipeRead(scanoutPhys, scanoutBytes);
        if (flipInit(scanoutPhys, scanoutBytes, width, height, targetWidth, targetHeight) && stride <= 0xffffu) {
            const int slot = flipSlot(source, need, uint32_t(stride), width, height);
            if (slot < 0) {
                flipOff(1);
            } else if (!flipLatch(uint32_t(kFlipWindow + uint64_t(slot) * kFlipWindowBytes), uint32_t(stride))) {
                flipOff(2);
            } else if (flipFault()) {
                flipOff(3);
            } else {
                gFlip.shown = slot;
                gFlipFrames = gFlipFrames + 1;
                if (gFlipFrames == 1)
                    GN_LOG("present flip first frame slot=%d stride=%llu back=%d", slot, (unsigned long long)stride, dst != nullptr);
                gPresentFrames = gPresentFrames + 1;
                if (dst) (void)flipBackSubmit(src, dst, &copies[1]);
                return 1;
            }
        }
    }
    // gta4l-fb-vsync and gta4l-fb-scan-trace: the scan timing and, once, the pipe that scans the GOP framebuffer; the job is
    // stamped (with the always-on counter), and under gta4l-fb-vsync banded in the pipe's fetch order.
    const bool scanned = (gFbVsync || gFbScanTrace) && scanInit();
    if (scanned && !gPipeRead) {
        pipeRead(scanoutPhys, scanoutBytes);
        if (gFbVsync)
            GN_LOG("present vsync bands=%u flip=%d (pipe %d, gta4l-fb-vsync-flip %u) lead=%u margin=%u", gFbVsyncBands,
                   scanFlip(), gPipe.flipUd, gFbVsyncFlip, kScanLeadLines, kScanMarginLines);
    }
    const bool stamped = scanned && gTimer, timed = scanned && gFbVsync;
    const uint32_t strips = timed ? gFbVsyncBands : 1u;
    const bool bottomUp = timed && scanFlip();
    if (timed && gFbGpuAsync && gFbPresentThread && p.ib) {
        // gta4l-fb-present-thread: the copy-back now (first half of the IB BO), the scanout copy queued (second half).
        const uint32_t recoveries = native_adreno_recovery[0];
        if (dst) {
            const gta4l_present_opts backOpts{kPresentTsIova, 0, 1u, 0};
            const uint32_t n = gta4l_present_job(gPresentWords, GTA4L_PRESENT_IB_MAX_WORDS, &copies[1], 1u, &backOpts);
            if (!n) return presentRefuse(kStageIb, kIOReturnBadArgument);
            for (uint32_t i = 0; i < n; ++i) p.ib[i] = gPresentWords[i];
            __asm__ volatile("dsb sy" ::: "memory");
            NativeAdrenoAbiSubmit &submit = gPresentSubmit;
            memset(&submit, 0, sizeof submit);
            submit.buffer_count = 1;
            submit.reserved = NativeAdrenoSubmitScopedImports | 2u;
            submit.buffers[0] = {p.ibHandle, kPresentIbIova, uint64_t(n) * 4};
            submit.buffers[1] = {src->handle, 0, gFbGpu == 2 ? NativeAdrenoScopedImportRead : NativeAdrenoScopedImportScanoutWrite};
            submit.buffers[2] = {dst->handle, 0, gFbGpu == 2 ? NativeAdrenoScopedImportReadWrite : NativeAdrenoScopedImportScanoutWrite};
            NativeAdrenoAbiSubmitReply reply{};
            const uint64_t submitStart = naNow(nullptr);
            status = ucCall(p.uc, NativeAdrenoMethodSubmit, &submit, &reply);
            for (unsigned retry = 0; status == kIOReturnBusy && retry < 5; ++retry) {
                gPresentBusy = gPresentBusy + 1;
                IOSleep(1);
                status = ucCall(p.uc, NativeAdrenoMethodSubmit, &submit, &reply);
            }
            const uint64_t took = naNow(nullptr) - submitStart;
            gPresentSubmitUs = gPresentSubmitUs + took;
            gPresentSubmits = gPresentSubmits + 1;
            if (took > gPresentSubmitMaxUs) gPresentSubmitMaxUs = uint32_t(took);
            if (status) return presentRefuse(kStageSubmit, status);
            p.pendingFence = reply.fence;
            p.pendingRecoveries = recoveries;
            p.pendingBackStamped = false;
            p.pendingFlipCs = false;
        }
        const gta4l_present_opts scanOpts{kPresentTsIova, stamped ? kPresentStampIova : 0, strips, bottomUp};
        const uint32_t n = gta4l_present_job(gPresentWords, GTA4L_PRESENT_IB_MAX_WORDS, &copies[0], 1u, &scanOpts);
        if (!n || n > kPresentIbBWords) return presentRefuse(kStageIb, kIOReturnBadArgument);
        for (uint32_t i = 0; i < n; ++i) p.ib[kPresentIbBWords + i] = gPresentWords[i];
        __asm__ volatile("dsb sy" ::: "memory");
        NativeAdrenoAbiSubmit &scan = gPresentSubmitB;
        memset(&scan, 0, sizeof scan);
        scan.buffer_count = 1;
        scan.reserved = NativeAdrenoSubmitScopedImports | 2u;
        scan.buffers[0] = {p.ibHandle, kPresentIbIova + kPresentIbBWords * 4u, uint64_t(n) * 4};
        scan.buffers[1] = {src->handle, 0, gFbGpu == 2 ? NativeAdrenoScopedImportRead : NativeAdrenoScopedImportScanoutWrite};
        scan.buffers[2] = {p.scanoutHandle, 0, NativeAdrenoScopedImportScanoutWrite};
        const uint32_t active = gScan.end - gScan.start + 1;
        p.scanModel = gta4l_present_scan{height < active ? height : active, gScan.total, gScan.lineNs, kScanLeadLines,
                                         scanFlip(), strips, bottomUp};
        p.scanStamped = stamped;
        p.scanRows = height;
        p.scanStrips = strips;
        p.scanBottomUp = bottomUp;
        p.scanQueued = true;
        IOLockWakeup(p.lock, &p.scanQueued, true);
        gPresentFrames = gPresentFrames + 1;
        if (dst) gPresentBacks = gPresentBacks + 1;
        if (gPresentFrames == 1)
            GN_LOG("present first frame %ux%u stride=%llu pitch=%u back=%d (copy-back now, scanout copy queued)", width, height,
                   (unsigned long long)stride, scanoutPitch, dst != nullptr);
        return 1;
    }
    const gta4l_present_opts opts{kPresentTsIova, stamped ? kPresentStampIova : 0, strips, bottomUp};
    uint32_t *words = gPresentWords;
    // gta4l-fb-damage=2: without scan timing the scanout copy is cut too (the GOP framebuffer holds the previous frame).
    const gta4l_present_copy plain[2] = {scanned ? copies[0] : presentCut(copies[0], 1), copies[1]};
    const uint32_t count = gta4l_present_job(words, GTA4L_PRESENT_IB_MAX_WORDS, plain, dst ? 2u : 1u, &opts);
    if (!count) return presentRefuse(kStageIb, kIOReturnBadArgument);
    for (uint32_t i = 0; i < count; ++i) p.ib[i] = words[i];
    __asm__ volatile("dsb sy" ::: "memory");
    // Scoped imports: the job holds a VM reference on each mapping, and only the modes' maintenance runs (none at all for mode 2).
    NativeAdrenoAbiSubmit &submit = gPresentSubmit;
    memset(&submit, 0, sizeof submit);
    const uint32_t imports = dst ? 3u : 2u;
    submit.buffer_count = 1;
    submit.reserved = NativeAdrenoSubmitScopedImports | imports;
    submit.buffers[0] = {p.ibHandle, kPresentIbIova, uint64_t(count) * 4};
    submit.buffers[1] = {src->handle, 0, gFbGpu == 2 ? NativeAdrenoScopedImportRead : NativeAdrenoScopedImportScanoutWrite};
    submit.buffers[2] = {p.scanoutHandle, 0, NativeAdrenoScopedImportScanoutWrite};
    if (dst)
        submit.buffers[3] = {dst->handle, 0, gFbGpu == 2 ? NativeAdrenoScopedImportReadWrite : NativeAdrenoScopedImportScanoutWrite};
    const uint32_t recoveries = native_adreno_recovery[0];
    if (timed) {
        const uint32_t active = gScan.end - gScan.start + 1;
        const gta4l_present_scan model{height < active ? height : active, gScan.total, gScan.lineNs, kScanLeadLines,
                                       scanFlip(), strips, bottomUp};
        scanWait(model);
    }
    if (stamped) scanArm(height, strips, bottomUp);
    NativeAdrenoAbiSubmitReply reply{};
    const uint64_t submitStart = naNow(nullptr);
    status = ucCall(p.uc, NativeAdrenoMethodSubmit, &submit, &reply);
    {
        const uint64_t took = naNow(nullptr) - submitStart;
        gPresentSubmitUs = gPresentSubmitUs + took;
        gPresentSubmits = gPresentSubmits + 1;
        if (took > gPresentSubmitMaxUs) gPresentSubmitMaxUs = uint32_t(took);
    }
    for (unsigned retry = 0; status == kIOReturnBusy && retry < 5; ++retry) {
        // Another client's completion maintenance is in flight (NativeAdreno runs it unlocked after the fence and refuses
        // submissions meanwhile; the compositor's own acquire of this surface may be one), or the ring is full: a moment later.
        gPresentBusy = gPresentBusy + 1;
        IOSleep(1);
        status = ucCall(p.uc, NativeAdrenoMethodSubmit, &submit, &reply);
    }
    if (stamped && gScanJob.armed && (status || !scanSample(&gScanJob.post))) gScanJob.armed = false;
    if (status) return presentRefuse(kStageSubmit, status);
    if (gFbGpuAsync) {
        p.pendingFence = reply.fence;
        p.pendingRecoveries = recoveries;
        p.pendingBackStamped = false;
        p.pendingFlipCs = false;
        gPresentFrames = gPresentFrames + 1;
        if (dst) gPresentBacks = gPresentBacks + 1;
        if (gPresentFrames == 1)
            GN_LOG("present first frame %ux%u stride=%llu pitch=%u back=%d fence=%llu async", width, height,
                   (unsigned long long)stride, scanoutPitch, dst != nullptr, (unsigned long long)reply.fence);
        return 1;
    }
    NativeAdrenoAbiWaitFence wait{reply.fence, uint64_t(gFbGpuTimeoutUs) * 1000};
    status = ucCall(p.uc, NativeAdrenoMethodWaitFence, &wait, nullptr);
    if (status == kIOReturnTimeout) {
        gPresentTimeouts = gPresentTimeouts + 1;
        NativeAdrenoAbiWaitFence late{reply.fence, kPresentLateUs * 1000};
        const IOReturn then = ucCall(p.uc, NativeAdrenoMethodWaitFence, &late, nullptr);
        GN_LOG("present timeout fence=%llu after=%uus then=0x%x recoveries=%u->%u", (unsigned long long)reply.fence,
               gFbGpuTimeoutUs, then, recoveries, native_adreno_recovery[0]);
        scanFinish(false);
        if (then == kIOReturnTimeout) {
            p.dead = true;   // it may still write the scanout and the surfaces: never submit again
            return presentRefuse(kStageLate, then);
        }
        return presentRefuse(kStageWait, kIOReturnTimeout);
    }
    scanFinish(!status && native_adreno_recovery[0] == recoveries);
    if (status) return presentRefuse(kStageWait, status);
    if (native_adreno_recovery[0] != recoveries) {
        // The GPU was restarted while the job ran: its result is unknown, and if the job itself hung the GPU, every frame would.
        gPresentRecovered = gPresentRecovered + 1;
        p.dead = true;
        GN_LOG("present: GPU recovery during the job (fence=%llu); GPU presentation off", (unsigned long long)reply.fence);
        return presentRefuse(kStageRecovered, kIOReturnAborted);
    }
    gPresentFrames = gPresentFrames + 1;
    if (dst) gPresentBacks = gPresentBacks + 1;
    if (gPresentFrames == 1)
        GN_LOG("present first frame %ux%u stride=%llu pitch=%u back=%d fence=%llu", width, height, (unsigned long long)stride,
               scanoutPitch, dst != nullptr, (unsigned long long)reply.fence);
    return 1;
}
}   // namespace

// gta4l-fb-damage: the display sets the rectangles of the gta4l_gpu_present or gta4l_gpu_flip_async that follows (back: the
// copy-back, scan: the scanout copy; x, y, w, h pixels, null or w == 0 for the whole frame) under its work loop, every swap.
// The display's validateSwap time (mach_absolute_time) of the swap whose gta4l_gpu_present or gta4l_gpu_flip_async follows,
// and that swap's own damage rectangle (x, y, w, h; null when unknown, w == 0 the whole frame), for `touch frames`.
extern "C" void gta4l_gpu_present_req(uint64_t at, const uint32_t *rect)
{
    gPresentReqAbs = at;
    gPresentReqArea = !rect ? -1 : !rect[2] ? 0 : int32_t((uint64_t(rect[2]) * rect[3] + 999) / 1000);
}
extern "C" void gta4l_gpu_present_rects(const uint32_t *back, const uint32_t *scan)
{
    for (unsigned i = 0; i < 4; ++i) {
        gPresentRect[0][i] = back ? back[i] : 0u;
        gPresentRect[1][i] = scan ? scan[i] : 0u;
    }
}

// The display's kickOnce (build-gta4l-legacy-display-22H390.py), after gta4l_gpu_swap_wait: 1 when the A610 has written the frame
// into the scanout and, for a non-null back, into back; 0 when it did nothing or the result is unknown, and the display copies
// with the CPU. The surfaces are BGRA8, `stride` bytes a row, `width` x `height`; the scanout is a physical range.
// Frame pacing for FPS work: the gap between consecutive presentations in six buckets (up to 17, 25, 34, 50 and 100 ms, and
// longer; the last are idle gaps), and the time the job's submission call itself takes (it waits for the GPU to go idle
// before the page-table switch to the kernel connection). The touch script's mode 5 logs and resets them per loop.
static void presentPace(uint64_t start);
extern "C" int gta4l_gpu_present(IOMemoryDescriptor *source, uint64_t stride, IOMemoryDescriptor *back, uint32_t width,
                                 uint32_t height, uint32_t backStride, uint32_t targetWidth, uint32_t targetHeight,
                                 uint64_t scanoutPhys, uint64_t scanoutBytes, uint32_t scanoutPitch)
{
    if (!gFbGpu || !gPresent.lock || !gPresent.uc || !source) return 0;
    // The job's fence wait sleeps.
    if (ml_at_interrupt_context() || !ml_get_interrupts_enabled() || get_preemption_level()) return presentRefuse(kStageOff, kIOReturnNotPermitted);
    const uint64_t start = naNow(nullptr);
    presentPace(start);
    IOLockLock(gPresent.lock);
    // gta4l-fb-flip-async: a flip still in flight (its swap cancelled by the display) finishes first.
    if (!flipAsyncDrain()) {
        IOLockUnlock(gPresent.lock);
        return presentRefuse(kStageOff, kIOReturnBusy);
    }
    const int done = presentLocked(source, stride, back, width, height, backStride, targetWidth, targetHeight, scanoutPhys,
                                   scanoutBytes, scanoutPitch);
    if (!done && gFlip.ready && gFlip.shown >= 0) flipOff(4);   // the CPU copies this frame into the GOP framebuffer
    IOLockUnlock(gPresent.lock);
    const uint64_t took = naNow(nullptr) - start;
    gPresentTotalUs = gPresentTotalUs + took;
    if (took > gPresentMaxUs) gPresentMaxUs = uint32_t(took);
    return done;
}
static void presentPace(uint64_t start)
{
    if (gFrameLastUs) {
        const uint64_t gap = start - gFrameLastUs;
        const unsigned b = gap <= 17000 ? 0 : gap <= 25000 ? 1 : gap <= 34000 ? 2 : gap <= 50000 ? 3 : gap <= 100000 ? 4 : 5;
        gFrameGapHist[b] = gFrameGapHist[b] + 1;
    }
    gFrameLastUs = start;
    const uint32_t phase = gActivePhase;
    if (phase != 0) {
        gActiveFrames = gActiveFrames + 1;
        if (gActivePrevUs) {
            const uint32_t gap = uint32_t(start - gActivePrevUs);
            if (phase == 1) {
                if (gActiveN < 1024) {
                    gActiveGaps[gActiveN] = gap;
                    gActiveN = gActiveN + 1;
                }
            } else {
                gActiveTailGaps = gActiveTailGaps + 1;
                if (gap > gActiveTailMaxUs) gActiveTailMaxUs = gap;
            }
        }
        gActivePrevUs = start;
    } else {
        gActivePrevUs = 0;
    }
}
// The display's kickOnce with gta4l-fb-flip-async=1 (flipAsync above), before any GPU wait: 1 when the flip is in flight and
// done(ctx, ok) will be called from the flip worker once the surface is on screen and its copy-back submitted (ok 1: retire
// the swap; ok 2: flipped on screen, copy-back failed so reset damage history) or the flip failed (ok 0: the flip is off;
// present the swap again through the copy path); 0 when the swap takes the synchronous paths (gta4l_gpu_swap_wait,
// gta4l_gpu_present). Only while the vsync interrupt delivers. Optional verify runs strictly after the previous copy-back
// retires and before this frame's copy-back or done().
extern "C" int gta4l_gpu_flip_async(IOMemoryDescriptor *source, uint64_t stride, IOMemoryDescriptor *back, uint32_t width,
                                    uint32_t height, uint32_t backStride, uint32_t targetWidth, uint32_t targetHeight,
                                    uint64_t scanoutPhys, uint64_t scanoutBytes, uint32_t scanoutPitch,
                                    void (*done)(void *, int), void *ctx, gta4l_gpu_flip_verify_fn verify = nullptr,
                                    void *verifyCtx = nullptr)
{
    (void)scanoutPitch;
    if (gFbFlipAsync != 1 || !gFbFlip || !gFbGpu || !gFbGpuAsync || !gPresent.lock || !gPresent.uc || !source || !done ||
        !dpuVsyncLive())
        return 0;
    if (ml_at_interrupt_context() || !ml_get_interrupts_enabled() || get_preemption_level()) return 0;
    const uint64_t start = naNow(nullptr);
    if (const uint64_t retired = gPostRetireUs) {   // kPostRn: from the previous swap's retirement to this one
        gPostRetireUs = 0;
        if (start > retired && start - retired <= 100000) postNote(kPostRn, start - retired);
    }
    IOLockLock(gPresent.lock);
    const int queued = flipAsyncLocked(source, stride, back, width, height, backStride, targetWidth, targetHeight, scanoutPhys,
                                       scanoutBytes, done, ctx, verify, verifyCtx);
    IOLockUnlock(gPresent.lock);
    if (!queued) return 0;
    presentPace(start);
    const uint64_t took = naNow(nullptr) - start;
    gPresentTotalUs = gPresentTotalUs + took;
    if (took > gPresentMaxUs) gPresentMaxUs = uint32_t(took);
    return 1;
}
// The display, retiring a flipped swap that a newer swap was already queued behind (shown for one refresh).
extern "C" void gta4l_gpu_flip_async_superseded(void)
{
    gAsyncSuperseded = gAsyncSuperseded + 1;
}
// The display returning the pipe to the GOP framebuffer (blank swap, stop): finish an in-flight flip and restore the original
// VIG0 geometry/scaler and GOP address/stride under gPresent.lock.
extern "C" void gta4l_gpu_flip_to_gop(void)
{
    if (!gPresent.lock) return;
    IOLockLock(gPresent.lock);
    if (gFlip.ready && flipAsyncDrain() && gFlip.ready) flipOff(6);
    IOLockUnlock(gPresent.lock);
}
// The display's runtime canvas change (Display Zoom selector): restore the old zoom state and release the scanning pipe to
// the GOP framebuffer while leaving the flip path enabled for the new canvas scale.
extern "C" void gta4l_gpu_flip_canvas_reset(void)
{
    if (!gPresent.lock) return;
    IOLockLock(gPresent.lock);
    if (gFlip.ready && flipAsyncDrain() && gFlip.ready) {
        flipCanvasResetLocked();
        GN_LOG("present canvas reset frames=%u", gFlipFrames);
    }
    IOLockUnlock(gPresent.lock);
}
// The display's blank swap (panel off/sleep): point the pipe at the GOP framebuffer for the blank frame but keep the
// current VIG0 zoom state and keep the flip path armed, so the first nonblank swap after wake only re-arms the surface
// address/stride instead of rewriting scaler state across the panel power transition.
extern "C" void gta4l_gpu_flip_suspend(void)
{
    if (!gPresent.lock) return;
    IOLockLock(gPresent.lock);
    if (gFlip.ready && flipAsyncDrain() && gFlip.ready) {
        flipSuspendLocked();
        GN_LOG("present flip suspend frames=%u", gFlipFrames);
    }
    IOLockUnlock(gPresent.lock);
}
// The display's verify hook: the time (us) its damage check (which 0) or frame audit (1) took, for `metal flip post` dc=/fa=.
extern "C" void gta4l_gpu_flip_verify_cost(uint32_t which, uint32_t us)
{
    postNote(which ? kPostFa : kPostDc, us);
}
// gta4l-fb-dmg-dbg (the display): desc's entry in Adreno740's producer table (native_adreno_surface_fence): the generation of
// its last userspace GPU write and whether that write is still running. 1 when the table knows it, 0 otherwise.
extern "C" int gta4l_gpu_surface_producer(IOMemoryDescriptor *desc, uint32_t *gen, uint32_t *running)
{
    if (gen) *gen = 0;
    if (running) *running = 0;
    if (!desc || !&native_adreno_surface_fence) return 0;
    IOByteCount segLen = 0;
    const addr64_t phys0 = desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    uint32_t ring = 0, fence = 0, g = 0, hwDone = 0;
    if (!phys0 || !native_adreno_surface_fence(uint64_t(phys0), desc->getLength(), &ring, &fence, &g, &hwDone)) return 0;
    if (gen) *gen = g;
    if (running) *running = int32_t(hwDone - fence) < 0 ? 1u : 0u;
    return 1;
}
// gta4l-dpu-vsync: the display's vsync hook, called from the MDSS interrupt with the vsync's mach absolute and continuous
// times (null to remove it). 1 when gta4l-dpu-vsync=1 asks for the interrupt (it may attach later, at GPU publication).
extern "C" int gta4l_dpu_vsync_register(void (*hook)(void *, uint64_t, uint64_t), void *ctx)
{
    gDpu.hook = nullptr;
    __asm__ volatile("dmb ish" ::: "memory");
    gDpu.hookCtx = ctx;
    __asm__ volatile("dmb ish" ::: "memory");
    gDpu.hook = hook;
    PE_parse_boot_argn("gta4l-dpu-vsync", &gDpuVsync, sizeof gDpuVsync);
    return gDpuVsync == 1;
}
// Synthetic swipes (gta4l-touch-script=1, default 0) so a flicker run needs nobody at the tablet. The swipes go through the
// touch driver's own publication (the seq-guarded contact ring and gta4l_touch_notify, as Gta4lHimaxTouch.c
// gta4l_himax_publish), one finger, a point every 8 ms. Swipes only, never a tap: unlock, the widget page and back,
// search and the home gesture, the transitions and materials the owner saw flicker. Positions are thousandths of the panel. Home
// and unlock gestures start on the bottom edge at x 250: left of the dock (at x 500 a gesture read as a tap opened Files, gpu81)
// and clear of the bottom-left corner, whose swipe is iPadOS's screenshot gesture (at x 150 the loops stopped drawing, gpu82).
extern "C" {
extern volatile uint32_t native_touch_seq, native_touch_count;
extern volatile int native_touch_ids[12], native_touch_xs[12], native_touch_ys[12];
void gta4l_touch_notify(void);
}
static void touchPublish(bool down, int x, int y, bool first = false)
{
    const uint32_t seq = native_touch_seq;
    native_touch_seq = seq | 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    if (down) {
        native_touch_ids[0] = 0;
        native_touch_xs[0] = x * 30479 / 1000;
        native_touch_ys[0] = y * 20319 / 1000;
    }
    native_touch_count = down ? 1u : 0u;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = (seq + 2u) & ~1u;
    if (down) {
        const uint64_t now = naNow(nullptr);
        gTouchLastEventUs = now;
        gTouchEventSeq = gTouchEventSeq + 1;
        if (first) {
            // A gesture's touch-down: its attribution state is published before the notification, which can run the HID
            // action synchronously, so a flip finishing meanwhile is already measured against it. pre is the latest latch
            // strictly before touch-down (gLastLatchUs under gLatchSeq).
            uint64_t last = 0;
            for (unsigned t = 0; t < 4; ++t) {
                const uint32_t q0 = gLatchSeq;
                __asm__ volatile("dmb ish" ::: "memory");
                const uint64_t l0 = gLastLatchUs[0], l1 = gLastLatchUs[1];
                __asm__ volatile("dmb ish" ::: "memory");
                if ((q0 & 1u) || gLatchSeq != q0) continue;
                last = l0 && l0 < now ? l0 : (l1 && l1 < now ? l1 : 0);
                break;
            }
            gGesturePreUs = last && now - last < 2000000 ? uint32_t(now - last) : 0u;
            gGestureGotFirstResp = 0;
            gGestureQueued = 0;
            gGestureFrames = 0;
            if (gActivePhase == 1 && gGestureIdx < 4) gGestureIdx = gGestureIdx + 1;
            else if (gActivePhase != 1) gGestureIdx = 0;   // an unmeasured swipe: no frame record
            __asm__ volatile("dmb ish" ::: "memory");
            gGestureFirstDownUs = now;
            __asm__ volatile("dmb ish" ::: "memory");
        }
    }
    gta4l_touch_notify();
}
static void touchSwipe(int x0, int y0, int x1, int y1, int ms)
{
    const int steps = ms / 8 > 0 ? ms / 8 : 1;
    for (int i = 0; i <= steps; ++i) {
        touchPublish(true, x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps, i == 0);
        IOSleep(8);
    }
    touchPublish(false, 0, 0);
}
static void touchTap(int x, int y)
{
    touchPublish(true, x, y);
    IOSleep(80);
    touchPublish(false, 0, 0);
}
uint32_t gTouchScript;
uint32_t gNmPhaseStart = 320;   // gta4l-nm-phase-start: where NativeMetal's diagnostic phase 0 begins (s of uptime)
namespace {
void screenShot(unsigned tag);
void screenCrop(unsigned tag, uint32_t x0, uint32_t y0, uint32_t step, uint32_t rows);
void screenMeasure(const char *what, unsigned phase);
void screenBand(unsigned phase);
uint32_t ddrMhz(void);
uint32_t gccMeasureKhz(uint32_t sel);
extern uint32_t gClkMeasure;
uint32_t gpuccGfx3dKhz(void);
}
void touchScript(void *, wait_result_t)
{
    if (&thread_soft_bind_cluster_type) thread_soft_bind_cluster_type(current_thread(), 'E');
    PE_parse_boot_argn("gta4l-nm-phase-start", &gNmPhaseStart, sizeof gNmPhaseStart);
    if (gNmPhaseStart < 120 || gNmPhaseStart > 1200) gNmPhaseStart = 320;
    // Mode 4 starts 30 s before its first phase (gpu73: at 260 s the tablet was still on the boot logo).
    const uint64_t begin = gTouchScript == 4 ? uint64_t(gNmPhaseStart - 30) * 1000000ull : 260000000ull;
    while (naNow(nullptr) < begin) IOSleep(1000);
    GN_LOG("touch script start mode=%u", gTouchScript);
    touchSwipe(500, 997, 500, 450, 250);   // unlock (home gesture on the lock screen; centre: from x 250 it did not unlock, gpu85)
    IOSleep(4000);
    if (gTouchScript == 1) {
        // Two home gestures (an app restored by the unlock goes away). A USB "Trust This Computer?" prompt, if shown, takes
        // every swipe until the owner answers it (gpu74, gpu79).
        for (unsigned i = 0; i < 2; ++i) {
            touchSwipe(250, 998, 250, 450, 300);
            IOSleep(2000);
        }
        // No tap: the alert is the USB "Trust This Computer?" prompt, which only the owner answers (2026-12-24).
        IOSleep(2000);
    }
    if (gTouchScript == 2) {
        // Mode 2: open Photos from the dock and stay, so the late screenshots show its library thumbnails (YCbCr colours).
        // One unlock swipe did not always take (gpu67 stayed on the lock screen); a home gesture on the home screen is
        // harmless, so two more follow before the tap.
        for (unsigned i = 0; i < 2; ++i) {
            touchSwipe(250, 998, 250, 450, 300);
            IOSleep(3000);
        }
        touchTap(463, 962);
        GN_LOG("touch script done photos");
        thread_terminate(current_thread());
    }
    if (gTouchScript == 4) {
        // Mode 4: NativeMetal's diagnostic phases (boot-arg gta4l-nm-phases): phase k runs from gta4l-nm-phase-start + 80k s
        // of uptime for 80 s.
        // In each window: Control Center (its module glyphs drew as black squares), the search keyboard (black stair-step key
        // shadows) and the widget page, each measured, and screenshots of the first two; then, back on the home screen, its
        // banded widget (four flat greys since gpu59) as a colour profile and a half-resolution crop. The phases tint one
        // texture class each (1 IOSurface-backed, 2 mipmapped or a mip view, 3 a side of at most 8 texels, 4 the rest:
        // green reads as zero, so the widget turns magenta in the phase whose textures carry it) and 5 sets ij_linear_pixel
        // for fragment shaders that read fragcoord or their face, as Turnip does on A6XX.
        for (unsigned i = 0; i < 2; ++i) {
            touchSwipe(250, 998, 250, 450, 300);
            IOSleep(3000);
        }
        // gpu74: a system alert sat over the home screen and took every gesture: the owner identified it as the USB
        // "Trust This Computer?" prompt (the bridge's usbmuxd pairing). Record the alert area at full resolution twice.
        screenCrop(150, 470, 900, 1, 180);
        // No tap: the alert is the USB "Trust This Computer?" prompt, which only the owner answers (2026-12-24).
        IOSleep(2000);
        screenCrop(151, 470, 900, 1, 180);
        uint32_t phases = 4;
        PE_parse_boot_argn("gta4l-nm-phases", &phases, sizeof phases);
        if (phases > 5) phases = 5;
        for (unsigned k = 0; k <= phases; ++k) {
            const uint64_t start = (uint64_t(gNmPhaseStart) + 80ull * k + 12ull) * 1000000ull;
            while (naNow(nullptr) < start) IOSleep(250);
            GN_LOG("touch script phase %u", k);
            touchSwipe(960, 2, 960, 450, 300);   // Control Center, from the top right corner
            IOSleep(4000);
            screenMeasure("cc", k);
            screenShot(100 + k);
            touchSwipe(250, 998, 250, 500, 250);   // dismiss
            IOSleep(3000);
            touchSwipe(500, 350, 500, 650, 300);   // search and its keyboard
            IOSleep(4000);
            screenMeasure("kb", k);
            screenShot(110 + k);
            // gpu75 showed clean key shadows with the framebuffer-fetch barrier, now the default; no key crop (log space).
            touchSwipe(250, 998, 250, 500, 250);   // home gesture
            IOSleep(3000);
            touchSwipe(150, 500, 850, 500, 300);   // the widget page
            IOSleep(3000);
            screenMeasure("wg", k);
            if (k == 0 || k == phases) screenShot(120 + k);
            touchSwipe(850, 500, 150, 500, 300);   // back
            IOSleep(2000);
            // The home screen's widget (x 165..575, y 120..530). gpu75's crop 140+k was taken on the widget page instead.
            screenBand(k);
            screenCrop(160 + k, 165, 120, 2, 205);
        }
        GN_LOG("touch script done phases");
        thread_terminate(current_thread());
    }
    if (gTouchScript == 5) {
        // Mode 5: what limits the frame rate. Its home gestures start at the bottom centre, as in gpu80, the one run whose eight
        // loops all drew (gpu82: from the bottom-left corner they opened the screenshot editor). Waits until the compositor presents, then runs the mode-1 loop twice under each
        // presentation setting (asynchronous + tear-free, asynchronous only, synchronous, asynchronous + tear-free again) and
        // logs, per loop, the frames presented, the frame-gap histogram, the job submission time and the GPU load samples.
        for (unsigned i = 0; i < 120 && !gPresentFrames; ++i) IOSleep(1000);
        IOSleep(10000);
        for (unsigned i = 0; i < 2; ++i) {
            touchSwipe(500, 997, 500, 450, 300);
            IOSleep(2000);
        }
        // No tap: the alert is the USB "Trust This Computer?" prompt, which only the owner answers (2026-12-24).
        IOSleep(2000);
        // Mode 5 (gpu96, Phase 0 baseline): eight identical loops at the boot settings (asynchronous, tear-free, from the display
        // thread). Each loop goes back to the home screen (a screenshot every other loop), then makes four gestures. Each gesture
        // opens a motion window for itself and the 900 ms after it, and only the windows count: presentations and their intervals
        // (p50, p95, max, the shares over 18 and 34 ms), GPU load samples, GPU job time for the render server and for everyone
        // else (with gpu-timeline=1 the CP's own execution time), the tear-free wait, the present copies and the fence waits.
        const uint32_t wideBoot = gFbWide;
        if (gGpuMhzAb && gGpuMhzState == 1) gpuMhzSelect(600u);
        PE_parse_boot_argn("gta4l-fb-noback-ab", &gNoBackAb, sizeof gNoBackAb);
        uint32_t deferAb = 0;
        PE_parse_boot_argn("gta4l-fb-defer-ab", &deferAb, sizeof deferAb);
        static const uint8_t kNoBack[8] = {0, 1, 0, 1, 1, 0, 1, 0}, kDefer[8] = {1, 0, 1, 0, 0, 1, 0, 1};
        static uint32_t sorted[1024];
        // gta4l-touch-loops=N (default 8, 1..200): more loops keep the compositor drawing for a longer profile (about 14 s
        // each); the A/B patterns repeat every eight loops and only the first eight take screenshots.
        uint32_t loops = 8;
        PE_parse_boot_argn("gta4l-touch-loops", &loops, sizeof loops);
        if (loops < 1 || loops > 200) loops = 8;
        // gta4l-touch-cool=N (default 0, off): before loop N, idle until the thermal ceiling releases (at most
        // gta4l-touch-cool-max=<s>, default 180), so the loops after it measure the clock restored under load.
        uint32_t coolAt = 0, coolMax = 180;
        PE_parse_boot_argn("gta4l-touch-cool", &coolAt, sizeof coolAt);
        PE_parse_boot_argn("gta4l-touch-cool-max", &coolMax, sizeof coolMax);
        if (coolMax < 10 || coolMax > 600) coolMax = 180;
        for (unsigned k = 0; k < loops; ++k) {
            if (coolAt && k == coolAt) {
                const uint32_t capped0 = gGpuThermalCapped;
                uint32_t waited = 0;
                GN_LOG("touch cool start loop %u capped=%u gpu-dc=%d", k, capped0, gGpuTempDc);
                while (gGpuThermalCapped && waited < coolMax) {
                    IOSleep(1000);
                    ++waited;
                }
                GN_LOG("touch cool done loop %u capped=%u waited=%us gpu-dc=%d mhz=%u", k, gGpuThermalCapped, waited, gGpuTempDc,
                       selectedMhz());
            }
            gNoBack = gNoBackAb ? kNoBack[k & 7] : 0u;
            if (deferAb) gDeferOff = kDefer[k & 7] ? 0u : 1u;
            // gta4l-gpu-mhz-ab=1 with gta4l-gpu-mhz=600 (the owner's approved 465/600 MHz A/B): alternate loop by loop.
            static const uint16_t kMhz[8] = {465, 600, 465, 600, 600, 465, 600, 465};
            if (gGpuMhzAb && gGpuMhzState == 1) gpuMhzSelect(kMhz[k & 7]);
            const uint32_t defer0 = gDeferCount, deferNow0 = gDeferNow;
            // gpu79: after the first loop the swipes drew nothing; start each loop from the home screen and record it.
            touchSwipe(500, 997, 500, 450, 300);
            IOSleep(1500);
            if (!(k & 1) && k < 8) screenShot(170 + k);
            gActivePhase = 0;
            gActiveN = 0;
            gActiveFrames = 0;
            gActivePrevUs = 0;
            gActiveTailGaps = 0;
            gActiveTailMaxUs = 0;
            gActiveLatchN = 0;
            gActiveLatches = 0;
            gActiveNewSurfLatches = 0;
            gActiveLatchMisses = 0;
            for (auto &count : gMissStage) count = 0;
            gArmLate2ms = 0;
            gArmLate5ms = 0;
            workResetLoop();
            if (gWork == 2) work2ResetLoop(k);
            gActiveLatchUsPrev = 0;
            gActiveLatchVsyncPrev = 0;
            gActiveLastSlot = -1;
            for (unsigned hb = 0; hb < 6; ++hb) gLatchRefreshHist[hb] = 0;
            for (auto &t : gPostAct) {
                t.sum = 0;
                t.n = 0;
                t.max = 0;
            }
            gActiveInLatN = 0;
            gActiveFirstRespSumUs = 0;
            gActiveFirstRespN = 0;
            for (unsigned g = 0; g < 4; ++g) {
                gActiveFirstRespUs[g] = 0;
                gActiveFirstPreUs[g] = 0;
                gActiveFirstSwUs[g] = 0;
                gActiveFirstQ[g] = 0;
                for (unsigned f = 0; f < 3; ++f) {
                    gFrameR[g][f] = 0x7fffffff;
                    gFrameL[g][f] = -1;
                    gFrameA[g][f] = -1;
                }
            }
            gGestureIdx = 0;
            gGestureFrames = 0;
            gGestureFirstDownUs = 0;
            gGestureGotFirstResp = 0;
            const uint32_t busyA0 = gLoadBusyA, samplesA0 = gLoadSamplesA, vwaits0 = gVsyncWaits, scanJobs0 = gScanJobs,
                           torn0 = gScanTorn[0], tbl0 = native_adreno_table_switches[1];
            const uint64_t vwait0 = gVsyncWaitUs, scanCopy0 = gScanCopyUs, scanBack0 = gScanBackUs,
                           wfN0 = native_adreno_wait_outer[0], wfUs0 = native_adreno_wait_outer[1];
            uint64_t own0[2][4];
            for (unsigned a = 0; a < 2; ++a)
                for (unsigned b = 0; b < 4; ++b) own0[a][b] = native_adreno_job_owner[a][b];
            uint64_t actOwn[2][4] = {}, actKern[4] = {};
            uint64_t motionWsN = 0, motionWsUs = 0, motionKernN = 0, motionKernUs = 0;
            struct GestureCost {
                uint64_t wsN, wsUs, kernN, kernUs;
                uint32_t intervals, misses;
            } costs[4] = {};
            unsigned gestureIndex = 0;
            uint32_t prevIntervals = 0, prevMisses = 0;
            uint64_t actWfN = 0, actWfUs = 0, actBackCpJobs = 0, actBackCpUs = 0;
            uint32_t actTbl = 0;
            volatile uint64_t * const kernOwner = &native_adreno_job_kernel[0];
            uint32_t snoc = 0, bimcGpu = 0, gfx3d = 0;
            // The clock sample counts only while gfx3d is clocked at a known source and no switch lands during it; gestures
            // 2-4 try in turn until one does. mv: 0 valid, 1 parked on XO, 2 unknown source, 3 a switch landed, 4 none
            // tried, no idle-clock lock, or a zero count.
            uint32_t measMv = 4, measSel = 0;
            auto gesture = [&](uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms, bool clocks) {
                uint64_t gOwn0[2][4], gKern0[4] = {};
                for (unsigned a = 0; a < 2; ++a)
                    for (unsigned b = 0; b < 4; ++b) gOwn0[a][b] = native_adreno_job_owner[a][b];
                if (kernOwner)
                    for (unsigned b = 0; b < 4; ++b) gKern0[b] = kernOwner[b];
                const uint64_t gWfN0 = native_adreno_wait_outer[0], gWfUs0 = native_adreno_wait_outer[1];
                const uint32_t gTbl0 = native_adreno_table_switches[1];
                const uint32_t gBackCpJobs0 = gFlipBackCpJobs;
                const uint64_t gBackCpUs0 = gFlipBackCpUs;
                gActivePrevUs = 0;
                gActiveLatchUsPrev = 0;
                gActiveLatchVsyncPrev = 0;
                gActiveLastSlot = -1;
                gGestureFirstDownUs = 0;
                gGestureGotFirstResp = 0;
                gActivePhase = 1;
                idleClockWake();   // the motion window's load samples start now (gta4l-gpu-idle-ondemand)
                touchSwipe(x0, y0, x1, y1, ms);
                // Phase 1 lasts 250 ms from the end of the swipe whether or not a sample is taken, so a skipped or
                // retried measurement never shortens the motion window. Without the idle-clock lock no sample is taken.
                const uint64_t phase1Us = naNow(nullptr);
                if (clocks && gClkMeasure && measMv != 0 && gClockLock) {   // mid-animation: about 55 ms of counting
                    IOSimpleLockLock(gClockLock);
                    const bool low0 = gClockLow, stale0 = gGfx3dStale != 0;
                    const uint32_t gen0 = gClockGen, sel0 = selectedMhz();
                    IOSimpleLockUnlock(gClockLock);
                    if (low0) {
                        measMv = 1;
                    } else if (stale0) {
                        measMv = 2;
                    } else {
                        const uint32_t g = gpuccGfx3dKhz(), b = gccMeasureKhz(0x90), sn = gccMeasureKhz(0x7);
                        IOSimpleLockLock(gClockLock);
                        const bool same = gClockGen == gen0 && !gClockLow && !gGfx3dStale;
                        IOSimpleLockUnlock(gClockLock);
                        if (same && g) {
                            gfx3d = g;
                            bimcGpu = b;
                            snoc = sn;
                            measSel = sel0;
                            measMv = 0;
                        } else {
                            measMv = same ? 4 : 3;   // a zero count leaves the next gesture to try
                        }
                    }
                }
                {
                    const uint64_t spent = naNow(nullptr) - phase1Us;
                    if (spent < 250000) IOSleep(uint32_t((250000 - spent + 999) / 1000));
                }
                gActivePhase = 2;   // settle tail (remaining 650 ms of the 900 ms post-swipe window)
                // CP-timed jobs retiring in the same window as the latch histogram.
                GestureCost &cost = costs[gestureIndex++];
                cost.wsN = native_adreno_job_owner[1][2] - gOwn0[1][2];
                cost.wsUs = native_adreno_job_owner[1][3] - gOwn0[1][3];
                if (kernOwner) {
                    cost.kernN = kernOwner[2] - gKern0[2];
                    cost.kernUs = kernOwner[3] - gKern0[3];
                }
                motionWsN += cost.wsN;
                motionWsUs += cost.wsUs;
                motionKernN += cost.kernN;
                motionKernUs += cost.kernUs;
                IOSleep(650);
                gActivePhase = 0;
                gActivePrevUs = 0;
                gActiveLatchUsPrev = 0;
                gActiveLatchVsyncPrev = 0;
                // 30 ms settle at the start of the 1,600 ms idle pause so near-edge GPU jobs retire into active sums.
                IOSleep(30);
                for (unsigned a = 0; a < 2; ++a)
                    for (unsigned b = 0; b < 4; ++b) actOwn[a][b] += native_adreno_job_owner[a][b] - gOwn0[a][b];
                if (kernOwner)
                    for (unsigned b = 0; b < 4; ++b) actKern[b] += kernOwner[b] - gKern0[b];
                actWfN += native_adreno_wait_outer[0] - gWfN0;
                actWfUs += native_adreno_wait_outer[1] - gWfUs0;
                actTbl += native_adreno_table_switches[1] - gTbl0;
                actBackCpJobs += gFlipBackCpJobs - gBackCpJobs0;
                actBackCpUs += gFlipBackCpUs - gBackCpUs0;
                IOSleep(1570);
                // Phase 1 latch counters are settled. Keep all logging outside the four gestures.
                uint32_t intervals = 0;
                for (unsigned b = 0; b < 6; ++b) intervals += gLatchRefreshHist[b];
                const uint32_t misses = gActiveLatchMisses;
                cost.intervals = intervals - prevIntervals;
                cost.misses = misses - prevMisses;
                prevIntervals = intervals;
                prevMisses = misses;
            };
            gesture(150, 500, 850, 500, 300, false);   // to the widget page
            gesture(850, 500, 150, 500, 300, true);    // back to the home screen
            gesture(500, 350, 500, 650, 300, true);    // search (clock sample only if gesture 2's was not valid)
            gesture(500, 997, 500, 500, 250, true);    // home gesture (likewise)
            auto sortSamples = [&](const volatile uint32_t *src, uint32_t count) {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t v = src[i];
                    uint32_t j = i;
                    for (; j && sorted[j - 1] > v; --j) sorted[j] = sorted[j - 1];
                    sorted[j] = v;
                }
            };
            const uint32_t n = gActiveN < 1024 ? gActiveN : 1024;
            uint32_t over18 = 0, over34 = 0;
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t v = gActiveGaps[i];
                over18 += v > 18000;
                over34 += v > 34000;
            }
            sortSamples(gActiveGaps, n);
            const uint32_t vw = gVsyncWaits - vwaits0, jobs = gScanJobs - scanJobs0, jd = jobs ? jobs : 1u;
            GN_LOG("touch noback loop %u noback=%u defer=%u deferred=%u now=%u", k, gNoBack, gDeferOff ? 0u : 1u,
                   gDeferCount - defer0, gDeferNow - deferNow0);
            GN_LOG("touch active loop %u frames=%u gaps=%u p50=%u p95=%u max=%uus over18=%u over34=%u tail_gaps=%u tail_max=%uus "
                   "load=%u/%u vwait=%u/%llums thread=%u mhz=%u gfx3d=%u bimc_gpu=%u snoc=%ukHz msel=%u mv=%u", k, gActiveFrames, n,
                   n ? sorted[n / 2] : 0u, n ? sorted[(n * 95u) / 100u] : 0u, n ? sorted[n - 1] : 0u, over18, over34,
                   gActiveTailGaps, gActiveTailMaxUs, gLoadBusyA - busyA0, gLoadSamplesA - samplesA0, vw,
                   (unsigned long long)((gVsyncWaitUs - vwait0) / 1000), gPresentWorkerStarted ? gFbPresentThread : 0u,
                   selectedMhz(), gfx3d, bimcGpu, snoc, measSel, gClkMeasure ? measMv : 4u);
            const uint32_t ln = gActiveLatchN < 1024 ? gActiveLatchN : 1024;
            sortSamples(gActiveLatchGapsUs, ln);
            const uint32_t lp50 = ln ? sorted[ln / 2] : 0u, lp95 = ln ? sorted[(ln * 95u) / 100u] : 0u,
                           lmax = ln ? sorted[ln - 1] : 0u;
            const uint32_t inN = gActiveInLatN < 1024 ? gActiveInLatN : 1024;
            sortSamples(gActiveInLat, inN);
            const uint32_t inP50 = inN ? sorted[inN / 2] : 0u, inP95 = inN ? sorted[(inN * 95u) / 100u] : 0u;
            const uint32_t firstResp = gActiveFirstRespN ? uint32_t(gActiveFirstRespSumUs / gActiveFirstRespN) : 0u;
            const uint32_t fn = gActiveFirstRespN < 4 ? gActiveFirstRespN : 4u;
            GN_LOG("touch latch loop %u latches=%u new=%u rf=1:%u/2:%u/3:%u/4:%u/5:%u/6+:%u p50=%u p95=%u max=%uus misses=%u "
                   "in_p50=%u in_p95=%u first=%uus first_n=%u first_g=%u/%u/%u/%uus", k, gActiveLatches, gActiveNewSurfLatches,
                   gLatchRefreshHist[0], gLatchRefreshHist[1], gLatchRefreshHist[2], gLatchRefreshHist[3], gLatchRefreshHist[4],
                   gLatchRefreshHist[5], lp50, lp95, lmax, gActiveLatchMisses, inP50, inP95, firstResp, gActiveFirstRespN,
                   fn > 0 ? gActiveFirstRespUs[0] : 0u, fn > 1 ? gActiveFirstRespUs[1] : 0u, fn > 2 ? gActiveFirstRespUs[2] : 0u,
                   fn > 3 ? gActiveFirstRespUs[3] : 0u);
            GN_LOG("touch resp loop %u n=%u pre=%u/%u/%u/%uus sw=%u/%u/%u/%uus q=%u/%u/%u/%u", k, fn, gActiveFirstPreUs[0],
                   gActiveFirstPreUs[1], gActiveFirstPreUs[2], gActiveFirstPreUs[3], gActiveFirstSwUs[0], gActiveFirstSwUs[1],
                   gActiveFirstSwUs[2], gActiveFirstSwUs[3], gActiveFirstQ[0], gActiveFirstQ[1], gActiveFirstQ[2],
                   gActiveFirstQ[3]);
            for (unsigned g = 0; g < 4; ++g)   // 0x7fffffff r: no validateSwap time; -1 l: no frame
                GN_LOG("touch frames loop %u g=%u r=%d/%d/%dus l=%d/%d/%dus a=%d/%d/%d", k, g + 1, gFrameR[g][0], gFrameR[g][1],
                       gFrameR[g][2], gFrameL[g][0], gFrameL[g][1], gFrameL[g][2], gFrameA[g][0], gFrameA[g][1], gFrameA[g][2]);
            {
                char post[192];
                postFormat(post, sizeof post, gPostAct);
                GN_LOG("touch post loop %u %s", k, post);
            }
            uint64_t d[2][4];
            for (unsigned a = 0; a < 2; ++a)
                for (unsigned b = 0; b < 4; ++b) d[a][b] = native_adreno_job_owner[a][b] - own0[a][b];
            auto avg = [](uint64_t sum, uint64_t count) {return (unsigned long long)(count ? sum / count : 0u);};
            GN_LOG("touch motion loop %u req=%u queue=%u fence=%u armed=%u unknown=%u late2=%u late5=%u ws=%llu/%lluus kern=%llu/%lluus",
                   k, gMissStage[GTA4L_WAIT_REQUEST], gMissStage[GTA4L_WAIT_SWAP], gMissStage[GTA4L_WAIT_ARM],
                   gMissStage[GTA4L_WAIT_LATCH], gMissStage[GTA4L_WAIT_UNKNOWN], gArmLate2ms, gArmLate5ms,
                   (unsigned long long)motionWsN, avg(motionWsUs, motionWsN),
                   (unsigned long long)motionKernN, avg(motionKernUs, motionKernN));
            if (gWork) {
                GN_LOG("touch work loop %u f=%u m=%u cpv=%u cpbad=%u torn=%u missing=%u exh=%u stale=%u dup=%u conf=%u ovf=%u ovfe=%u ovf16=%u ovf8=%u ovfcap=%u amb=%u",
                       k, gWorkFrames, gWorkMatched, gWorkCpValid, gWorkCpInvalid, gWorkTorn, gWorkMissing,
                       gWorkExhausted, gWorkStale, gWorkDup, gWorkConflict, gWorkOvf, gWorkOvfEmit,
                       gWorkOvfSat16, gWorkOvfSat8, gWorkOvfMidCap, gWorkAmbFrames);
                GN_LOG("touch work mid loop %u mp=%u md=%u mt=%u mu=%u sg=%u sc=%u pr=%u ex=%u area=%llu max=%ux%u flags=%x cand=%u/%u/%u/%u src=%ux%u dst=%ux%u carea=%llu",
                       k, gWorkMidPasses, gWorkMidDraws, gWorkMidTargets, gWorkMidUnresolved,
                       gWorkMidSampledGfx, gWorkMidSampledComp, gWorkMidPriv, gWorkMidExt,
                       (unsigned long long)gWorkMidAreaSum, gWorkMidMaxW, gWorkMidMaxH, gWorkMidFlags,
                       gWorkCandPasses, gWorkCandDraws, gWorkCandStrict, gWorkCandAmbig,
                       gWorkCandSrcW, gWorkCandSrcH, gWorkCandDstW, gWorkCandDstH,
                       (unsigned long long)gWorkCandAreaSum);
                GN_LOG("touch work reuse loop %u chk=%llu hit=%llu msig=%llu mgen=%llu rej=%llu/%llu/%llu/%llu hd=%llu hk=%llu hmid=%llu hfull=%llu",
                       k, (unsigned long long)gWorkReuseChk, (unsigned long long)gWorkReuseHits,
                       (unsigned long long)gWorkReuseMissSig, (unsigned long long)gWorkReuseMissGen,
                       (unsigned long long)gWorkReuseRejExt, (unsigned long long)gWorkReuseRejLoad,
                       (unsigned long long)gWorkReuseRejBody, (unsigned long long)gWorkReuseRejUntracked,
                       (unsigned long long)gWorkReuseHitsDraws, (unsigned long long)gWorkReuseHitsKpx,
                       (unsigned long long)gWorkReuseHitMid, (unsigned long long)gWorkReuseHitFull);
                {
                    char wl[512];
                    size_t used = (size_t)snprintf(wl, sizeof wl, "touch work gcp loop %u", k);
                    for (unsigned g = 0; g < 5u && used < sizeof wl; ++g) {
                        used += (size_t)snprintf(wl + used, sizeof wl - used,
                            " g%u=%u/%llu/%u/%llu", g, gWorkGestCpN[g], (unsigned long long)gWorkGestCpUs[g],
                            gWorkGestCandCpN[g], (unsigned long long)gWorkGestCandCpUs[g]);
                    }
                    if (used < sizeof wl) GN_LOG("%s", wl);
                }
                GN_LOG("touch work copy loop %u sw=%u hw=%u seq=%u/%u gap=%u/%u/%u gmiss=%u/%u/%u blk=%u/%u blkadj=%u/%u order=%u/%u/%u/%u/%u omiss=%u/%u/%u/%u/%u inv=%u/%u/%u/%u/%u/%u",
                       k, gWorkCopySwPend, gWorkCopyHwInc, gWorkCopySeq[1], gWorkCopySeq[2],
                       gWorkCopyGap[0], gWorkCopyGap[1], gWorkCopyGap[2], gWorkCopyGapMiss[0],
                       gWorkCopyGapMiss[1], gWorkCopyGapMiss[2], gWorkCopySubFrames, gWorkCopySubMiss,
                       gWorkCopySubAdjFrames, gWorkCopySubAdjMiss,
                       gWorkCopyOrder[0], gWorkCopyOrder[1], gWorkCopyOrder[2], gWorkCopyOrder[3], gWorkCopyOrder[4],
                       gWorkCopyOrderMiss[0], gWorkCopyOrderMiss[1], gWorkCopyOrderMiss[2],
                       gWorkCopyOrderMiss[3], gWorkCopyOrderMiss[4],
                       gWorkCopyInv[0], gWorkCopyInv[1], gWorkCopyInv[2], gWorkCopyInv[3],
                       gWorkCopyInv[4], gWorkCopyInv[5]);
                for (unsigned blk = 0; blk < 2u; ++blk) {
                    char wl[512];
                    size_t used = (size_t)snprintf(wl, sizeof wl, "touch work class%c loop %u", blk ? 'B' : 'A', k);
                    for (unsigned c = blk * 3u; c < blk * 3u + 3u && used < sizeof wl; ++c) {
                        const uint32_t frames = gWorkClsFrames[c];
                        const uint64_t cpMean = gWorkClsCpN[c] ? gWorkClsCpUs[c] / gWorkClsCpN[c] : 0u;
                        const uint64_t areaMean = frames ? gWorkClsArea[c] / frames : 0u;
                        const uint64_t blendMean = frames ? gWorkClsBlend[c] / frames : 0u;
                        used += (size_t)snprintf(wl + used, sizeof wl - used,
                            " c%u=%u/%u/%u/%u/%u/%u/%llu/%llu/%llu", c, frames, gWorkClsMiss[c], gWorkClsLate2[c],
                            gWorkClsLate5[c], gWorkClsArmed[c], gWorkClsCpN[c], (unsigned long long)cpMean,
                            (unsigned long long)areaMean, (unsigned long long)blendMean);
                    }
                    if (used < sizeof wl) GN_LOG("%s", wl);
                    used = (size_t)snprintf(wl, sizeof wl, "touch work cand%c loop %u", blk ? 'B' : 'A', k);
                    for (unsigned c = blk * 3u; c < blk * 3u + 3u && used < sizeof wl; ++c) {
                        const uint32_t cpN = gWorkClsCandCpN[c];
                        const uint64_t cpMean = cpN ? gWorkClsCandCpUs[c] / cpN : 0u;
                        used += (size_t)snprintf(wl + used, sizeof wl - used,
                            " c%u=%u/%u/%u/%llu", c, gWorkClsCandFrames[c], gWorkClsCandMiss[c], cpN,
                            (unsigned long long)cpMean);
                    }
                    if (used < sizeof wl) GN_LOG("%s", wl);
                    used = (size_t)snprintf(wl, sizeof wl, "touch work int%c loop %u", blk ? 'B' : 'A', k);
                    for (unsigned c = blk * 3u; c < blk * 3u + 3u && used < sizeof wl; ++c) {
                        used += (size_t)snprintf(wl + used, sizeof wl - used,
                            " c%u=%u/%u/%u/%u", c, gWorkClsInt[c], gWorkClsMulti[c],
                            gWorkClsCandInt[c], gWorkClsCandMulti[c]);
                    }
                    if (used < sizeof wl) GN_LOG("%s", wl);
                }
                {
                    char wl[384];
                    size_t used = (size_t)snprintf(wl, sizeof wl, "touch work gest loop %u", k);
                    for (unsigned g = 0; g < 5u && used < sizeof wl; ++g) {
                        used += (size_t)snprintf(wl + used, sizeof wl - used,
                            " g%u=%u/%u/%u/%u/%u/%u/%u/%u", g, gWorkGestFrames[g], gWorkGestMatch[g],
                            gWorkGestMiss[g][0], gWorkGestMiss[g][1], gWorkGestMiss[g][2], gWorkGestMiss[g][3],
                            gWorkGestMiss[g][4], gWorkGestMiss[g][5]);
                    }
                    if (used < sizeof wl) GN_LOG("%s", wl);
                    used = (size_t)snprintf(wl, sizeof wl, "touch work gcand loop %u", k);
                    for (unsigned g = 0; g < 5u && used < sizeof wl; ++g) {
                        const uint32_t cpN = gWorkGestCandCpN[g];
                        const uint64_t cpMean = cpN ? gWorkGestCandCpUs[g] / cpN : 0u;
                        used += (size_t)snprintf(wl + used, sizeof wl - used,
                            " g%u=%u/%u/%u/%llu", g, gWorkGestCandFrames[g], gWorkGestCandMiss[g], cpN,
                            (unsigned long long)cpMean);
                    }
                    if (used < sizeof wl) GN_LOG("%s", wl);
                    used = (size_t)snprintf(wl, sizeof wl, "touch work gint loop %u", k);
                    for (unsigned g = 0; g < 5u && used < sizeof wl; ++g) {
                        used += (size_t)snprintf(wl + used, sizeof wl - used,
                            " g%u=%u/%u/%u/%u", g, gWorkGestInt[g], gWorkGestMulti[g],
                            gWorkGestCandInt[g], gWorkGestCandMulti[g]);
                    }
                    if (used < sizeof wl) GN_LOG("%s", wl);
                }
            }
            if (gWork == 2) work2LogLoop(k);
            for (unsigned g = 0; g < 4; ++g) {
                const GestureCost &c = costs[g];
                // Unlike the motion line, log the sums so replay can check both counts and means.
                GN_LOG("touch gesture loop %u g=%u gaps=%u misses=%u ws_sum=%llu/%lluus kern_sum=%llu/%lluus",
                       k, g + 1, c.intervals, c.misses, (unsigned long long)c.wsN, (unsigned long long)c.wsUs,
                       (unsigned long long)c.kernN, (unsigned long long)c.kernUs);
            }
            const uint64_t dWf = native_adreno_wait_outer[0] - wfN0;
            GN_LOG("touch gpu loop %u ws=%llu/%lluus cp=%llu/%lluus other=%llu/%lluus cp=%llu/%lluus copy=%llu back=%lluus "
                   "wf=%llu/%lluus torn=%u tbl=%u act_ws=%llu/%lluus act_cp=%llu/%lluus act_other=%llu/%lluus "
                   "act_kern=%llu/%lluus act_wf=%llu/%lluus act_tbl=%u back_cp=%llu/%lluus", k, (unsigned long long)d[1][0],
                   avg(d[1][1], d[1][0]), (unsigned long long)d[1][2], avg(d[1][3], d[1][2]), (unsigned long long)d[0][0],
                   avg(d[0][1], d[0][0]), (unsigned long long)d[0][2], avg(d[0][3], d[0][2]), avg(gScanCopyUs - scanCopy0, jd),
                   avg(gScanBackUs - scanBack0, jd), (unsigned long long)dWf, avg(native_adreno_wait_outer[1] - wfUs0, dWf),
                   gScanTorn[0] - torn0, native_adreno_table_switches[1] - tbl0, (unsigned long long)actOwn[1][0],
                   avg(actOwn[1][1], actOwn[1][0]), (unsigned long long)actOwn[1][2], avg(actOwn[1][3], actOwn[1][2]),
                   (unsigned long long)actOwn[0][2], avg(actOwn[0][3], actOwn[0][2]), (unsigned long long)actKern[2],
                   avg(actKern[3], actKern[2]), (unsigned long long)actWfN, avg(actWfUs, actWfN), actTbl,
                   (unsigned long long)actBackCpJobs, avg(actBackCpUs, actBackCpJobs));
        }
        gFbGpuAsync = 1;
        gFbVsync = 1;
        gFbWide = wideBoot;
        gNoBack = 0;
        gDeferOff = 0;
        if (gGpuMhzAb) {   // the A/B is over: back to the target clock; a PLL0 that locks later selects it normally
            if (gGpuMhzState == 1) gpuMhzSelect(gGpuMhz);
            gGpuMhzAb = 0;
        }
        // One-round regression check: Control Center and Keyboard shadows under slim A610 barriers.
        touchSwipe(960, 2, 960, 450, 300);
        IOSleep(4000);
        screenMeasure("cc", 0);
        screenShot(100);
        touchSwipe(500, 997, 500, 500, 250);
        IOSleep(3000);
        touchSwipe(500, 350, 500, 650, 300);
        IOSleep(4000);
        screenMeasure("kb", 0);
        screenShot(110);
        touchSwipe(500, 997, 500, 500, 250);
        IOSleep(2000);
        GN_LOG("touch script done fps");
        thread_terminate(current_thread());
    }
    if (gTouchScript == 3) {
        // Mode 3: unlock, then pull down search and stay, so the screenshots show the keyboard (key shadows, materials).
        for (unsigned i = 0; i < 2; ++i) {
            touchSwipe(250, 998, 250, 450, 300);
            IOSleep(3000);
        }
        touchSwipe(500, 350, 500, 650, 300);
        GN_LOG("touch script done search");
        thread_terminate(current_thread());
    }
    unsigned loops = 0;
    for (; loops < 10; ++loops) {
        // Frames presented during the previous loop and the GPU clock state, for FPS comparisons (gta4l-gpu-fast-at).
        GN_LOG("touch loop %u frames=%u fast=%u", loops, gPresentFrames, gGpuFastState);
        touchSwipe(150, 500, 850, 500, 300);   // to the widget page
        IOSleep(3000);
        touchSwipe(850, 500, 150, 500, 300);   // back to the home screen
        IOSleep(3000);
        touchSwipe(500, 350, 500, 650, 300);   // search
        IOSleep(3000);
        touchSwipe(250, 998, 250, 500, 250);   // home gesture
        IOSleep(3000);
    }
    GN_LOG("touch loop %u frames=%u fast=%u", loops, gPresentFrames, gGpuFastState);
    touchSwipe(150, 500, 850, 500, 300);   // end on the widget page for the late screenshot
    GN_LOG("touch script done loops=%u", loops);
    thread_terminate(current_thread());
}
static void powerLine(char *line, size_t size)
{
    const gta4l_gpu_native_io *io = gSession.io;
    if (!io) {snprintf(line, size, "no-io"); return;}
    snprintf(line, size, "cx=%08x gx=%08x pll1=%08x gfx3d=%08x ahb=%08x cxo=%08x gcc=%08x/%08x/%08x",
             ccRead(io->gpucc, io->gpucc_bytes, 0x1540), ccRead(io->gpucc, io->gpucc_bytes, 0x100c),
             ccRead(io->gpucc, io->gpucc_bytes, 0x0100), ccRead(io->gpucc, io->gpucc_bytes, 0x1054),
             ccRead(io->gpucc, io->gpucc_bytes, 0x1078), ccRead(io->gpucc, io->gpucc_bytes, 0x109c),
             ccRead(io->gcc, io->gcc_bytes, 0x36004), ccRead(io->gcc, io->gcc_bytes, 0x3600c),
             ccRead(io->gcc, io->gcc_bytes, 0x71154));
}
// A noted submission's IB from DRAM, eight words a line, flushed every 64 lines, for decoding on the host against the
// emitter's own stream (gpu29: the first draw hangs the CP).
typedef int (*Gta4lPeek)(void *, uint64_t, uint32_t *, size_t);
static void dumpWords(const char *what, uint32_t number, uint64_t va, const uint32_t *w, size_t count)
{
    for (size_t i = 0; i < count; i += 8) {
        uint32_t v[8] = {};
        for (size_t k = 0; k < 8 && i + k < count; ++k) v[k] = w[i + k];
        kprintf("GTA4L-GPU g6 metal %s n=%u %llx+%04x %08x %08x %08x %08x %08x %08x %08x %08x\n", what, number,
                (unsigned long long)va, (unsigned)i, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
        if ((i / 8) % 64 == 63) gta4l_log_flush_now();  // gpu35: an unpaced burst overran the log ring
    }
}
// Surfaces the first four noted submissions draw into (MRT0 of each draw) and sample (2D textures their bindless sets name),
// read back once each submission has retired, as 24x40 thumbnails like the screen's (gpu34: the first pass's target held only
// the clear colour; is the content missing from the textures, or do the draws drop it?).
struct Gta4lSurface {uint64_t va; uint32_t pitch, width, height; char kind;};
struct Gta4lReadback {uint32_t fence; Gta4lPeek peek; void *vm; unsigned count; Gta4lSurface s[16]; bool done;};
static Gta4lReadback gReadback[4];
static volatile unsigned gReadbacks;
static void addSurface(Gta4lReadback &r, uint64_t va, uint32_t pitch, uint32_t width, uint32_t height, char kind)
{
    if (!va || !pitch || !width || !height || r.count >= 16) return;
    for (unsigned i = 0; i < r.count; ++i) if (r.s[i].va == va) return;
    r.s[r.count++] = {va, pitch, width, height, kind};
}
// From the IB's PKT4 writes: for the verbose submission, every draw's programs, bindless sets and vertices are logged
// (decoded on the host with ir3-disasm), and every draw's MRT0 (0x8825 base, 0x8823 pitch, 0x80b1 window scissor for its size) and every 2D texture
// its bindless sets name (SP_BINDLESS_BASE 0xab10..0xab19; 16-word descriptors, TYPE 2D, width/height/pitch/base) are
// queued for readback.
static void dumpReferences(uint32_t number, const uint32_t *w, size_t count, Gta4lPeek peek, void *vm, Gta4lReadback &rb,
                           bool verbose)
{
    uint32_t lo[10] = {}, hi[10] = {};
    static const uint32_t watch[] = {0xa81c, 0xa983, 0xab10, 0xab12, 0xab14, 0xa010, 0x8825, 0x8823, 0x80b1, 0xab16};
    uint64_t sets[16] = {};
    unsigned nsets = 0, draws = 0, nlogged = 0;
    uint64_t logged[32] = {};
    uint32_t buf[64];
    auto logRegion = [&](uint64_t va, uint32_t n) {
        if (!va) return;
        for (unsigned k = 0; k < nlogged; ++k) if (logged[k] == va) return;
        if (nlogged < 32) logged[nlogged++] = va;
        if (peek(vm, va, buf, n)) {kprintf("GTA4L-GPU g6 metal mem n=%u %llx unreadable\n", number, (unsigned long long)va); return;}
        dumpWords("mem", number, va, buf, n);
    };
    for (size_t i = 0; i < count;) {
        const uint32_t h = w[i];
        if ((h >> 28) == 4u) {
            const uint32_t n = h & 0x7f, r = (h >> 8) & 0x3ffff;
            for (uint32_t k = 0; k < n && i + 1 + k < count; ++k)
                for (unsigned j = 0; j < sizeof watch / sizeof watch[0]; ++j) {
                    if (r + k == watch[j]) lo[j] = w[i + 1 + k];
                    if (r + k == watch[j] + 1 && j != 7 && j != 8) hi[j] = w[i + 1 + k];
                }
            i += 1 + n;
        } else if ((h >> 28) == 7u) {
            if (((h >> 16) & 0x7f) == 0x38) {
                ++draws;
                const uint64_t rt = (uint64_t)hi[6] << 32 | lo[6];
                addSurface(rb, rt, (lo[7] & 0xffff) * 64, (lo[8] & 0x3fff) + 1, ((lo[8] >> 16) & 0x3fff) + 1, 'r');
                static const unsigned setRegs[] = {2u, 3u, 4u, 9u};
                for (unsigned j : setRegs) {
                    const uint64_t set = ((uint64_t)hi[j] << 32 | lo[j]) & ~uint64_t(0x3f);
                    bool seen = !set;
                    for (unsigned k = 0; k < nsets && !seen; ++k) seen = sets[k] == set;
                    if (!seen && nsets < 16) sets[nsets++] = set;
                }
                if (verbose) {
                    logRegion((uint64_t)hi[0] << 32 | lo[0], 64);
                    logRegion((uint64_t)hi[1] << 32 | lo[1], 64);
                    logRegion((uint64_t)hi[5] << 32 | lo[5], 24);
                }
            }
            i += 1 + (h & 0x3fff);
        } else {
            ++i;
        }
    }
    for (unsigned k = 0; k < nsets; ++k) {
        if (peek(vm, sets[k], buf, 64)) continue;
        if (verbose) dumpWords("mem", number, sets[k], buf, 64);
        for (unsigned d = 0; d < 4; ++d) {
            const uint32_t *t = buf + d * 16;
            if ((t[2] >> 29) != 1u) continue;                        // A6XX_TEX_2D
            const uint64_t base = ((uint64_t)(t[5] & 0x1ffff) << 32 | t[4]) & ~uint64_t(0x3f);
            addSurface(rb, base, (t[2] >> 7) & 0x3fffff, (t[1] & 0x7fff), (t[1] >> 15) & 0x7fff, 't');
        }
    }
    kprintf("GTA4L-GPU g6 metal scan n=%u draws=%u sets=%u surfaces=%u\n", number, draws, nsets, rb.count);
}
extern "C" void native_adreno_submit_dump(uint32_t number, uint64_t iova, const uint32_t *words, size_t count, Gta4lPeek peek,
                                          void *vm)
{
    const unsigned slot = gReadbacks;
    if (slot >= 4) return;
    Gta4lReadback &rb = gReadback[slot];
    rb = {};
    rb.fence = number; rb.peek = peek; rb.vm = vm;
    // gpu36: the fourth noted submission (n=15 in gpu35: 14 draws, 22 KB) whole, with every program and set it names, so
    // each draw's target and textures can be matched on the host.
    const bool verbose = slot == 3;
    if (verbose) dumpWords("ib", number, iova, words, count < 8192 ? count : 8192);
    if (peek && words) dumpReferences(number, words, count, peek, vm, rb, verbose);
    gReadbacks = slot + 1;
    gta4l_log_flush_now();
}
extern "C" volatile uint32_t native_adreno_peek_dram;
volatile uint32_t gWatchFence;
volatile uint64_t gWatchStartUs;
extern "C" void native_adreno_submit_note(uint32_t number, unsigned ring, size_t count, uint64_t iova, uint32_t bytes,
                                          const uint32_t *head, unsigned head_words)
{
    gWatchStartUs = naNow(nullptr);
    gWatchFence = number;
    uint32_t h[8] = {};
    for (unsigned i = 0; head && i < head_words && i < 8; ++i) h[i] = head[i];
    GN_LOG("metal submit n=%u r%u ibs%u ib0=%llx/%u %08x %08x %08x %08x %08x %08x %08x %08x", number, ring, (unsigned)count,
           (unsigned long long)iova, bytes, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
    char power[128];
    powerLine(power, sizeof power);
    GN_LOG("metal submit n=%u power %s", number, power);
}

namespace {
// What the panel shows: the firmware GOP framebuffer the display scans out (1200x2000, pitch 4800, at 0x5c000000; the
// legacy IOMobileFramebuffer is backed by it). One pixel from the centre of each 50x50 block, 24 a line, 40 lines, raw
// 32-bit values, so the host can rebuild a thumbnail of the screen from the log without anyone at the tablet.
void screenThumb(unsigned tick)
{
    constexpr uint64_t kBase = 0x5c000000u;
    constexpr uint32_t kPitch = 4800, kWidth = 1200, kHeight = 2000, kBlock = 50;
    static vm_offset_t fb;
    if (!fb) fb = ml_io_map_unmappable(kBase, kPitch * kHeight, 7u);  // Device-nGnRE: what DRAM holds
    if (!fb) {GN_LOG("metal fb t=%u map=0", tick); return;}
    for (uint32_t row = 0; row < kHeight / kBlock; ++row) {
        char line[24 * 9 + 1];
        size_t at = 0;
        for (uint32_t col = 0; col < kWidth / kBlock; ++col) {
            const uint32_t x = col * kBlock + kBlock / 2, y = row * kBlock + kBlock / 2;
            const uint32_t px = *reinterpret_cast<volatile uint32_t *>(fb + y * kPitch + x * 4);
            at += snprintf(line + at, sizeof line - at, "%08x", px);
        }
        kprintf("GTA4L-GPU g6 metal fb t=%u y=%02u %s\n", tick, row, line);
    }
    gta4l_log_flush_now();
    // The brightest pixel (by R+G+B) of every 50x50 block, every second pixel of every second row read: one-pixel samples
    // miss text on a dark screen (gpu35: all samples black; a lock screen without a wallpaper would look the same).
    for (uint32_t row = 0; row < kHeight / kBlock; ++row) {
        char line[24 * 9 + 1];
        size_t at = 0;
        for (uint32_t col = 0; col < kWidth / kBlock; ++col) {
            uint32_t best = 0, bestLuma = 0;
            for (uint32_t y = row * kBlock; y < (row + 1) * kBlock; y += 2)
                for (uint32_t x = col * kBlock; x < (col + 1) * kBlock; x += 2) {
                    const uint32_t px = *reinterpret_cast<volatile uint32_t *>(fb + y * kPitch + x * 4);
                    const uint32_t luma = (px & 0xff) + ((px >> 8) & 0xff) + ((px >> 16) & 0xff);
                    if (luma > bestLuma || !best) {best = px; bestLuma = luma;}
                }
            at += snprintf(line + at, sizeof line - at, "%08x", best);
        }
        kprintf("GTA4L-GPU g6 metal fbmax t=%u y=%02u %s\n", tick, row, line);
    }
    gta4l_log_flush_now();
    if (tick != 20 && tick != 38 && tick != 54) return;   // 54: about 27 minutes after boot, for long runs
    // A 240x400 screenshot (every fifth pixel of every fifth row, RGB), 60 pixels a line, paced so the log ring keeps up
    // (gpu36: the brightest-pixel view showed GPU-composited UI; this shows what it is).
    for (uint32_t row = 0; row < kHeight / 5; ++row) {
        for (uint32_t part = 0; part < 4; ++part) {
            char line[60 * 6 + 1];
            size_t at = 0;
            for (uint32_t col = part * 60; col < (part + 1) * 60; ++col) {
                const uint32_t px = *reinterpret_cast<volatile uint32_t *>(fb + (row * 5 + 2) * kPitch + (col * 5 + 2) * 4);
                at += snprintf(line + at, sizeof line - at, "%06x", px & 0xffffff);
            }
            kprintf("GTA4L-GPU g6 metal shot t=%u y=%03u x=%03u %s\n", tick, row, part * 60, line);
        }
        if (row % 8 == 7) gta4l_log_flush_now();
    }
    gta4l_log_flush_now();
}

vm_offset_t screenMap()
{
    static vm_offset_t fb;
    if (!fb) fb = ml_io_map_unmappable(0x5c000000u, 4800u * 2000u, 7u);  // as screenThumb
    return fb;
}

// The displayed view: the flipped surface (its actual canvas geometry, e.g. 840x1400 in zoom mode) through a temporary
// kernel read-only mapping, or the physical GOP framebuffer when no flip is on screen.
bool shownView(uint32_t *pitch, uint32_t *width, uint32_t *height, IOMemoryMap **map, vm_offset_t *pixels)
{
    uint32_t p = 0, w = 0, h = 0;
    if (IOMemoryDescriptor *shown = flipShownSurface(&p, &w, &h)) {
        IOMemoryMap *m = shown->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
        shown->release();
        if (m && w && h && m->getLength() >= uint64_t(p) * (h - 1) + uint64_t(w) * 4 && m->getVirtualAddress()) {
            *pitch = p;
            *width = w;
            *height = h;
            *map = m;
            *pixels = m->getVirtualAddress();
            return true;
        }
        OSSafeReleaseNULL(m);
    }
    vm_offset_t fb = screenMap();
    if (!fb) return false;
    *pitch = 4800u;
    *width = 1200u;
    *height = 2000u;
    *map = nullptr;
    *pixels = fb;
    return true;
}

// The touch script's 240x400 screenshot (as screenThumb's, under its own tag so the host tool keeps them apart).
void screenShot(unsigned tag)
{
    uint32_t pitch = 0, width = 0, height = 0;
    IOMemoryMap *shownMap = nullptr;
    vm_offset_t fb = 0;
    if (!shownView(&pitch, &width, &height, &shownMap, &fb)) return;
    for (uint32_t row = 0; row < 400; ++row) {
        const uint32_t y = uint32_t(((uint64_t)(2 * row + 1) * height) / 800u);
        for (uint32_t part = 0; part < 4; ++part) {
            char line[60 * 6 + 1];
            size_t at = 0;
            for (uint32_t col = part * 60; col < (part + 1) * 60; ++col) {
                const uint32_t x = uint32_t(((uint64_t)(2 * col + 1) * width) / 480u);
                const uint32_t px = *reinterpret_cast<volatile uint32_t *>(fb + y * pitch + x * 4);
                at += snprintf(line + at, sizeof line - at, "%06x", px & 0xffffff);
            }
            kprintf("GTA4L-GPU g6 metal shot t=%u y=%03u x=%03u %s\n", tag, row, part * 60, line);
        }
        if (row % 8 == 7) gta4l_log_flush_now();
    }
    gta4l_log_flush_now();
    OSSafeReleaseNULL(shownMap);
}

// A 240-pixel-wide crop from (x0, y0), every `step`-th pixel of every `step`-th row, `rows` rows, in screenShot's format.
void screenCrop(unsigned tag, uint32_t x0, uint32_t y0, uint32_t step, uint32_t rows)
{
    uint32_t pitch = 0, width = 0, height = 0;
    IOMemoryMap *shownMap = nullptr;
    vm_offset_t fb = 0;
    if (!step || !rows || !shownView(&pitch, &width, &height, &shownMap, &fb) ||
        x0 + 239u * step >= width || y0 + (rows - 1u) * step >= height) {
        OSSafeReleaseNULL(shownMap);
        return;
    }
    for (uint32_t row = 0; row < rows; ++row) {
        for (uint32_t part = 0; part < 4; ++part) {
            char line[60 * 6 + 1];
            size_t at = 0;
            for (uint32_t col = part * 60; col < (part + 1) * 60; ++col) {
                const uint32_t px = *reinterpret_cast<volatile uint32_t *>(fb + (y0 + row * step) * pitch + (x0 + col * step) * 4);
                at += snprintf(line + at, sizeof line - at, "%06x", px & 0xffffff);
            }
            kprintf("GTA4L-GPU g6 metal shot t=%u y=%03u x=%03u %s\n", tag, row, part * 60, line);
        }
        if (row % 8 == 7) gta4l_log_flush_now();
    }
    gta4l_log_flush_now();
    OSSafeReleaseNULL(shownMap);
}

// The home screen's widget as one line: 41 rows (y = 125, 135, .. 525) of the mean colour of x 200..540 (every 4th pixel),
// RRGGBB each. Up to gpu76 it showed four flat greys (77, 83, 90, 9e) changing near y 234, 364 and 499.
void screenBand(unsigned phase)
{
    const vm_offset_t fb = screenMap();
    if (!fb) return;
    char line[41 * 6 + 1];
    size_t at = 0;
    for (uint32_t i = 0; i < 41; ++i) {
        const uint32_t y = 125 + i * 10;
        uint32_t r = 0, g = 0, b = 0, n = 0;
        for (uint32_t x = 200; x <= 540; x += 4, ++n) {
            const uint32_t px = *reinterpret_cast<volatile uint32_t *>(fb + y * 4800u + x * 4);
            r += (px >> 16) & 0xff;
            g += (px >> 8) & 0xff;
            b += px & 0xff;
        }
        at += snprintf(line + at, sizeof line - at, "%02x%02x%02x", r / n, g / n, b / n);
    }
    GN_LOG("metal band p=%u %s", phase, line);
}

// Black pixels (every channel below 16) and mean luma in eight 250-row bands, every second pixel of every second row.
void screenMeasure(const char *what, unsigned phase)
{
    const vm_offset_t fb = screenMap();
    if (!fb) return;
    uint32_t black[8] = {}, luma[8] = {};
    for (uint32_t band = 0; band < 8; ++band) {
        uint64_t sum = 0;
        for (uint32_t y = band * 250; y < (band + 1) * 250; y += 2)
            for (uint32_t x = 0; x < 1200; x += 2) {
                const uint32_t px = *reinterpret_cast<volatile uint32_t *>(fb + y * 4800u + x * 4);
                const uint32_t r = (px >> 16) & 0xff, g = (px >> 8) & 0xff, b = px & 0xff;
                if (r < 16 && g < 16 && b < 16) ++black[band];
                sum += r + g + b;
            }
        luma[band] = uint32_t(sum / (125u * 600u * 3u));
    }
    GN_LOG("metal measure %s p=%u black=%u/%u/%u/%u/%u/%u/%u/%u luma=%u/%u/%u/%u/%u/%u/%u/%u", what, phase, black[0], black[1],
           black[2], black[3], black[4], black[5], black[6], black[7], luma[0], luma[1], luma[2], luma[3], luma[4], luma[5],
           luma[6], luma[7]);
    gta4l_log_flush_now();
}

// For 3 s after each noted submission, every 10 ms: whether its fence retired, the GPU interrupt count and the status bits
// seen, NativeAdreno's stall stages and recover() trace, and VM faults, each line flushed when it changes. Memory only, so a
// reset that follows a submission leaves the last state the CPU saw.
void submitWatch(void *, wait_result_t)
{
    if (&thread_soft_bind_cluster_type) thread_soft_bind_cluster_type(current_thread(), 'E');
    char last[128] = {};
    for (;;) {
        const uint32_t fence = gWatchFence;
        const uint64_t since = naNow(nullptr) - gWatchStartUs;
        if (!fence || since > 3000000) {
            IOSleep(fence ? 100 : 50);
            continue;
        }
        uint32_t f[4] = {};
        native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
        char line[128];
        snprintf(line, sizeof line, "n=%u done=%u irq=%u/%x last=%x kick=%u drain=%u samples=%u rec=%u/%x vmf=%u/%x", fence, f[1],
                 gIrqCount, gIrqSeen, gIrqLast, native_adreno_unstick[0], native_adreno_unstick[4], native_adreno_stall_kick[25],
                 native_adreno_recover_trace[0], native_adreno_recover_trace[1], native_adreno_global_fault[0],
                 native_adreno_global_fault[1]);
        if (strncmp(line, last, sizeof last)) {
            strlcpy(last, line, sizeof last);
            GN_LOG("metal watch +%llums %s", (unsigned long long)(since / 1000), line);
        }
        // A queued submission retired: a 24x40 thumbnail of each surface it drew into or sampled, as for the screen.
        for (unsigned q = 0; q < gReadbacks && q < 4; ++q) {
            Gta4lReadback &rb = gReadback[q];
            if (rb.done || !rb.peek || f[1] < rb.fence) continue;
            rb.done = true;
            for (unsigned t = 0; t < rb.count; ++t) {
                const Gta4lSurface &sf = rb.s[t];
                kprintf("GTA4L-GPU g6 metal surf n=%u #%u %c %llx %ux%u pitch=%u\n", rb.fence, t, sf.kind,
                        (unsigned long long)sf.va, sf.width, sf.height, sf.pitch);
                // Each sample through the BO's kernel mapping and from DRAM (what the GPU reads; the A610 is not IO-coherent).
                // The thumbnail is DRAM's; the counts say how many samples a cached mapping holds differently, and how many of
                // those DRAM has as zero (gpu37: only untextured layers reach the screen).
                unsigned differ = 0, dramZero = 0;
                for (uint32_t row = 0; row < 40; ++row) {
                    char text[24 * 9 + 1];
                    size_t at = 0;
                    const uint32_t y = (2 * row + 1) * sf.height / 80;
                    for (uint32_t col = 0; col < 24; ++col) {
                        const uint32_t x = (2 * col + 1) * sf.width / 48;
                        uint32_t px = 0xdeadbeefu, cached = 0xdeadbeefu;
                        if (uint64_t(x) * 4 < sf.pitch) {
                            const uint64_t va = sf.va + uint64_t(y) * sf.pitch + x * 4;
                            (void)rb.peek(rb.vm, va, &cached, 1);
                            native_adreno_peek_dram = 1;
                            (void)rb.peek(rb.vm, va, &px, 1);
                            native_adreno_peek_dram = 0;
                            if (px != cached) {++differ; dramZero += px == 0;}
                        }
                        at += snprintf(text + at, sizeof text - at, "%08x", px);
                    }
                    kprintf("GTA4L-GPU g6 metal rt%u n=%u y=%02u %s\n", t, rb.fence, row, text);
                }
                kprintf("GTA4L-GPU g6 metal coh n=%u #%u %c differ=%u/960 dram-zero=%u\n", rb.fence, t, sf.kind, differ, dramZero);
                gta4l_log_flush_now();
                IOSleep(20);
            }
            gta4l_log_flush_now();
        }
        IOSleep(10);
    }
}

// Every 15 s for ten minutes after the accelerator is registered, then every minute: the counters, the plugin's progress markers and lines, who
// asked for MetalPluginName, each client's opens/refusals and last text line, and the frontend's own rows, each when changed.
char gSeen[96][256];   // 0-47 frontend rows, 48-63 the monitor's own lines, 64-79 clients, 80+ extra kprof
bool changed(unsigned slot, const char *text)
{
    if (!strncmp(gSeen[slot], text, sizeof gSeen[slot])) return false;
    strlcpy(gSeen[slot], text, sizeof gSeen[slot]);
    return true;
}
// Display page-flip preflight (gpu96, with gta4l-mdp-probe=1; read only, after mdpProbe's clock checks). MDSS (0x05e00000): the
// hardware version and HW_INTR_STATUS (+0x10); the MDP top block (0x05e01000, dpu_hw_interrupts.c MDP_SSPP_TOP0): INTR_EN
// (+0x10) and INTR_STATUS (+0x14), INTF_1's VSYNC being bit 27; CTL_0's FLUSH (+0x018). apps_smmu (0x0c600000, SMMUv2): the
// stream-match entries that match the display's SIDs 0x420/0x422 (smmu_sde_unsec, mask 0x2), their S2CR and, for a translating
// one, its context bank's SCTLR, TTBR0, TCR and FSR; then the free stream-match entries and the context banks no S2CR uses.
static void dpuPreflight()
{
    static vm_offset_t mdss, smmu;
    if (!mdss) mdss = ml_io_map(0x05e00000u, 0x3000u);
    if (!smmu) smmu = ml_io_map(0x0c600000u, 0x80000u);
    if (!mdss || !smmu) {GN_LOG("dpu preflight map failed mdss=%d smmu=%d", mdss ? 1 : 0, smmu ? 1 : 0); return;}
    auto m = [](uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(mdss + off);};
    auto s = [](uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(smmu + off);};
    GN_LOG("dpu preflight mdss hw=%08x intr=%08x mdp_intr_en=%08x status=%08x ctl0_flush=%08x layer=%08x", m(0x0), m(0x10),
           m(0x1010), m(0x1014), m(0x2018), m(0x2000));
    const uint32_t id0 = s(0x20), id1 = s(0x24), smrs = id0 & 0xffu, cbs = id1 & 0xffu;
    const uint32_t pgsz = (id1 & (1u << 31)) ? 0x10000u : 0x1000u, numpage = 1u << (((id1 >> 28) & 7u) + 1u);
    uint64_t usedCb[4] = {};
    uint32_t freeSmr = 0;
    for (uint32_t i = 0; i < smrs && i < 128; ++i) {
        const uint32_t smr = s(0x800 + 4 * i), s2cr = s(0xc00 + 4 * i);
        if (!(smr & (1u << 31))) {++freeSmr; continue;}
        const uint32_t type = (s2cr >> 16) & 3u, cb = s2cr & 0xffu;
        if (type == 0 && cb < 256) usedCb[cb >> 6] |= 1ull << (cb & 63);
        const uint32_t id = smr & 0xffffu, mask = (smr >> 16) & 0x7fffu;
        const bool display = !((0x420u ^ id) & ~mask) || !((0x422u ^ id) & ~mask);
        if (!display) continue;
        uint32_t sctlr = 0, ttbr0lo = 0, ttbr0hi = 0, tcr = 0, fsr = 0, cbar = 0;
        if (type == 0 && cb < cbs && uint64_t(numpage + cb + 1) * pgsz <= 0x80000u) {
            const uint32_t c = numpage * pgsz + cb * pgsz;
            sctlr = s(c + 0x0);
            ttbr0lo = s(c + 0x20);
            ttbr0hi = s(c + 0x24);
            tcr = s(c + 0x30);
            fsr = s(c + 0x58);
            cbar = s(pgsz + 4 * cb);
        }
        GN_LOG("dpu preflight smr%u=%08x s2cr=%08x type=%u cb=%u cbar=%08x sctlr=%08x ttbr0=%08x%08x tcr=%08x fsr=%08x", i, smr,
               s2cr, type, cb, cbar, sctlr, ttbr0hi, ttbr0lo, tcr, fsr);
    }
    uint32_t freeCb = 0, firstFree = 0xffu;
    for (uint32_t cb = 0; cb < cbs && cb < 256; ++cb)
        if (!(usedCb[cb >> 6] & (1ull << (cb & 63)))) {++freeCb; if (firstFree == 0xffu) firstFree = cb;}
    GN_LOG("dpu preflight smmu id0=%08x id1=%08x smrs=%u free=%u cbs=%u unused=%u first_unused=%u page=%u numpage=%u gfsr=%08x",
           id0, id1, smrs, freeSmr, cbs, freeCb, firstFree, pgsz, numpage, s(0x48));
}
// gta4l-mdp-probe=1 (default 0): one read-only look at the display controller's scan-out timing, for tear-free presentation
// later. The DPU 6.3 INTF_1 block (upstream dpu_6_3_sm6115.h: mdp 0x05e01000 + 0x6a800, the DSI interface) holds the timing
// engine enable, the frame and line counters and the programmed vertical timing (dpu_hw_intf.c offsets). Only read when GCC's
// display AHB branch and dispcc's MDSS AHB and MDP branches report running (CLK_OFF, bit 31, clear); writes nothing.
uint32_t gMdpProbe;
static void mdpProbe()
{
    const gta4l_gpu_native_io *io = gSession.io;
    // GCC's display AHB branch is critical and hardware-gated (HW_CTL, bit 1): CLK_OFF reads 1 while it idles and an access
    // wakes it (gpu74: 0x8000000b), so it only has to be enabled (bit 0). The DSI brightness backend reaches the same bus.
    const uint32_t gccAhb = io ? ccRead(io->gcc, io->gcc_bytes, 0x1700c) : 0xdeadu;
    if (!io || gccAhb == 0xdeadu || !(gccAhb & 1u) || ((gccAhb & 0x80000000u) && !(gccAhb & 2u))) {
        GN_LOG("mdp probe gcc_disp_ahb=%08x: skipped", gccAhb);
        return;
    }
    static vm_offset_t dispcc, intf;
    if (!dispcc) dispcc = ml_io_map(0x05f02000u, 0x1000u);
    if (!dispcc) {GN_LOG("mdp probe dispcc map failed"); return;}
    const uint32_t ahb = *reinterpret_cast<volatile uint32_t *>(dispcc + 0x044), mdp = *reinterpret_cast<volatile uint32_t *>(dispcc + 0x008),
                   vsync = *reinterpret_cast<volatile uint32_t *>(dispcc + 0x020);
    if ((ahb | mdp) & 0x80000000u) {GN_LOG("mdp probe dispcc ahb=%08x mdp=%08x vsync=%08x: skipped", ahb, mdp, vsync); return;}
    if (!intf) intf = ml_io_map(0x05e6b000u, 0x1000u);
    if (!intf) {GN_LOG("mdp probe intf map failed"); return;}
    auto rd = [](uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(intf + 0x800 + off);};
    GN_LOG("mdp probe gcc=%08x ahb=%08x mdp=%08x vsync=%08x en=%08x cfg=%08x hsync=%08x vper=%08x vpw=%08x dvs=%08x dve=%08x "
           "avs=%08x ave=%08x status=%08x", gccAhb, ahb, mdp, vsync, rd(0x000), rd(0x004), rd(0x008), rd(0x00c), rd(0x014),
           rd(0x01c), rd(0x024), rd(0x02c), rd(0x034), rd(0x26c));
    // Twenty samples of the frame and line counters, about 1 ms apart, with their uptime: the line rate and where a frame starts.
    char line[24 * 20 + 1];
    size_t at = 0;
    const uint64_t t0 = naNow(nullptr);
    for (unsigned i = 0; i < 20; ++i) {
        const uint64_t t = naNow(nullptr) - t0;
        const uint32_t frame = rd(0x0ac), count = rd(0x0b0);
        at += snprintf(line + at, sizeof line - at, " %u:%u/%u", unsigned(t), frame, count);
        IODelay(1000);
    }
    GN_LOG("mdp probe samples%s", line);
    dpuPreflight();
}
// DDR clock, read only: the memory controller's clock controller keeps the MC clock's period (ps) at 0x0447d220 and is always on
// (linux-msm debugcc platforms/sm6115.c, measure_only_mccc_clk: rate = 1e12 / the word). No one on this board votes DDR or bus
// bandwidth over RPM (docs/gpu-audit.md: BIMC/DDR votes [U]), so this shows what the RPM leaves the DDR at while the GPU and the
// compositor run.
vm_offset_t gMccc;
uint32_t ddrMhz(void)
{
    if (!gMccc) gMccc = ml_io_map(0x0447d000u, 0x1000u);
    if (!gMccc) return 0;
    const uint32_t ps = *reinterpret_cast<volatile uint32_t *>(gMccc + 0x220u);
    return ps ? uint32_t(1000000u / ps) : 0u;
}
// gta4l-clk-measure=1 (default 0): bus clocks through GCC's debug mux and frequency counter, the sequence of debugcc's
// measure_gcc (platforms/sm6115.c: mux 0x62000 mask 0x3ff, post divider 0x30000 = 4 - 1, enable 0x30004 bit 0, XO/4 enable
// 0x28008 bit 0, counter control 0x62038 and status 0x6203c). It writes only those debug registers and restores them; each
// count takes 0x10000 XO/4 ticks (13.7 ms). Returns kHz, 0 when the clock is off or the counter does not answer.
uint32_t gClkMeasure = 0;
uint32_t gccMeasureKhz(uint32_t sel)
{
    static vm_offset_t gcc;
    if (!gcc) gcc = ml_io_map(0x01400000u, 0x70000u);
    if (!gcc) return 0;
    auto r = [](uint32_t off) -> volatile uint32_t & {return *reinterpret_cast<volatile uint32_t *>(gcc + off);};
    const uint32_t mux0 = r(0x62000), div0 = r(0x30000), en0 = r(0x30004), xo0 = r(0x28008);
    r(0x62000) = (mux0 & ~0x3ffu) | (sel & 0x3ffu);
    r(0x30000) = (div0 & ~0xfu) | 3u;
    r(0x30004) = en0 | 1u;
    r(0x28008) = xo0 | 1u;
    auto ticks = [&](uint32_t n) -> uint32_t {
        r(0x62038) = n;
        unsigned i = 0;
        for (; i < 100000 && (r(0x6203c) & (1u << 25)); ++i) IODelay(1);
        r(0x62038) = n | (1u << 20);
        for (i = 0; i < 100000 && !(r(0x6203c) & (1u << 25)); ++i) IODelay(1);
        const uint32_t v = i < 100000 ? (r(0x6203c) & 0x1ffffffu) : 0u;
        r(0x62038) = n;
        return v;
    };
    const uint64_t shortCount = ticks(0x1000), full = ticks(0x10000);
    r(0x28008) = xo0;
    r(0x30004) = en0;
    r(0x30000) = div0;
    r(0x62000) = mux0;
    if (!full || full == shortCount) return 0;
    return uint32_t((((full * 10u) + 15u) * 4800000u / ((0x10000u * 10u) + 35u)) * 4u / 1000u);
}
// The GPU core clock through GPUCC's debug mux into GCC's (debugcc platforms/sm6115.c gpu_cc: mux 0x1568 mask 0xff, post divider
// 0x10fc = 2 - 1, enable 0x1100 bit 0, gcc selector 0xe7; gpu_cc_gx_gfx3d_clk is 0xb). Restores the three registers. kHz, 0 off.
uint32_t gpuccGfx3dKhz(void)
{
    const gta4l_gpu_native_io *io = gSession.io;
    if (!io || !io->gpucc || io->gpucc_bytes < 0x1570) return 0;
    auto r = [&](uint32_t off) -> volatile uint32_t & {return *reinterpret_cast<volatile uint32_t *>(io->gpucc + off);};
    const uint32_t mux0 = r(0x1568), div0 = r(0x10fc), en0 = r(0x1100);
    r(0x1568) = (mux0 & ~0xffu) | 0xbu;
    r(0x10fc) = (div0 & ~0x3u) | 1u;
    r(0x1100) = en0 | 1u;
    const uint32_t khz = gccMeasureKhz(0xe7);
    r(0x1100) = en0;
    r(0x10fc) = div0;
    r(0x1568) = mux0;
    return khz * 2u;
}
// gta4l-gpu-trace (default 0), a bit mask of the bring-up diagnostics: 1 notes the first 16 client submissions after the
// self test (power lines, a 3 s fence watch, IB and reference dumps of the first four and readbacks of their surfaces),
// 2 logs screen thumbnails at ticks 12/20/30/38 and 240x400 screenshots at 20/38. Without it the monitor logs counters only.
uint32_t gTrace;
void metalMonitor(void *, wait_result_t)
{
    if (&thread_soft_bind_cluster_type) thread_soft_bind_cluster_type(current_thread(), 'E');
    PE_parse_boot_argn("gta4l-gpu-trace", &gTrace, sizeof gTrace);
    PE_parse_boot_argn("gta4l-mdp-probe", &gMdpProbe, sizeof gMdpProbe);
    PE_parse_boot_argn("gta4l-clk-measure", &gClkMeasure, sizeof gClkMeasure);
    vm_offset_t epssE = 0, epssP = 0;
    epssE = ml_io_map(0x0F521000u, 0x1000u);
    epssP = ml_io_map(0x0F523000u, 0x1000u);
    for (unsigned tick = 0;; ++tick) {
        IOSleep(tick < 40 ? 15000 : 60000);
        if (epssE && epssP) {
            const uint32_t stE = *reinterpret_cast<volatile uint32_t *>(epssE + 0x920u);
            const uint32_t stP = *reinterpret_cast<volatile uint32_t *>(epssP + 0x920u);
            const uint32_t capE = (*reinterpret_cast<volatile uint32_t *>(epssE + 0x704u) & 0x3ffu) * 19200u / 1000u;
            const uint32_t capP = (*reinterpret_cast<volatile uint32_t *>(epssP + 0x704u) & 0x3ffu) * 19200u / 1000u;
            char cpuLine[80];
            snprintf(cpuLine, sizeof cpuLine, "st=%u/%u cap=%u/%uMHz ddr=%uMHz", stE, stP, capE, capP, ddrMhz());
            if (changed(81, cpuLine) || (tick & 3u) == 0u) GN_LOG("metal cpu t=%u %s", tick, cpuLine);
        }
        // The self test has finished by the first tick: from here on, the first 16 client submissions are noted.
        if (tick == 0 && (gTrace & 1u)) native_adreno_submit_note_budget = 16;
        const Gta4lMetalDiagHead &d = native_adreno_metal_diag;
        char line[96];
        snprintf(line, sizeof line, "o%u b%u bad%u c%u n%u calls%u sel%u/%x ext%u/%u/%x tun%u pr%u mt%u g%u mf%u/%x", d.opens,
                 d.busy, d.bad, d.closes, d.name_reads, d.calls, d.last_selector, d.last_status, d.ext_entries,
                 d.ext_selector, d.ext_status, d.tunnel_calls, d.probes, d.marks_total, d.grants, native_adreno_mount_fail[0],
                 native_adreno_mount_fail[1]);
        if (changed(56, line)) GN_LOG("metal t=%u %s open=%s ask=%s start=%s", tick, line, d.opener[0], d.name_reader,
                                      d.starter[0]);
        snprintf(line, sizeof line, "files=%d written=%d same=%d failed=%d err=%d extensions=%d/%d", native_gpu_addon_files,
                 native_gpu_addon_written, native_gpu_addon_same, native_gpu_addon_failed, native_gpu_addon_error,
                 native_gpu_addon_stage, native_gpu_addon_status);
        if (changed(59, line)) GN_LOG("metal addon t=%u %s", tick, line);
        // GPU work from NativeAdreno's own counters: submissions and IBs, VM faults, refused submissions, both rings'
        // submitted/retired fences.
        uint32_t f[4] = {};
        native_adreno_both_rings_fences(&f[0], &f[1], &f[2], &f[3]);
        snprintf(line, sizeof line, "sub%u ibs%u max%u vmf%u/%x rej%u r0=%u/%u r1=%u/%u",
                 native_adreno_submit_ibs[0], native_adreno_submit_ibs[1], native_adreno_submit_ibs[2],
                 native_adreno_global_fault[0], native_adreno_global_fault[1], native_adreno_submit_rejection_count, f[0], f[1],
                 f[2], f[3]);
        if (changed(60, line)) GN_LOG("metal gpu t=%u %s", tick, line);
        {   // gpu104: the first GPU VM fault's address (the context bank keeps it latched until a hang check clears it)
            uint32_t cf[4] = {};
            if (native_adreno_peek_cb_fault(cf)) {
                snprintf(line, sizeof line, "fsr=%08x far=%08x%08x fsynr=%08x", cf[0], cf[2], cf[1], cf[3]);
                if (changed(82, line)) GN_LOG("metal cbfault t=%u %s", tick, line);
            }
        }
        // Whether the GPU stays powered and clocked between submissions, from gpucc and gcc.
        char power[128];
        powerLine(power, sizeof power);
        if (changed(61, power)) GN_LOG("metal power t=%u %s", tick, power);
        char clockLine[128];
        snprintf(clockLine, sizeof clockLine, "low=%d drops=%u raises=%u fails=%u pend=%u kickmax=%uus load=%u/%u fast=%u",
                 gClockLow ? 1 : 0, gClockDrops, gClockRaises, gClockFails, gClockPend, gClockKickMaxUs, gLoadBusy,
                 gLoadSamples, gGpuFastState);
        if (gClockLock && changed(62, clockLine)) GN_LOG("metal clock t=%u %s", tick, clockLine);
        if (gClockLock && (gIdleOnDemand || gGpuThermal)) {   // gta4l-gpu-idle-ondemand, gta4l-gpu-thermal: every tick
            // Deci-Celsius as the S5z36 kernel line prints it; -1 is no reading.
            const int32_t now = gpuTempDc();
            GN_LOG("metal idle t=%u ondemand=%u parked=%u parks=%u gpu-dc=%d max-dc=%d capped=%u caps=%u mhz=%u bad=%u downfail=%u "
                   "stale=%u", tick, gIdleOnDemand, gIdleParked, gIdleParks, now == kTempInvalid ? -1 : now, gGpuTempMaxDc,
                   gGpuThermalCapped, gGpuThermalCaps, selectedMhz(), gGpuThermalBad,
                   gGpuThermalDownFails, gGfx3dStale);
        }
        // Display swaps that found GPU work still running, the time they waited for it, and waits cut off at 100 ms.
        snprintf(line, sizeof line, "swaps=%u busy=%u wait=%llums max=%uus timeouts=%u", gSwapCalls, gSwapBusy,
                 (unsigned long long)(gSwapTotalUs / 1000), gSwapMaxUs, gSwapTimeouts);
        if (changed(63, line)) GN_LOG("metal swap t=%u %s", tick, line);
        {
            char kline[224];
            const uint64_t sn = native_adreno_submit_us[0], sd = sn ? sn : 1u;
            snprintf(kline, sizeof kline,
                     "n=%llu tot=%llu ret=%llu aud=%llu pub=%llu log=%llu sw=%llu tbl=%u/%u/%u scw=%u/%u/%uus",
                     (unsigned long long)sn, (unsigned long long)(native_adreno_submit_us[6] / sd),
                     (unsigned long long)(native_adreno_submit_us[1] / sd),
                     (unsigned long long)(native_adreno_submit_us[2] / sd),
                     (unsigned long long)(native_adreno_submit_us[3] / sd),
                     (unsigned long long)(native_adreno_submit_us[4] / sd),
                     (unsigned long long)(native_adreno_submit_us[5] / sd),
                     native_adreno_table_switches[0], native_adreno_table_switches[1], native_adreno_cp_aperture[3],
                     native_adreno_scanout_waits[0], native_adreno_scanout_waits[2], native_adreno_scanout_waits[3]);
            if (changed(48, kline)) GN_LOG("metal ksub t=%u %s", tick, kline);
            const uint64_t wn = native_adreno_wait_outer[0], wd = wn ? wn : 1u;
            snprintf(kline, sizeof kline,
                     "wf=%llu/%llu/p%llu/max%lluus/ll%llu irq=%llu/%llu/%llu/w%llu/s%llu/t%llu ret=%llu/%llu/sl%llu/in%llu",
                     (unsigned long long)wn, (unsigned long long)(native_adreno_wait_outer[1] / wd),
                     (unsigned long long)native_adreno_wait_outer[2], (unsigned long long)native_adreno_wait_outer[3],
                     (unsigned long long)native_adreno_wait_outer[4], (unsigned long long)native_adreno_fence_wake[0],
                     (unsigned long long)native_adreno_fence_wake[1], (unsigned long long)native_adreno_fence_wake[2],
                     (unsigned long long)native_adreno_fence_wake[3], (unsigned long long)native_adreno_fence_wake[4],
                     (unsigned long long)native_adreno_fence_wake[5], (unsigned long long)native_adreno_retire_unlocked[0],
                     (unsigned long long)native_adreno_retire_unlocked[1], (unsigned long long)native_adreno_retire_unlocked[2],
                     (unsigned long long)native_adreno_retire_unlocked[3]);
            if (changed(49, kline)) GN_LOG("metal kwait t=%u %s", tick, kline);
            uint64_t ownKib = 0, impKib = 0;
            for (unsigned mk = 0; mk < 4; ++mk) ownKib += native_adreno_maint_kind[mk][1];
            for (unsigned mk = 4; mk < 8; ++mk) impKib += native_adreno_maint_kind[mk][1];
            snprintf(kline, sizeof kline,
                     "%u/%u/%u/%u/%u/max=%uus walk=%llu/%llu/%llu kib=%llu/%llu",
                     native_adreno_job_time[0], native_adreno_job_time[2], native_adreno_job_time[3],
                     native_adreno_job_time[4], native_adreno_job_time[5], native_adreno_job_time[6],
                     (unsigned long long)native_adreno_maint_walk[0], (unsigned long long)native_adreno_maint_walk[1],
                     (unsigned long long)native_adreno_maint_walk[3], (unsigned long long)ownKib, (unsigned long long)impKib);
            if (changed(80, kline)) GN_LOG("metal kjob t=%u %s", tick, kline);
        }
        // GPU presentation (gta4l-fb-gpu): frames the A610 presented and copied back, frames left to the CPU, deadline misses,
        // recoveries during a job, busy retries, imports and evictions, the last refusal (stage/status), time per call.
        if (gFbGpu) {
            char present[256];
            const uint32_t calls = gPresentFrames + gPresentRefused;
            snprintf(present, sizeof present, "frames=%u backs=%u cpu=%u timeouts=%u recovered=%u busy=%u imports=%u/%u "
                     "last=%u/%x call=%lluus max=%uus retire=%lluus/%uus vsync=%u/%u/%lluus/%uus scan=%u/%u/%u dead=%d",
                     gPresentFrames, gPresentBacks, gPresentRefused, gPresentTimeouts, gPresentRecovered, gPresentBusy,
                     gPresentImports, gPresentEvictions, gPresentLastStage, gPresentLastStatus,
                     (unsigned long long)(calls ? gPresentTotalUs / calls : 0), gPresentMaxUs,
                     (unsigned long long)(calls ? gPresentRetireUs / calls : 0), gPresentRetireMaxUs, gVsyncWaits, gVsyncNow,
                     (unsigned long long)(gVsyncWaits ? gVsyncWaitUs / gVsyncWaits : 0), gVsyncMaxUs,
                     gPresentScanByWorker, gPresentScanFlushed, gPresentWorkerDefer, gPresent.dead ? 1 : 0);
            if (changed(54, present)) GN_LOG("metal present t=%u %s", tick, present);
        }
        // gta4l-fb-flip: frames flipped, surface maps and evictions, latch time (mean/max) and timeouts, and the fault state.
        if (gFbFlip || gFlip.tried) {
            char flip[192];
            snprintf(flip, sizeof flip, "frames=%u maps=%u/%u latch=%lluus/%uus timeouts=%u shown=%d on=%d off=%u/%u fsr=%08x far=%08x",
                     gFlipFrames, gFlipMaps, gFlipEvictions,
                     (unsigned long long)(gFlipFrames ? gFlipLatchUs / gFlipFrames : 0), gFlipLatchMaxUs, gFlipLatchTimeouts,
                     gFlip.shown, gFlip.ready ? 1 : 0, gFlipOff, gFlipOffStage, gFlipFsr, gFlipFar);
            if (changed(84, flip)) GN_LOG("metal flip t=%u %s", tick, flip);
        }
        // gta4l-dpu-vsync: vsync interrupts, other MDSS interrupts, DSI command-done masks cleared, the longest gap between two
        // vsyncs (under 1 s), the bank on and delivering, and flipLatch's sleeps on the interrupt.
        if (gDpu.tried) {
            char dpu[160];
            snprintf(dpu, sizeof dpu, "irqs=%u other=%u dsi=%u gap=%uus on=%d live=%d latch_waits=%u", gVsyncIrqs,
                     gVsyncIrqOther, gVsyncDsiMasks, gVsyncIrqMaxGapUs, gDpu.on ? 1 : 0, dpuVsyncLive() ? 1 : 0,
                     gFlipLatchIrqWaits);
            if (changed(85, dpu)) GN_LOG("metal dpu vsync t=%u %s", tick, dpu);
        }
        // gta4l-fb-flip-async: flips shown; armed on the swap, by the GPU interrupt, by a vsync, by the worker; GPU waits cut
        // at 100 ms, latch timeouts, failed flips, superseded swaps, drains; per flip the GPU wait and the swap-to-screen
        // latency (mean/max).
        if (gFbFlipAsync) {
            char async[320];
            const uint32_t n = gAsyncFlips, armed = gAsyncNow + gAsyncByGpuIrq + gAsyncByVsync + gAsyncByWorker;
            const uint32_t bcp = gFlipBackCpJobs;
            snprintf(async, sizeof async, "flips=%u now=%u gpu_irq=%u vsync=%u worker=%u gpu_timeouts=%u latch_timeouts=%u "
                     "fails=%u superseded=%u drains=%u gpu_wait=%lluus latency=%llu/%uus back_cp=%u/%llu/%uus "
                     "back_reuse=%u exact=%u/%u state=%u",
                     n, gAsyncNow, gAsyncByGpuIrq, gAsyncByVsync, gAsyncByWorker, gAsyncGpuTimeouts, gAsyncLatchTimeouts,
                     gAsyncFails, gAsyncSuperseded, gAsyncDrains,
                     (unsigned long long)(armed ? gAsyncGpuWaitUs / armed : 0), (unsigned long long)(n ? gAsyncLatUs / n : 0),
                     gAsyncLatMaxUs, bcp, (unsigned long long)(bcp ? gFlipBackCpUs / bcp : 0), gFlipBackCpMaxUs,
                     gBackStillRunningOnReuse, gAsyncExactHits, gAsyncExactMisses, gAsync.state);
            if (changed(86, async)) GN_LOG("metal flip async t=%u %s", tick, async);
            // The post-latch path per frame (n/mean/max us, PostTimer) and gta4l-fb-flip-back-wait's mode and outcomes.
            char post[256];
            postFormat(post, 192, gPost);
            const size_t used = strlen(post);
            snprintf(post + used, sizeof post - used, " bw=%u early=%u late=%u why=%u ordered=%u fr=%u", gFbFlipBackWait,
                     gBackEarly, gBackLate, gBackLateWhy, gBackOrdered, gBackForeignRec);
            if (changed(87, post)) GN_LOG("metal flip post t=%u %s", tick, post);
        }
        // gta4l-fb-cs (gpu204): the A610 compute copy-back backend, fallbacks to the A2D job and their last reason, bytes
        // copied and the compute copy-back's CP duration from the same stamps as back_cp.
        if (gFbCs) {
            char cs[192];
            const uint32_t cj = gPresentCsCpJobs;
            snprintf(cs, sizeof cs, "arg=%u jobs=%u fallbacks=%u why=%u bytes=%llu cp=%u/%llu/%uus", gFbCs,
                     gPresentCsJobs, gPresentCsFallback, gPresentCsFallbackWhy,
                     (unsigned long long)gPresentCsBytes, cj,
                     (unsigned long long)(cj ? gPresentCsCpUs / cj : 0), gPresentCsCpMaxUs);
            if (changed(88, cs)) GN_LOG("metal cs t=%u %s", tick, cs);
        }
        // gta4l-fb-scan-trace: jobs traced and refused stamps, the always-on rate, per job (us) the submission call, the lag
        // from the sample before it to the copy's start (mean/max), the scanout copy (mean/min/max) and the copy-back. Then the
        // refreshes the model shows torn (n, n + 1, n + 2), clean jobs, jobs the other orientation would tear, where the copies
        // started (256-line bins from the first active line) and where the tears show (250-row bins of the frame, top first);
        // and the last four jobs as start-end:torn@line. gta4l-fb-vsync stamps its jobs too, so these show without the trace.
        if (gScanJobs) {
            char scan[256];
            const uint64_t n = gScanJobs;
            snprintf(scan, sizeof scan, "pipe=%u flip_ud=%d jobs=%u bad=%u ao=%ukHz kick=%lluus lag=%llu/%uus "
                     "copy=%llu/%u/%uus back=%lluus", gPipe.which, gPipe.flipUd, gScanJobs, gScanBad, gScanAoKhz,
                     (unsigned long long)(gScanKickUs / n), (unsigned long long)(gScanLagUs / n), gScanLagMaxUs,
                     (unsigned long long)(gScanCopyUs / n), gScanCopyMinUs, gScanCopyMaxUs,
                     (unsigned long long)(gScanBackUs / n));
            if (changed(53, scan)) GN_LOG("metal scan t=%u %s", tick, scan);
            snprintf(scan, sizeof scan, "torn=%u/%u/%u clean=%u alt=%u start=%u,%u,%u,%u,%u,%u,%u,%u,%u "
                     "rows=%u,%u,%u,%u,%u,%u,%u,%u", gScanTorn[0], gScanTorn[1], gScanTorn[2], gScanClean, gScanAltTorn,
                     gScanHist[0], gScanHist[1], gScanHist[2], gScanHist[3], gScanHist[4], gScanHist[5], gScanHist[6],
                     gScanHist[7], gScanHist[8], gScanAt[0], gScanAt[1], gScanAt[2], gScanAt[3], gScanAt[4], gScanAt[5],
                     gScanAt[6], gScanAt[7]);
            if (changed(51, scan)) GN_LOG("metal scan tear t=%u %s", tick, scan);
            snprintf(scan, sizeof scan, "%s %s %s %s", gScanLast[(gScanLastAt + 0) & 3], gScanLast[(gScanLastAt + 1) & 3],
                     gScanLast[(gScanLastAt + 2) & 3], gScanLast[(gScanLastAt + 3) & 3]);
            if (changed(52, scan)) GN_LOG("metal scan last t=%u %s", tick, scan);
        }
        // gta4l-fb-vsync: the band count and order, the last start window (active lines from the first one), the copy times and
        // lags it came from, second waits after a late wake-up and jobs with no window.
        if (gFbVsync && gScan.ready) {
            char vsync[160];
            snprintf(vsync, sizeof vsync, "bands=%u flip=%d win=%u..%u copy=%u..%uus lag=%u..%uus retries=%u none=%u",
                     gFbVsyncBands, scanFlip(), gVsyncLo, gVsyncHi, gVsyncCopyMinUs, gVsyncCopyMaxUs, gVsyncLagMinUs,
                     gVsyncLagMaxUs, gVsyncRetries, gVsyncNone);
            if (changed(50, vsync)) GN_LOG("metal vsync t=%u %s", tick, vsync);
        }
        if ((gTrace & 2u) && (tick == 12 || tick == 20 || tick == 30 || tick == 38 || tick == 54)) screenThumb(tick);
        if (gMdpProbe && (tick == 30 || tick == 31)) mdpProbe();   // about 7.5 minutes after boot, twice
        if (d.report[0] && changed(57, d.report)) GN_LOG("metal report %s", d.report);
        if (d.report2[0] && changed(58, d.report2)) GN_LOG("metal report2 %s", d.report2);
        // The text table fills independently of the client table: a process's text line is the one recorded under its
        // own name (gpu41-46: pairing them by slot printed other processes' lines under kernel_task, the selftest's
        // connection). The kernel now keeps backboardd's lines on its own row too, not in report2.
        const unsigned rows = native_adreno_client_rows < 16 ? native_adreno_client_rows : 16;
        for (unsigned i = 0; i < rows; ++i) {
            const Gta4lClientRecord &c = native_adreno_client_log[i];
            if (!c.name[0]) continue;
            const char *text = "";
            for (unsigned j = 0; j < rows; ++j)
                if (native_adreno_client_text[j].name[0] &&
                    !strncmp(native_adreno_client_text[j].name, c.name, sizeof native_adreno_client_text[j].name))
                    text = native_adreno_client_text[j].text;
            char row[128];
            snprintf(row, sizeof row, "%.19s o%u r%u c%u peak%uMiB ref%x %.63s", c.name, c.opens, c.refused, c.closes,
                     c.peak_mib, c.last_refusal, text);
            if (changed(64 + i, row)) GN_LOG("metal client %s", row);
        }
        snprintf(line, sizeof line, "full log%u text%u", native_adreno_client_full[0], native_adreno_client_full[1]);
        if ((native_adreno_client_full[0] || native_adreno_client_full[1]) && changed(55, line))
            GN_LOG("metal clients t=%u %s", tick, line);
        for (unsigned i = 0; i < 48; ++i) {
            if (native_adreno_metal_rows[i][0] && changed(i, native_adreno_metal_rows[i]))
                GN_LOG("metal row%u %.95s", i, native_adreno_metal_rows[i]);
        }
        for (unsigned i = 0; i < 12; ++i) {
            if (native_adreno_metal_askers[i].name[0] && tick == 1)
                GN_LOG("metal asker %.19s reads=%u", native_adreno_metal_askers[i].name, native_adreno_metal_askers[i].reads);
        }
    }
}
}   // namespace

// The staged AGXAccelerator (build-gta4l-native-adreno.py: its static initializer is outside __mod_init_func).
extern "C" void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
extern "C" IOService *native_adreno_accelerator_allocate(void);
extern "C" unsigned native_adreno_accelerator_instance_size(void);
extern "C" kmod_info_t g_kernel_kmod_info;

namespace {
// gta4l-gpu-metal=1: the accelerator for the original Metal discovery (IOAcceleratorES -> MetalPluginName ->
// /System/Library/Extensions/NativeAdrenoMetal.bundle), as UniXNU-sheng GpuPowerProbe.cpp publishMetal does on iOS. The
// bundle, its NativeAdrenoMetal.publish marker and the optional NativeAdrenoMetal.clients allowlist arrive through the
// gpu-addon=1 mount; the bundle's CDHash is in the owner trust bundle. The parent class lives in the prelinked
// IOGPUFamily, so its kext is loaded first and the class registers through preModLoad/postModLoad.
// Stages: 1 kext load, 2 parent found (136 bytes), 3 own class registered, 4 object initialised, 5 registered.
bool publishMetal()
{
    unsigned stage = 1;
    IOReturn status = kIOReturnSuccess;
    const OSReturn kext = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    const OSMetaClass *parent = nullptr;
    IOService *accelerator = nullptr;
    if (kext) {status = kIOReturnNotFound; goto done;}
    {
        const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
        parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
    }
    if (!parent || parent->getClassSize() != 0x88) {status = kIOReturnNotFound; goto done;}
    stage = 2;
    {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {status = kIOReturnNoResources; goto done;}
        native_adreno_accelerator_static_init();
        status = OSMetaClass::postModLoad(handle);
        if (status) goto done;
    }
    if (native_adreno_accelerator_instance_size() != 0x88) {status = kIOReturnInvalid; goto done;}
    stage = 3;
    accelerator = native_adreno_accelerator_allocate();
    if (!accelerator) {status = kIOReturnNoMemory; goto done;}
    if (!accelerator->init()) {accelerator->release(); status = kIOReturnError; goto done;}
    // The keys the original _MTLRegisterDevices helper reads; no Apple device identity is claimed. Opens of this class are
    // granted in place of the sandbox verdict (patches/xnu/zzw-native-adreno-sandbox-grant.patch) for the processes named
    // here: that patch matches names exactly (gpu13: RecentsAvocado was refused under "*"). Which of them actually get a
    // device is the bundle's NativeAdrenoMetal.clients.
    accelerator->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accelerator->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    accelerator->setProperty("NativeSandboxGrantProcess",
                             "backboardd,SpringBoard,RecentsAvocado,iconservicesagent,PosterBoard,Preferences");
    accelerator->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    stage = 4;
    {
        IOService *attachParent = native_adreno_published_service();
        if (!attachParent) attachParent = IOService::getPlatform();
        if (!accelerator->attach(attachParent)) {accelerator->release(); status = kIOReturnNotAttached; goto done;}
    }
    accelerator->registerService();
    stage = 5;
    {
        thread_t monitor = THREAD_NULL;
        if (kernel_thread_start(metalMonitor, nullptr, &monitor) == KERN_SUCCESS) thread_deallocate(monitor);
        if (kernel_thread_start(submitWatch, nullptr, &monitor) == KERN_SUCCESS) thread_deallocate(monitor);
        PE_parse_boot_argn("gta4l-gpu-swap-wait", &gSwapWait, sizeof gSwapWait);
        presentOpen();
        dpuVsyncStart();
        PE_parse_boot_argn("gta4l-touch-script", &gTouchScript, sizeof gTouchScript);
        if (gTouchScript && kernel_thread_start(touchScript, nullptr, &monitor) == KERN_SUCCESS) thread_deallocate(monitor);
        uint32_t idle = 1;
        PE_parse_boot_argn("gta4l-gpu-idle-clock", &idle, sizeof idle);
        if (idle && !gClockLock) {
            gLastKickUs = naNow(nullptr);
            gClockLock = IOSimpleLockAlloc();
            if (gClockLock && kernel_thread_start(idleClock, nullptr, &monitor) == KERN_SUCCESS) thread_deallocate(monitor);
        }
    }
done:
    GN_LOG("metal stage=%u status=0x%x kext=0x%x parent=%u", stage, status, kext, parent ? parent->getClassSize() : 0);
    return stage == 5;
}
}   // namespace

extern "C" int gta4l_gpu_native_start(const struct gta4l_gpu_native_io *io)
{
    if (!io || !io->kgsl || !io->smmu || !io->sqe || !io->hwinit || !io->zap) return 0;
    // The caller's struct is a local of its bring-up frame (Gta4lGpuBringup.c gb_native). The register accessors, the GPU
    // interrupt and NativeAdreno's I/O hooks use it for the rest of the boot, so the session keeps its own copy: with the
    // pointer kept, every GPU register access after bring-up returned went through a reused stack slot (gpu16's bus hang,
    // gpu22-gpu24's resets at the first client submission, gpu25's out-of-range CP_RB_RPTR, gpu26's garbage clock reads).
    gSession.ioCopy = *io;
    gSession.io = &gSession.ioCopy;
    bool ok = context() && cp() && secure() && irq() && publish() && selfTest();
    unsigned metal = 1;
    (void)PE_parse_boot_argn("gta4l-gpu-metal", &metal, sizeof metal);
    if (ok && metal == 1) ok = publishMetal();
    GN_LOG("native done ok=%d metal=%u", ok, metal);
    return ok ? 1 : 0;
}
