// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument; no desktop claim.
// Adapted with credit from xVanTuring/UniXNU-tb128fu a9c3863
// (LegacyDisplayProbe.cpp, itself from UniXNU-sheng). The gta4l port keeps
// the original Legacy lifecycle, the real GOP mapping backend and the CPU
// presentation path. The TB128FU-only key store, HID, touch, GPU and USB
// probes are removed; no other board's hardware is referenced here.
// The display is the bootloader-lit firmware frame buffer (1200x2000) with
// QuartzCore's original CPU renderer.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include <stdarg.h>
#include <stdint.h>
extern "C" void native_keyevents_probe(void);
extern "C" char *proc_best_name(struct proc *);
// Bound original IOSurface getters (see scripts/build-gta4l-legacy-display.py).
// The diagnostic reads them on the accepted request's surface, before the
// family retires it; nothing here changes the copy or the verdict.
extern "C" uint64_t native_legacy_surface_width(OSObject *);
extern "C" uint64_t native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter,*activeGOPNub;
// GPU hand-off presenter (sheng-fb-gpu=1, phase 4): lives beside the display driver, which offers it frames instead of copying them.
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height);
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
volatile uint32_t native_legacy_gpu_fallbacks,native_legacy_gpu_last_status;
static IOService *activeLegacyDisplay;
// Keep one diagnostic mapping alive until reboot, even after backend stop.
// The pulse is permanently closed before any system-frame copy.
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) __attribute__((weak_import));
extern "C" void gta4l_s5z26_probe_line(char *,size_t) __attribute__((weak_import));
// Panel power for the framebuffer's selector-12 RequestPowerChange call. The
// backlight service shares the same idempotent sleep/wake state.
extern "C" int gta4l_dsi_panel_sleep(void);
extern "C" int gta4l_dsi_panel_wake(void);
static bool panelPowerHook;
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded,unitRotationAdded;
static void finishUnitScalePolicy(bool keep) {
    if(unitScaleChosen && !keep) {
        if(unitScaleAdded)unitScaleChosen->removeProperty("display-scale");
        if(unitRotationAdded)unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);unitScaleAdded=false;unitRotationAdded=false;
}
static bool publishOrMatchWord(IORegistryEntry *entry,const char *key,uint32_t value,bool &added) {
    OSObject *previous=entry->getProperty(key);
    if(previous) {
        OSData *data=OSDynamicCast(OSData,previous);uint32_t word=0;
        if(!data || data->getLength()!=sizeof(word))return false;
        memcpy(&word,data->getBytesNoCopy(),sizeof(word));return word==value;
    }
    OSData *data=OSData::withBytes(&value,sizeof(value));
    bool result=data && entry->setProperty(key,data);OSSafeReleaseNULL(data);added=result;return result;
}
extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status=-1;
volatile uint32_t native_legacy_init_result,native_legacy_start_result,native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match,native_legacy_object_size,native_legacy_released;
volatile uint64_t native_legacy_object,native_legacy_nub,native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object,native_legacy_guard_caller;
volatile int native_legacy_surface_status=-1;
volatile uint32_t native_legacy_surface_found;
extern volatile uint32_t native_ram_block_ready __attribute__((weak_import));
volatile uint32_t native_legacy_surface_wait_ms,native_legacy_ram_ready_before,native_legacy_ram_ready_after;
volatile uint64_t native_legacy_video_base,native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map,native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width,native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls,native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status=-1;
volatile uint32_t native_legacy_unit_scale_calls,native_legacy_chosen_scale,native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,native_legacy_pm_ordinal;
volatile int native_legacy_pm_status=-1;
volatile uint32_t native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request,native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status=-1;
volatile uint64_t native_legacy_transfer_bytes,native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls,native_legacy_retired_generation,native_legacy_presented_generation,native_legacy_retired_frames;
// S5z26: first accepted swap and first retired frame, in microseconds since boot.
// The kernel patch prints them, so they stay global.
volatile uint64_t native_legacy_first_swap_us,native_legacy_first_retire_us;
volatile uint64_t native_legacy_retired_current,native_legacy_retired_pending;
// S5z20: one-shot exact inputs of the first scanout copy/fill rejection. The
// component calls native_legacy_transfer_failed() at the three BadArgument
// sites before it releases the source mapping, so these values describe the
// failed attempt itself, not a later reconstruction.
volatile uint32_t native_legacy_failure_ready,native_legacy_failure_calls;
volatile uint32_t native_legacy_failure_site,native_legacy_failure_surface,native_legacy_failure_reason;
volatile uint32_t native_legacy_failure_width,native_legacy_failure_height;
volatile uint64_t native_legacy_failure_uptime,native_legacy_failure_request;
volatile uint64_t native_legacy_failure_dst,native_legacy_failure_dst_bytes,native_legacy_failure_dst_stride;
volatile uint64_t native_legacy_failure_src,native_legacy_failure_src_bytes,native_legacy_failure_src_stride;
static uint32_t native_legacy_failure_seen;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls,native_legacy_client_type;
volatile int native_legacy_client_pid,native_legacy_client_status=-1;
volatile uint64_t native_legacy_client_task,native_legacy_client_object;
char native_legacy_client_class[64];
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern void boot_progress_stage(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
static uint64_t probeNowUs(void) {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls=native_legacy_prepare_calls+1;native_legacy_prepare_reason=0;native_legacy_prepare_attempts=0;
    if (!boot_progress_prepare_scanout) return true;
    if (ml_at_interrupt_context()) {native_legacy_prepare_reason=1;return false;}
    if (!ml_get_interrupts_enabled()) {native_legacy_prepare_reason=2;return false;}
    // Yield to any in-flight diagnostic writer; never spin on a preempted
    // holder or claim a frame that the console can still overwrite.
    const uint64_t began=probeNowUs();
    for (unsigned attempt=0;attempt<100;++attempt) {
        native_legacy_prepare_attempts=attempt+1;
        if (boot_progress_prepare_scanout()) {
            if(attempt) {
                native_legacy_prepare_retried=native_legacy_prepare_retried+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
                if(attempt+1>native_legacy_prepare_max_attempts)native_legacy_prepare_max_attempts=attempt+1;
            }
            return true;
        }
        IOSleep(1);
    }
    native_legacy_prepare_failures=native_legacy_prepare_failures+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
    native_legacy_prepare_reason=3;
    if(boot_progress_cancel_scanout)boot_progress_cancel_scanout();
    return false;
}
__attribute__((noinline)) void native_legacy_display_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_client_checkpoint(void) {__asm__ volatile("" ::: "memory");}
void native_legacy_pm_observed(unsigned stage,IOReturn status,unsigned long ordinal) {
    native_legacy_pm_stage=stage;native_legacy_pm_status=status;native_legacy_pm_ordinal=(uint32_t)ordinal;
    native_legacy_pm_calls=native_legacy_pm_calls+1;
    if(stage==3)native_legacy_pm_callbacks=native_legacy_pm_callbacks+1;
}
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool,unsigned,const void *,const void *) {__asm__ volatile("" ::: "memory");}
// Last rejected swap request, copied from the original request layout the validator reads (offsets
// qualified in NativeLegacyDisplay::validateSwap). Observation only; nothing here changes the verdict.
volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3],native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];   // width, height, format, planes, stride, allocation, descriptor bytes of the last rejected surface
void native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {
    native_legacy_rej_surface[0]=width;native_legacy_rej_surface[1]=height;native_legacy_rej_surface[2]=format;native_legacy_rej_surface[3]=planes;
    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;
}
static void recordRejectedSwap(unsigned reason,const void *request,const void *surface) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    native_legacy_rej_reason=reason;
    uint64_t surfaces[4]={};memcpy(surfaces,bytes+2624,sizeof(surfaces));
    for(unsigned i=0;i<4;++i)native_legacy_rej_surfaces[i]=surfaces[i];
    const unsigned stateOffsets[3]={792,796,800},optionOffsets[3]={804,808,812};
    for(unsigned i=0;i<3;++i){uint32_t a=0,b=0;memcpy(&a,bytes+stateOffsets[i],4);memcpy(&b,bytes+optionOffsets[i],4);
        native_legacy_rej_state[i]=a;native_legacy_rej_options[i]=b;}
    uint32_t w=0,h=0;memcpy(&w,bytes+816,4);memcpy(&h,bytes+820,4);native_legacy_rej_size[0]=w;native_legacy_rej_size[1]=h;
    const unsigned rectOffsets[2]={17,81};
    for(unsigned r=0;r<2;++r){uint32_t rect[4]={};memcpy(rect,bytes+rectOffsets[r],sizeof(rect));
        for(unsigned i=0;i<4;++i)native_legacy_rej_rects[r][i]=rect[i];}
    char name[32]={};
    if(surface){const OSObject *object=reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta=object->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;
        if(cls)strlcpy(name,cls,sizeof(name));}
    memcpy(native_legacy_rej_class,name,sizeof(name));
}
// Content statistics of presented frames (copy = kind 0, blank fill = kind 1): the first 32 are kept, with the time
// in seconds since the first frame. A per-frame record shows the animation cadence and when the OS blanks the panel.
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy) {
    uint32_t n=native_legacy_frame_count;
    uint64_t now,frequency;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(!frameEpoch)frameEpoch=now;
    if(n<NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n]=kind;
        native_legacy_frame_time[n]=frequency?(uint32_t)((now-frameEpoch)/frequency):0;
        native_legacy_frame_stats[n][0]=count;native_legacy_frame_stats[n][1]=minx;native_legacy_frame_stats[n][2]=miny;
        native_legacy_frame_stats[n][3]=maxx;native_legacy_frame_stats[n][4]=maxy;
    }
    native_legacy_frame_count=n+1;
}
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4],native_legacy_frame_color_other[8];
// Called right after the matching native_legacy_frame_observed(); fills slot count-1 (or the blank slot).
void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other) {
    uint32_t n=native_legacy_frame_count;
    if(!n || n>8)return;   // dominant colours are kept for the first eight frames only
    n-=1;
    for(unsigned i=0;i<4;++i){native_legacy_frame_colors[n][i]=colors[i];native_legacy_frame_color_counts[n][i]=counts[i];}
    native_legacy_frame_color_other[n]=other;
}
// The life of every accepted swap, from the kernel's side: validated (the client submitted it), offered to the GPU copy (or started on the CPU),
// and retired. Times are microseconds since boot; the last 64 are kept.
struct SwapEvent {uint64_t submitted,offered,done;uint32_t number;};
static SwapEvent swapEvents[64];static uint32_t swapEventCount;
extern "C" void native_legacy_swap_stage(unsigned stage) {
    const uint64_t now=probeNowUs();
    uint32_t total=swapEventCount;
    if(stage==0) {
        SwapEvent &e=swapEvents[total%64];e={now,0,0,total+1};swapEventCount=total+1;return;
    }
    uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        SwapEvent &e=swapEvents[i%64];
        if(stage==1 && !e.offered && !e.done){e.offered=now;return;}
        if(stage==2 && !e.done){e.done=now;if(!e.offered)e.offered=now;return;}
    }
}
extern "C" unsigned native_legacy_swap_timeline(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    uint32_t total=swapEventCount,first=total>40?total-40:0;
    for(uint32_t i=first;i<total && at+90<cap;++i) {
        const SwapEvent &e=swapEvents[i%64];
        uint64_t previous=i>first?swapEvents[(i-1)%64].submitted:e.submitted;
        at+=snprintf(out+at,cap-at,"W%u t=%llu.%03llus +%llums offer=%lldms done=%lldms\n",e.number,(unsigned long long)(e.submitted/1000000),
            (unsigned long long)((e.submitted/1000)%1000),(unsigned long long)((e.submitted-previous)/1000),
            e.offered?(long long)((e.offered-e.submitted)/1000):-1LL,e.done?(long long)((e.done-e.submitted)/1000):-1LL);
    }
    return at;
}
// The display refresh tick (NativeLegacyDisplay, sheng-vsync): vsync messages sent, arms, idle stops, late ticks, starts, refresh
// properties reported at that rate, and the rate (as UniXNU-sheng's LegacyDisplayProbe.cpp counts them).
static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;
// Exported for the board panic summary (S5s): frames sent and the last rate.
volatile uint64_t native_legacy_vsync_sent;
volatile uint32_t native_legacy_vsync_hz;
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if(event<6)vsyncEvents[event]=vsyncEvents[event]+1;
    vsyncHz=hz;
    native_legacy_vsync_sent=vsyncEvents[1];
    native_legacy_vsync_hz=hz;
}
extern "C" unsigned native_legacy_prepare_report(char *out,unsigned cap) {
    return snprintf(out,cap,"prepare calls=%u failures=%u retried=%u max_attempts=%u waited_ms=%llu vsync hz=%u sent=%llu arms=%llu idle=%llu late=%llu start=%llu refresh=%llu",
        native_legacy_prepare_calls,native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts,
        (unsigned long long)(native_legacy_prepare_wait_us/1000),vsyncHz,(unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]);
}
void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *request,const void *surface) {
    if(accepted)native_legacy_swap_stage(0);
    if(accepted && native_legacy_first_swap_us==0)native_legacy_first_swap_us=probeNowUs();
    if(accepted)native_legacy_swap_accepted_count=native_legacy_swap_accepted_count+1;
    else {native_legacy_swap_rejected_count=native_legacy_swap_rejected_count+1;recordRejectedSwap(reason,request,surface);}
    native_legacy_swap_validation_calls=native_legacy_swap_validation_calls+1;
    native_legacy_swap_validation_result=accepted;native_legacy_swap_validation_reason=reason;
    native_legacy_swap_request=(uintptr_t)request;native_legacy_swap_surface=(uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted,reason,request,surface);
}
// Last accepted swap geometry for the Phase E4 Zoom audit: scaled/native
// counts, source full-frame rectangle (rect0), destination rectangle (rect1),
// destination size and the surface's width/height/stride. The request fields
// are the packed original layout decoded by native_legacy_request_geometry.
volatile uint32_t native_legacy_zoom_scaled,native_legacy_zoom_native;
volatile uint32_t native_legacy_zoom_rect[2][2],native_legacy_zoom_dest[2];
volatile uint64_t native_legacy_zoom_surface[3];   // width, height, stride
static void recordAcceptedGeometry(const void *request) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    OSObject *surface=nullptr;memcpy(&surface,bytes+2624,sizeof(surface));
    if(!surface)return;
    uint32_t source[4]={},destination[4]={},size[2]={};
    memcpy(source,bytes+17,sizeof(source));memcpy(destination,bytes+81,sizeof(destination));
    memcpy(size,bytes+816,sizeof(size));
    native_legacy_zoom_rect[0][0]=source[2];native_legacy_zoom_rect[0][1]=source[3];
    native_legacy_zoom_rect[1][0]=destination[2];native_legacy_zoom_rect[1][1]=destination[3];
    native_legacy_zoom_dest[0]=size[0];native_legacy_zoom_dest[1]=size[1];
    native_legacy_zoom_surface[0]=native_legacy_surface_width(surface);
    native_legacy_zoom_surface[1]=native_legacy_surface_height(surface);
    native_legacy_zoom_surface[2]=native_legacy_surface_stride(surface);
    if(source[2]==size[0] && source[3]==size[1])native_legacy_zoom_native=native_legacy_zoom_native+1;
    else native_legacy_zoom_scaled=native_legacy_zoom_scaled+1;
}
// Time of the pixel copy into the scanout buffer (counter ticks): swaps completed, last/maximum/sum, for the banner.
volatile uint64_t native_legacy_copy_n,native_legacy_copy_last,native_legacy_copy_max,native_legacy_copy_sum,native_legacy_copy_bytes_last,native_legacy_copy_bytes_sum;
void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes) {
    native_legacy_copy_bytes_last=bytes;native_legacy_copy_bytes_sum=native_legacy_copy_bytes_sum+bytes;
    native_legacy_copy_n=native_legacy_copy_n+1;native_legacy_copy_last=ticks;native_legacy_copy_sum=native_legacy_copy_sum+ticks;
    if(ticks>native_legacy_copy_max)native_legacy_copy_max=ticks;
}
__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status,const void *request,uint64_t bytes) {
    native_legacy_transfer_calls=native_legacy_transfer_calls+1;
    if(status==kIOReturnSuccess && bytes!=0 && native_legacy_first_retire_us==0)
        native_legacy_first_retire_us=probeNowUs();
    if(status==kIOReturnSuccess) {
        native_legacy_swap_stage(2);
        if(bytes)recordAcceptedGeometry(request);
    }
    native_legacy_transfer_status=status;native_legacy_transfer_request=(uintptr_t)request;native_legacy_transfer_bytes=bytes;
    if(status!=kIOReturnSuccess && boot_progress_stage) {
        char message[120];snprintf(message,sizeof(message),"DISPLAY COPY FAILED status=%08x prepare=%u tries=%u",
          (unsigned)status,native_legacy_prepare_reason,native_legacy_prepare_attempts);
        boot_progress_stage(message);
    }
}
// S5z20: called at each BadArgument copy/fill site with the exact arguments
// the helper used, before the source mapping is released. Only the first
// rejection is kept; later failures increment the count. The request's surface
// slot distinguishes a blank presentation from a real IOSurface copy.
__attribute__((noinline)) void native_legacy_transfer_failed(unsigned site,const void *request,
    const volatile void *destination,uint64_t destinationBytes,uint64_t destinationStride,
    const void *source,uint64_t sourceBytes,uint64_t sourceStride,
    uint32_t width,uint32_t height,unsigned reason) {
    uint32_t seen=__atomic_add_fetch(&native_legacy_failure_seen,1,__ATOMIC_RELAXED);
    native_legacy_failure_calls=seen;
    if(seen!=1)return;
    OSObject *surface=nullptr;
    if(request)memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+2624,sizeof(surface));
    native_legacy_failure_site=site;
    native_legacy_failure_uptime=probeNowUs()/1000;
    native_legacy_failure_request=(uintptr_t)request;
    native_legacy_failure_dst=(uintptr_t)destination;
    native_legacy_failure_dst_bytes=destinationBytes;
    native_legacy_failure_dst_stride=destinationStride;
    native_legacy_failure_src=(uintptr_t)source;
    native_legacy_failure_src_bytes=sourceBytes;
    native_legacy_failure_src_stride=sourceStride;
    native_legacy_failure_width=width;
    native_legacy_failure_height=height;
    native_legacy_failure_surface=surface?1:0;
    native_legacy_failure_reason=reason;
    __atomic_store_n(&native_legacy_failure_ready,1,__ATOMIC_RELEASE);
}
// Compact deadline form: site/uptime/calls/surface/reason/destinationStride/geometry.
extern "C" unsigned native_legacy_failure_detail(char *out,unsigned cap) {
    if(!out||!cap)return 0;
    if(!__atomic_load_n(&native_legacy_failure_ready,__ATOMIC_ACQUIRE))
        return (unsigned)snprintf(out,cap,"-");
    return (unsigned)snprintf(out,cap,"%u/%llu/%u/%u/%x/%llu/%ux%u",
        native_legacy_failure_site,(unsigned long long)native_legacy_failure_uptime,
        native_legacy_failure_calls,native_legacy_failure_surface,native_legacy_failure_reason,
        (unsigned long long)native_legacy_failure_dst_stride,
        native_legacy_failure_width,native_legacy_failure_height);
}
// Full guard form: the exact destination and source values of the failed call.
extern "C" unsigned native_legacy_failure_summary(char *out,unsigned cap) {
    if(!out||!cap)return 0;
    if(!__atomic_load_n(&native_legacy_failure_ready,__ATOMIC_ACQUIRE))
        return (unsigned)snprintf(out,cap,"gta4l s5z20: cf=none");
    return (unsigned)snprintf(out,cap,
        "gta4l s5z20: cf=%u/%llus/%u/%u r=%x d=%llx/%llu/%llu s=%llx/%llu/%llu %ux%u",
        native_legacy_failure_site,(unsigned long long)native_legacy_failure_uptime,
        native_legacy_failure_calls,native_legacy_failure_surface,native_legacy_failure_reason,
        (unsigned long long)native_legacy_failure_dst,(unsigned long long)native_legacy_failure_dst_bytes,
        (unsigned long long)native_legacy_failure_dst_stride,
        (unsigned long long)native_legacy_failure_src,(unsigned long long)native_legacy_failure_src_bytes,
        (unsigned long long)native_legacy_failure_src_stride,
        native_legacy_failure_width,native_legacy_failure_height);
}
bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter,display,memory,stride,width,height);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status=(uint32_t)status;native_legacy_gpu_fallbacks=native_legacy_gpu_fallbacks+1;
}
__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(display);
    uint64_t current=0,pending=0;uint32_t completed=0,presented=0,frames=0;
    memcpy(&current,bytes+5472,8);memcpy(&pending,bytes+5480,8);
    memcpy(&completed,bytes+5820,4);memcpy(&presented,bytes+5824,4);memcpy(&frames,bytes+252,4);
    native_legacy_retired_current=current;native_legacy_retired_pending=pending;
    native_legacy_retired_generation=completed;native_legacy_presented_generation=presented;native_legacy_retired_frames=frames;
    native_legacy_retirement_calls=native_legacy_retirement_calls+1;
}
// The display object's properties as they are now (the registration copy above predates setDisplayRefreshProperties and the rest): for the
// UFS log. Returns the bytes written (NUL-terminated).
extern "C" unsigned native_legacy_properties_now(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;
    IOService *display=reinterpret_cast<IOService *>(native_legacy_object);
    if(!display)return 0;
    OSSerialize *xml=OSSerialize::withCapacity(8192);
    unsigned size=0;
    if(xml && display->serializeProperties(xml)) {
        size=xml->getLength();if(size>=cap)size=cap-1;
        memcpy(out,xml->text(),size);out[size]=0;
    }
    OSSafeReleaseNULL(xml);
    return size;
}
void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls=native_legacy_registration_calls+1;
    OSSerialize *xml=OSSerialize::withCapacity(2048);
    if(xml && display->serializeProperties(xml)) {
        unsigned size=xml->getLength();if(size>=sizeof(native_legacy_properties))size=sizeof(native_legacy_properties)-1;
        memcpy(native_legacy_properties,xml->text(),size);native_legacy_properties[size]=0;native_legacy_properties_length=size;
    }
    OSSafeReleaseNULL(xml);
}
// The open attempt and its returned status are recorded independently of the
// interposed client so a failed open (for example, a refused user client) is
// visible instead of disappearing behind the successful-client table.
enum {kOpenRecords=8};
struct PendingOpen {void *thread;int pid;uint32_t type;char name[16];};
struct OpenRecord {int pid;uint32_t type;int status;char name[16];char cls[24];};
static PendingOpen pendingOpens[kOpenRecords];
static OpenRecord openRecords[kOpenRecords];
static OpenRecord lastOpenFailure;
static bool lastOpenFailureValid;
static uint32_t pendingOpenNext,openAttempts,openFailures;
volatile uint32_t native_legacy_power_calls,native_legacy_power_ordinal;
volatile uint32_t native_legacy_block_calls,native_legacy_block_scalar_count,native_legacy_block_out_size;
volatile uint64_t native_legacy_block_key,native_legacy_block_index;
static uint32_t recordOverflow(uint32_t total,uint32_t kept) {return total>kept?total-kept:0;}
void native_legacy_client_enter(task_t task,uint32_t type) {
    native_legacy_client_calls=native_legacy_client_calls+1;native_legacy_client_task=(uintptr_t)task;
    proc_t proc=task?(proc_t)get_bsdtask_info(task):nullptr;
    int pid=proc?proc_pid(proc):0;
    const char *name=proc?proc_best_name(proc):nullptr;
    native_legacy_client_type=type;native_legacy_client_pid=pid;
    PendingOpen &pending=pendingOpens[pendingOpenNext++%kOpenRecords];
    pending.thread=current_thread();pending.pid=pid;pending.type=type;
    if(name)strlcpy(pending.name,name,sizeof(pending.name));else pending.name[0]=0;
}
// Every framebuffer user client seen (object, pid), with what it does: the original client's vtable is copied and two entries (externalMethod, slot 168,
// and registerNotificationPort(port,type,refCon), slot 175) are pointed at wrappers that count and forward to the original function. The original code
// is not touched; only this object's vptr names the copy. XNU's ARM64 vptr points at slot 0 (the original code dispatches with ldr x8,[vptr,#slot*8]).
enum {kSeenClients=8,kSelectors=96,kRegEvents=8,kVtableSlots=256};
struct ClientStat {
    uintptr_t object;int pid;uint32_t type;char name[16];uint32_t calls,fails;
    uint32_t selector_calls[kSelectors],selector_fails[kSelectors],selector_status[kSelectors];
    uint32_t first_fail_selector,first_fail_status,selector_overflow;
    uint32_t last_fail_selector,last_fail_status;
    uint32_t selector_entered[kSelectors],selector_returned[kSelectors];
    uint32_t reg_overflow;
    unsigned regs;struct {uint32_t type;uint64_t port;uint32_t ref,status;} reg[kRegEvents];
    uint64_t sel6_first[3],sel6_last[3];uint32_t sel6_distinct;uint64_t sel6_seen[8][3];uint32_t sel6_calls[8],sel6_fails[8],sel6_status[8];
    uint32_t seq_count;struct {uint32_t a,b,c,status,done,presented;} seq[24];
    uintptr_t original_external,original_register;
};
// The compiler-qualified native IOUserClient base has 186 slots and the two
// wrapped entries are 168 (externalMethod) and 175
// (registerNotificationPort). 256 is a conservative copy bound that covers
// every qualified slot; the copy reads within __DATA_CONST.
static ClientStat seenClients[kSeenClients];static unsigned seenClientCount;
static IOLock *clientLock;
typedef IOReturn (*ExternalFn)(IOUserClient *,uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
typedef IOReturn (*RegisterFn)(IOUserClient *,mach_port_t,UInt32,UInt32);
static ClientStat *statFor(IOUserClient *client) {
    const unsigned count=__atomic_load_n(&seenClientCount,__ATOMIC_ACQUIRE);
    for(unsigned i=0;i<count;++i)if(seenClients[i].object==(uintptr_t)client)return &seenClients[i];
    return nullptr;
}
static IOReturn wrappedExternal(IOUserClient *client,uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *dispatch,OSObject *target,void *ref) {
    ClientStat *stat=statFor(client);
    if(stat && selector<kSelectors)stat->selector_entered[selector]=stat->selector_entered[selector]+1;
    if(selector==12 && args && args->scalarInput && args->scalarInputCount>=1) {
        native_legacy_power_calls=native_legacy_power_calls+1;native_legacy_power_ordinal=(uint32_t)args->scalarInput[0];
    }
    if(selector==79 && args && args->scalarInput && args->scalarInputCount>=2) {
        native_legacy_block_calls=native_legacy_block_calls+1;native_legacy_block_key=args->scalarInput[0];
        native_legacy_block_index=args->scalarInput[1];native_legacy_block_scalar_count=args->scalarInputCount;
        native_legacy_block_out_size=args->structureOutputSize;
    }
    IOReturn status=stat?reinterpret_cast<ExternalFn>(stat->original_external)(client,selector,args,dispatch,target,ref):kIOReturnNotAttached;
    // Selector 12 is RequestPowerChange (uint32_t value: 0 off, nonzero on).
    // The framebuffer has no panel switch of its own, so the DCS sleep/wake is
    // issued here after the original call. It is idempotent and shares the
    // backlight service's state.
    if(panelPowerHook && selector==12 && args && args->scalarInput && args->scalarInputCount>=1) {
        if((uint32_t)args->scalarInput[0]==0)gta4l_dsi_panel_sleep();
        else gta4l_dsi_panel_wake();
    }
    if(stat) {
        if(selector<kSelectors)stat->selector_returned[selector]=stat->selector_returned[selector]+1;
        if(selector==6 && args && args->scalarInput && args->scalarInputCount>=3) {
            const uint64_t *in=args->scalarInput;
            if(!stat->sel6_distinct && !stat->sel6_first[0] && !stat->sel6_first[1])memcpy(stat->sel6_first,in,sizeof stat->sel6_first);
            memcpy(stat->sel6_last,in,sizeof stat->sel6_last);
            int at=-1;
            for(unsigned k=0;k<stat->sel6_distinct && k<8;++k)if(!memcmp(stat->sel6_seen[k],in,24))at=(int)k;
            if(at<0 && stat->sel6_distinct<8){at=(int)stat->sel6_distinct++;memcpy(stat->sel6_seen[at],in,24);}
            if(stat->seq_count<24){
                auto &e=stat->seq[stat->seq_count++];e.a=(uint32_t)in[0];e.b=(uint32_t)in[1];e.c=(uint32_t)in[2];e.status=(uint32_t)status;
                const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
                e.done=e.presented=0;if(object){memcpy(&e.done,object+5820,4);memcpy(&e.presented,object+5824,4);}
            }
            if(at>=0){++stat->sel6_calls[at];if(status)++stat->sel6_fails[at];stat->sel6_status[at]=(uint32_t)status;}
        }
        ++stat->calls;if(status)++stat->fails;
        if(selector<kSelectors){++stat->selector_calls[selector];if(status)++stat->selector_fails[selector];stat->selector_status[selector]=(uint32_t)status;}
        else ++stat->selector_overflow;
        if(status){stat->last_fail_selector=selector;stat->last_fail_status=(uint32_t)status;
            if(stat->first_fail_selector==UINT32_MAX){stat->first_fail_selector=selector;stat->first_fail_status=(uint32_t)status;}}
    }
    return status;
}
static IOReturn wrappedRegister(IOUserClient *client,mach_port_t port,UInt32 type,UInt32 refCon) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<RegisterFn>(stat->original_register)(client,port,type,refCon):kIOReturnNotAttached;
    if(stat) {
        if(stat->regs<kRegEvents){auto &e=stat->reg[stat->regs++];e.type=type;e.port=(uint64_t)(uintptr_t)port;e.ref=refCon;e.status=(uint32_t)status;}
        else stat->reg_overflow=stat->reg_overflow+1;
    }
    return status;
}
static void interpose(IOUserClient *client,int pid,uint32_t type,const char *name) {
    if(!clientLock || !client)return;
    uintptr_t *vtable=*reinterpret_cast<uintptr_t **>(client);
    if(!vtable || !vtable[168] || !vtable[175])return;
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kVtableSlots*sizeof(uintptr_t)));
    if(!copy)return;
    const uintptr_t originalExternal=vtable[168],originalRegister=vtable[175];
    memcpy(copy,vtable,kVtableSlots*sizeof(uintptr_t));
    copy[168]=(uintptr_t)&wrappedExternal;copy[175]=(uintptr_t)&wrappedRegister;
    IOLockLock(clientLock);
    // The published entries are append-only: a slot is fully initialised
    // before the release increment of seenClientCount exposes it, and no
    // slot is ever reused for another object. Readers acquire the count.
    unsigned count=seenClientCount;
    for(unsigned i=0;i<count;++i)if(seenClients[i].object==(uintptr_t)client) {
        IOLockUnlock(clientLock);IOFree(copy,kVtableSlots*sizeof(uintptr_t));return;
    }
    if(count>=kSeenClients) {
        IOLockUnlock(clientLock);IOFree(copy,kVtableSlots*sizeof(uintptr_t));return;
    }
    ClientStat &stat=seenClients[count];
    memset(&stat,0,sizeof stat);
    stat.object=(uintptr_t)client;stat.pid=pid;stat.type=type;
    if(name)strlcpy(stat.name,name,sizeof(stat.name));
    stat.first_fail_selector=UINT32_MAX;stat.first_fail_status=0;
    stat.last_fail_selector=UINT32_MAX;stat.last_fail_status=0;
    stat.original_external=originalExternal;stat.original_register=originalRegister;
    __atomic_store_n(&seenClientCount,count+1,__ATOMIC_RELEASE);
    IOLockUnlock(clientLock);
    // Publish the stat entry before the vptr so the first wrapped call finds
    // its record; the client is not handed back to userland until this
    // returns.
    *reinterpret_cast<uintptr_t **>(client)=copy;
}
// The display object's state words the original wait selector tests (offsets 5832..5864, as dwords), for the log.
extern "C" unsigned native_legacy_state_words(char *out,unsigned cap) {
    out[0]=0;
    const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
    if(!object)return 0;
    unsigned at=snprintf(out,cap,"d+5808:");
    for(unsigned o=5808;o<5872 && at+16<cap;o+=4){uint32_t v;memcpy(&v,object+o,4);at+=snprintf(out+at,cap-at," %x",v);}
    return at;
}
// Bounded panic-time display/client summary.  It reads the same immutable
// counters as native_legacy_clients_dump but never walks the vtable or calls
// back into the original code.  Raw object pointers are deliberately omitted:
// the pid/name/type and selector result are the actionable fields.
static unsigned diagAppendf(char *out,unsigned cap,unsigned at,const char *format,...)
    __attribute__((format(printf,4,5)));
static unsigned diagAppendf(char *out,unsigned cap,unsigned at,const char *format,...) {
    va_list arguments;int written;
    if(at>=cap)return cap;
    va_start(arguments,format);
    written=vsnprintf(out+at,cap-at,format,arguments);
    va_end(arguments);
    if(written<0)return cap;
    if((unsigned)written>=cap-at)return cap;
    return at+(unsigned)written;
}
static unsigned diagCount(uint32_t value) { return value>999?999:value; }
static unsigned diagStatus(uint32_t value) { return (unsigned)value & 0xfffu; }
static bool clientBetter(const ClientStat *a,const ClientStat *b) {
    bool af=a->fails!=0,bf=b->fails!=0;
    if(af!=bf)return af;
    if(a->fails!=b->fails)return a->fails>b->fails;
    return a->calls>b->calls;
}
static void selectorTotals(uint32_t selector,uint32_t &calls,uint32_t &errors,uint32_t &inflight) {
    calls=0;errors=0;inflight=0;
    const unsigned count=__atomic_load_n(&seenClientCount,__ATOMIC_ACQUIRE);
    for(unsigned i=0;i<count;++i) {
        const ClientStat *client=&seenClients[i];
        calls+=client->selector_calls[selector];errors+=client->selector_fails[selector];
        uint32_t entered=client->selector_entered[selector],returned=client->selector_returned[selector];
        if(entered>returned)inflight+=entered-returned;
    }
}
extern "C" unsigned native_legacy_diagnostics(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;unsigned at=0;
    const unsigned clients=__atomic_load_n(&seenClientCount,__ATOMIC_ACQUIRE);
    at=diagAppendf(out,cap,at,"%u/%d/%u/%u/%u/%u/%u %ux%u s%d/%u sw=%u/%u/%u p%u/%u w%u/%u/%u f%u v%llu/%u/%llu/%llu/%llu/%llu/%llu",
        native_legacy_stage,native_legacy_meta_status,native_legacy_init_result,native_legacy_start_result,
        native_legacy_probe_match,native_legacy_dt_attached,native_legacy_released,
        native_legacy_gop_width,native_legacy_gop_height,native_legacy_surface_status,native_legacy_surface_found,
        native_legacy_surface_wait_ms,native_legacy_ram_ready_before,native_legacy_ram_ready_after,
        native_legacy_prepare_calls,native_legacy_prepare_failures,
        native_legacy_swap_validation_calls,native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,
        native_legacy_frame_count,(unsigned long long)native_legacy_vsync_sent,native_legacy_vsync_hz,
        (unsigned long long)vsyncEvents[0],(unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],
        (unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]);
    if(native_legacy_zoom_scaled||native_legacy_zoom_native)
        at=diagAppendf(out,cap,at," z=%u/%u:%ux%u/%ux%u/%ux%u/%u",
            native_legacy_zoom_scaled,native_legacy_zoom_native,
            native_legacy_zoom_rect[0][0],native_legacy_zoom_rect[0][1],
            native_legacy_zoom_rect[1][0],native_legacy_zoom_rect[1][1],
            native_legacy_zoom_dest[0],native_legacy_zoom_dest[1],
            (unsigned)(native_legacy_zoom_surface[2]/4));
    if(native_legacy_transfer_bytes||native_legacy_retirement_calls)
        at=diagAppendf(out,cap,at," x%x/%llu/%u",(unsigned)native_legacy_transfer_status,
            (unsigned long long)native_legacy_transfer_bytes,native_legacy_retirement_calls);
    at=diagAppendf(out,cap,at," c=%u/%u n=%u",diagCount(openAttempts),diagCount(openFailures),clients);
    // CPU copy timing in microseconds: frames, last, maximum, mean. The raw
    // counter is cntpct_el0; cntfrq_el0 converts it at panic time.
    if(native_legacy_copy_n) {
        uint64_t freq=0;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(freq));
        const uint64_t n=native_legacy_copy_n,last=native_legacy_copy_last,max=native_legacy_copy_max,sum=native_legacy_copy_sum;
        const uint64_t lastUs=freq?last*1000000/freq:0,maxUs=freq?max*1000000/freq:0,meanUs=(freq&&n)?(sum/n)*1000000/freq:0;
        at=diagAppendf(out,cap,at," cp=%llu/%llu/%llu/%llu",(unsigned long long)n,
            (unsigned long long)lastUs,(unsigned long long)maxUs,(unsigned long long)meanUs);
    }
    if(clients) {
        unsigned order[kSeenClients];
        for(unsigned i=0;i<clients;++i)order[i]=i;
        for(unsigned i=1;i<clients;++i){unsigned key=order[i],j=i;
            while(j&&clientBetter(&seenClients[key],&seenClients[order[j-1]])){order[j]=order[j-1];--j;}
            order[j]=key;}
        unsigned shown=0;
        for(unsigned i=0;i<clients && shown<4;++i) {
            const ClientStat *client=&seenClients[order[i]];
            if(!client->calls&&!client->fails)continue;
            at=diagAppendf(out,cap,at," C%d:%.8s:%u:%u/%u",client->pid,client->name[0]?client->name:"?",
                client->type,diagCount(client->calls),diagCount(client->fails));
            if(client->first_fail_selector!=UINT32_MAX)
                at=diagAppendf(out,cap,at," F%u/%03x",client->first_fail_selector,diagStatus(client->first_fail_status));
            if(client->last_fail_selector!=UINT32_MAX)
                at=diagAppendf(out,cap,at," L%u/%03x",client->last_fail_selector,diagStatus(client->last_fail_status));
            ++shown;
        }
        if(clients>shown)at=diagAppendf(out,cap,at," +%u",clients-shown);
    } else {
        at=diagAppendf(out,cap,at," no-client");
    }
    // Always name the swap-critical selectors, including zero counts, then
    // spend the remaining room on failures before successes.  Omitted active
    // selectors are counted; they are never silently dropped.
    struct SelectorSummary {uint32_t selector,calls,errors,inflight;};
    static const uint32_t guaranteed[]={4,5,6,72};
    SelectorSummary failures[8],successes[2];
    unsigned failureCount=0,successCount=0,otherActive=0;
    at=diagAppendf(out,cap,at," h=");
    for(unsigned i=0;i<sizeof(guaranteed)/sizeof(guaranteed[0]);++i) {
        uint32_t calls,errors,inflight;selectorTotals(guaranteed[i],calls,errors,inflight);
        at=diagAppendf(out,cap,at,"%s%u:%u/%u",i?",":"",guaranteed[i],
            diagCount(calls),diagCount(errors));
    }
    for(uint32_t selector=0;selector<kSelectors;++selector) {
        bool isGuaranteed=false;
        for(unsigned i=0;i<sizeof(guaranteed)/sizeof(guaranteed[0]);++i)
            if(guaranteed[i]==selector)isGuaranteed=true;
        if(isGuaranteed)continue;
        uint32_t calls,errors,inflight;selectorTotals(selector,calls,errors,inflight);
        if(!calls && !errors && !inflight)continue;
        ++otherActive;
        SelectorSummary candidate={selector,calls,errors,inflight};
        if(errors) {
            unsigned atSlot=0;
            while(atSlot<failureCount && (failures[atSlot].errors>errors ||
                (failures[atSlot].errors==errors && failures[atSlot].calls>=calls)))++atSlot;
            if(atSlot<sizeof(failures)/sizeof(failures[0])) {
                unsigned last=failureCount<sizeof(failures)/sizeof(failures[0])?failureCount:sizeof(failures)/sizeof(failures[0])-1;
                for(unsigned j=last;j>atSlot;--j)failures[j]=failures[j-1];
                failures[atSlot]=candidate;
                if(failureCount<sizeof(failures)/sizeof(failures[0]))++failureCount;
            }
        } else {
            unsigned atSlot=0;
            while(atSlot<successCount && successes[atSlot].calls>=calls)++atSlot;
            if(atSlot<sizeof(successes)/sizeof(successes[0])) {
                unsigned last=successCount<sizeof(successes)/sizeof(successes[0])?successCount:sizeof(successes)/sizeof(successes[0])-1;
                for(unsigned j=last;j>atSlot;--j)successes[j]=successes[j-1];
                successes[atSlot]=candidate;
                if(successCount<sizeof(successes)/sizeof(successes[0]))++successCount;
            }
        }
    }
    for(unsigned i=0;i<failureCount;++i)
        at=diagAppendf(out,cap,at,",%u:%u/%u",failures[i].selector,
            diagCount(failures[i].calls),diagCount(failures[i].errors));
    for(unsigned i=0;i<successCount;++i)
        at=diagAppendf(out,cap,at,",%u:%u/%u",successes[i].selector,
            diagCount(successes[i].calls),diagCount(successes[i].errors));
    unsigned printedOther=failureCount+successCount;
    if(otherActive>printedOther)at=diagAppendf(out,cap,at,"+%u",otherActive-printedOther);
    uint32_t selectorOverflow=0;
    for(unsigned i=0;i<clients;++i)selectorOverflow+=seenClients[i].selector_overflow;
    if(selectorOverflow)at=diagAppendf(out,cap,at," ov=%u",diagCount(selectorOverflow));
    if(lastOpenFailureValid)at=diagAppendf(out,cap,at," fo=%d:%.8s:%u:%03x",lastOpenFailure.pid,
        lastOpenFailure.name[0]?lastOpenFailure.name:"?",lastOpenFailure.type,diagStatus((uint32_t)lastOpenFailure.status));
    if(openAttempts>kOpenRecords)at=diagAppendf(out,cap,at," oo=%u",diagCount(recordOverflow(openAttempts,kOpenRecords)));
    return at;
}
extern "C" unsigned native_legacy_clients_dump(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    const unsigned count=__atomic_load_n(&seenClientCount,__ATOMIC_ACQUIRE);
    for(unsigned c=0;c<count && at+120<cap;++c) {
        const ClientStat &s=seenClients[c];
        at+=snprintf(out+at,cap-at,"C%u pid=%d calls=%u fails=%u regs=%u",c,s.pid,s.calls,s.fails,s.regs);
        for(unsigned r=0;r<s.regs && r<kRegEvents && at+60<cap;++r)
            at+=snprintf(out+at,cap-at," reg(t%u,p%llx,r%x)=%x",s.reg[r].type,(unsigned long long)s.reg[r].port,s.reg[r].ref,s.reg[r].status);
        at+=snprintf(out+at,cap-at,"\n");
        for(unsigned k=0;k<s.sel6_distinct && k<8 && at+100<cap;++k)
            at+=snprintf(out+at,cap-at,"  sel6 args %llx %llx %llx: %u calls %u fails last %x\n",(unsigned long long)s.sel6_seen[k][0],(unsigned long long)s.sel6_seen[k][1],(unsigned long long)s.sel6_seen[k][2],s.sel6_calls[k],s.sel6_fails[k],s.sel6_status[k]);
        for(unsigned k=0;k<s.seq_count && at+90<cap;++k)
            at+=snprintf(out+at,cap-at,"  s6#%u %x %x %x -> %x [5820]=%x [5824]=%x\n",k,s.seq[k].a,s.seq[k].b,s.seq[k].c,s.seq[k].status,s.seq[k].done,s.seq[k].presented);
        unsigned n=0;
        for(unsigned sel=0;sel<kSelectors && at+40<cap;++sel) {
            if(!s.selector_calls[sel])continue;
            if(!n)at+=snprintf(out+at,cap-at,"  sel");
            at+=snprintf(out+at,cap-at," %u:%u/%u/%x",sel,s.selector_calls[sel],s.selector_fails[sel],s.selector_status[sel]);
            if(++n%6==0)at+=snprintf(out+at,cap-at,"\n  sel");
        }
        if(n)at+=snprintf(out+at,cap-at,"\n");
    }
    return at;
}
void native_legacy_client_observed(IOReturn status,IOUserClient *client) {
    void *thread=current_thread();PendingOpen *pending=nullptr;
    for(unsigned i=0;i<kOpenRecords;++i)if(pendingOpens[i].thread==thread){pending=&pendingOpens[i];break;}
    int pid=pending?pending->pid:native_legacy_client_pid;
    uint32_t type=pending?pending->type:native_legacy_client_type;
    char name[16];name[0]=0;if(pending)strlcpy(name,pending->name,sizeof(name));
    if(pending)pending->thread=nullptr;
    OpenRecord &record=openRecords[openAttempts%kOpenRecords];
    record.pid=pid;record.type=type;record.status=(int)status;strlcpy(record.name,name,sizeof(record.name));
    record.cls[0]=0;
    if(client){const OSMetaClass *meta=client->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;if(cls)strlcpy(record.cls,cls,sizeof(record.cls));}
    ++openAttempts;
    if(status){++openFailures;lastOpenFailure=record;lastOpenFailureValid=true;}
    if(client && !status)interpose(client,pid,type,name);
    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;
    if(client)strlcpy(native_legacy_client_class,client->getMetaClass()->getClassName(),sizeof(native_legacy_client_class));
    native_legacy_client_checkpoint();
}
__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object,IOMemoryMap *mapping,uint32_t width,uint32_t height) {
    if((uintptr_t)object!=native_legacy_object)panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map=(uintptr_t)mapping;native_legacy_gop_virtual=mapping->getVirtualAddress();
    native_legacy_gop_physical=mapping->getPhysicalAddress();native_legacy_gop_bytes=mapping->getLength();
    native_legacy_gop_width=width;native_legacy_gop_height=height;
    if(boot_progress_pulse_anchor && !diagnosticAnchorMapping) {
        PE_Video anchorVideo={};
        if(!PE_current_console(&anchorVideo) && anchorVideo.v_depth==32 &&
           anchorVideo.v_rowBytes<=65536 &&
           anchorVideo.v_width==width && anchorVideo.v_height==height &&
           anchorVideo.v_baseAddr==mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if(boot_progress_pulse_anchor(mapping->getVirtualAddress(),mapping->getLength(),width,height,
                (unsigned)anchorVideo.v_rowBytes))diagnosticAnchorMapping=mapping;
            else mapping->release();
        }
    }
    native_legacy_gop_mapping_checkpoint();
    unsigned enabled=0;PE_parse_boot_argn("offline-legacy-unit-scale",&enabled,sizeof(enabled));
    if(!enabled)return true;
    native_legacy_unit_scale_calls=native_legacy_unit_scale_calls+1;native_legacy_unit_scale_status=1;
    unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    PE_Video video={};
    // The value is the UI scale: logical points = actual scanout pixels / scale (1..3). It changes
    // only the published display-scale; the scanout copy still moves one actual pixel per pixel.
    if(enabled<1 || enabled>3 || phase!=4 || unitScaleChosen || PE_current_console(&video) ||
       video.v_width!=width || video.v_height!=height || video.v_rotate ||
       mapping->getPhysicalAddress()!=video.v_baseAddr)return false;
    // Explicit offline UI policy: `enabled` actual GOP scanout pixels per logical
    // point in each direction (1 = native pixels). This is not physical pixel density,
    // panel timing, an Apple device identity or a synthesized mode list.
    unitScaleChosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(!unitScaleChosen || !publishOrMatchWord(unitScaleChosen,"display-scale",enabled,unitScaleAdded) ||
       !publishOrMatchWord(unitScaleChosen,"display-rotation",video.v_rotate,unitRotationAdded)) {
        finishUnitScalePolicy(false);return false;
    }
    OSData *scale=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-scale"));
    OSData *rotation=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale=0,actualRotation=0;
    if(!scale || !rotation || scale->getLength()!=4 || rotation->getLength()!=4) {
        finishUnitScalePolicy(false);return false;
    }
    memcpy(&actualScale,scale->getBytesNoCopy(),4);memcpy(&actualRotation,rotation->getBytesNoCopy(),4);
    native_legacy_chosen_scale=actualScale;native_legacy_chosen_rotation=actualRotation;
    native_legacy_unit_scale_status=actualScale==enabled && actualRotation==video.v_rotate?0:2;
    if(native_legacy_unit_scale_status){finishUnitScalePolicy(false);return false;}
    return true;
}
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    char failure[192];
    char probe[384]="-";
    char s26[256]="-";
    native_legacy_failure_summary(failure,sizeof failure);
    // S5z22: the deadline probe line also lands here, so a slot-345 stop
    // still carries the lsd save diagnostics.
    { extern void gta4l_s5z22_probe_line(char *,size_t) __attribute__((weak_import));
      if(gta4l_s5z22_probe_line!=0)gta4l_s5z22_probe_line(probe,sizeof probe); }
    { if(gta4l_s5z26_probe_line!=0)gta4l_s5z26_probe_line(s26,sizeof s26); }
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u\n%s\n%s\n%s",
      slot,(uint64_t)(uintptr_t)caller,native_legacy_stage,native_legacy_pm_stage,
      native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      (unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,native_legacy_retirement_calls,
      native_legacy_prepare_reason,native_legacy_prepare_attempts,failure,probe,s26);
}
void native_legacy_display_probe(void);
void native_legacy_display_probe(void) {
    unsigned panelPower=0;
    PE_parse_boot_argn("gta4l-panel-power",&panelPower,sizeof(panelPower));
    panelPowerHook=panelPower==1;
    // The key-store gate is independent of the display stage and has its own
    // one-shot guard.  It is inert unless its complete ephemeral-only boot
    // contract is present.
    native_keyevents_probe();
    // The registration path and optional original-userclient inspection both
    // reach this boot-thread entry. Run class constructors only once; a second
    // postModLoad would attempt to register the same metaclasses again.
    if(native_legacy_stage)return;
    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle){native_legacy_display_checkpoint();return;}
    native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);
    if(native_legacy_meta_status){native_legacy_display_checkpoint();return;}
    PE_Video video={};native_legacy_stage=2;
    if(PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth!=32
        || video.v_rotate || video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4
        || video.v_rowBytes>UINT64_MAX/video.v_height){native_legacy_display_checkpoint();return;}
    IOService *display=native_legacy_display_allocate();native_legacy_object=(uintptr_t)display;
    if(!display){native_legacy_display_checkpoint();return;}
    native_legacy_object_size=display->getMetaClass()->getClassSize();
    native_legacy_parent_match=(display->metaCast("IOMobileFramebufferLegacy") && display->metaCast("IOMobileFramebuffer") && display->metaCast("IOService"));
    native_legacy_stage=3;native_legacy_init_result=display->init();
    unsigned phase=1;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    if(native_legacy_init_result && (phase==2 || phase==3 || phase==4)) {
        // IOSurface matches the real IOBSD resource, published by bsd_autoconf.
        // Retain this actual object until that normal lifecycle boundary.
        pendingLegacyDisplay=display;return;
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
void native_legacy_display_late_probe(void);
// gta4l S5s: no key store, HID, touch, GPU or USB-log probe is part of this
// archive. The late probe starts only the original display lifecycle below.
void native_legacy_display_late_probe(void) {
    IOService *display=pendingLegacyDisplay;if(!display)return;pendingLegacyDisplay=nullptr;
    // Serialise accepted-swap table publication. If the allocation fails,
    // interpose() leaves clients unwrapped; the display itself is unaffected.
    if(!clientLock)clientLock=IOLockAlloc();
    native_legacy_surface_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching=IOService::nameMatching("IOCoreSurfaceRoot");
    // S5z24: the 1 GiB seed makes NativeRamBlock hash every logical page
    // before it is ready.  On the single boot CPU that can outlast the old
    // five-second wait, so keep a bounded wait long enough for the service
    // and record how long it took plus RamBlock's state at both ends.
    uint64_t waitStart=probeNowUs();
    native_legacy_ram_ready_before=(&native_ram_block_ready)?native_ram_block_ready:0;
    IOService *surface=matching?IOService::waitForMatchingService(matching,60000000000ULL):nullptr;
    native_legacy_surface_wait_ms=(uint32_t)((probeNowUs()-waitStart)/1000);
    native_legacy_ram_ready_after=(&native_ram_block_ready)?native_ram_block_ready:0;
    native_legacy_surface_found=surface!=nullptr;OSSafeReleaseNULL(surface);OSSafeReleaseNULL(matching);
    PE_Video video={};
    if(!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video)
        && video.v_baseAddr && video.v_width && video.v_height && video.v_depth==32
        && !video.v_rotate && video.v_width<=16384 && video.v_height<=16384
        && video.v_rowBytes>=video.v_width*4 && video.v_rowBytes<=UINT64_MAX/video.v_height) {
        native_legacy_video_base=video.v_baseAddr;native_legacy_video_bytes=video.v_rowBytes*video.v_height;
        // A real firmware framebuffer resource, with addresses and extent
        // obtained from the actual GOP handoff. It has no invented compatible,
        // display list, panel timing, GPU/fence completion or vendor registers.
        native_legacy_stage=4;IOPlatformDevice *nub=new IOPlatformDevice;
        native_legacy_nub=(uintptr_t)nub;bool nubAttached=false,nubStarted=false,attached=false,started=false;
        IORegistryEntry *displayTreeParent=nullptr;bool dtAttached=false;
        IOService *parent=IOService::getResourceService();
        IODeviceMemory *memory=IODeviceMemory::withRange(video.v_baseAddr,video.v_rowBytes*video.v_height);
        OSArray *ranges=OSArray::withCapacity(1);
        if(nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);nub->setDeviceMemory(ranges);nub->setName("NativeGOPFramebuffer");
            nubAttached=nub->attach(parent);if(nubAttached)nubStarted=nub->start(parent);
            if(nubStarted) {
                unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
                if(phase==4) {
                    // This is the actually implemented GOP display subsystem,
                    // attached to its real IOPlatformDevice memory resource.
                    // No Apple/vendor compatible or panel timing is supplied.
                    displayTreeParent=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
                    const char type[]="display-subsystem";OSData *data=OSData::withBytes(type,sizeof(type));
                    if(displayTreeParent && data && nub->setProperty("device_type",data)) {
                        nub->setName("gop-display",gIODTPlane);dtAttached=nub->attachToParent(displayTreeParent,gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);native_legacy_dt_attached=dtAttached;
                }
                if(phase==3) {
                    IOService *presenter=native_gop_presenter_create();bool presenterAttached=false;
                    if(presenter && presenter->init() && (presenterAttached=presenter->attach(nub)) && presenter->start(nub)) {
                        // Explicit own transport service only. The incomplete
                        // original framebuffer backend is never published.
                        activeGOPPresenter=presenter;activeGOPNub=nub;nub=nullptr;nubAttached=false;nubStarted=false;
                    } else {if(presenterAttached)presenter->detach(nub);OSSafeReleaseNULL(presenter);}
                } else {
                    SInt32 score=0;native_legacy_probe_match=(phase!=4 || dtAttached) && display->probe(nub,&score)==display;
                    if(native_legacy_probe_match)attached=display->attach(nub);
                    if(attached){native_legacy_stage=5;started=display->start(nub);native_legacy_start_result=started;}
                    if(started && phase==4) {
                        activeLegacyDisplay=display;activeGOPNub=nub;native_legacy_stage=10;
                        {
                            unsigned gpu=0;PE_parse_boot_argn("sheng-fb-gpu",&gpu,sizeof gpu);
                            if(gpu==1) {
                                IOService *handoff=native_gop_presenter_create();
                                // Not a child of the display subsystem's node: the original display code enumerates that node's children (int-075/077:
                                // SpringBoard found no display and crashed with the presenter attached there, registered or not).
                                IOService *home=IOService::getResourceService();
                                bool handoffAttached=false;
                                if(handoff && home)native_gop_presenter_set_source(handoff,nub);
                                if(handoff && home && handoff->init() && (handoffAttached=handoff->attach(home)) && handoff->start(home))gpuHandoffPresenter=handoff;
                                else {if(handoffAttached)handoff->detach(home);OSSafeReleaseNULL(handoff);}
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        // The nub retains both objects; release the probe's
                        // local references like the failure path does.
                        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);
                        native_legacy_display_checkpoint();return;
                    }
                }
            }
        }
        native_legacy_stage=6;finishUnitScalePolicy(false);
        if(started)display->stop(nub);if(attached)display->detach(nub);
        if(dtAttached)nub->detachFromParent(displayTreeParent,gIODTPlane);
        if(nubStarted)nub->stop(parent);if(nubAttached)nub->detach(parent);
        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
}
