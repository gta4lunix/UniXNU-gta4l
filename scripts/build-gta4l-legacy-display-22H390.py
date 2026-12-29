#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the 22H390 Legacy framebuffer archive from the derived fixture.

The 21H461 port and sheng's 26/27 port both keep the original class as the
base: its vtable, meta class and constructor are bound to the kernel's own
addresses, and the board supplies a concrete subclass. That is what makes the
service visible to clients, which find a framebuffer by class name.

So this generator emits:

* ``OriginalLegacyFramebufferABI.h``: the abstract ``IOMobileFramebufferLegacy``
  with the original 368-slot virtual order (168 ``IOService`` slots plus 200).
* ``original-bindings.S``: the original vtable, ``gMetaClass`` and constructor,
  the original methods the backend calls, and one alias per ``opaqueN`` slot
  pointing at that slot's original method.
* ``LegacyDisplay.cpp``: the concrete ``Gta4lLegacyDisplay`` subclass, deriving
  from the bound class, with the board's ``startHardware``, the power-state
  announcement, the validated swap path into the GOP range and the abstract
  client leaves.

``scripts/derive-gta4l-legacy-display-abi.py`` produces the fixture. Static
only: no device access, no instruction patching.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

INSTANCE_SIZE = 0x19c0
BASE_SLOTS = 168
CLASS = 'IOMobileFramebufferLegacy'
CONCRETE = 'Gta4lLegacyDisplay'

# The original class's own bindings.  The vtable symbol includes the 16-byte
# header that the compiler emits before the first entry.
ZTV_OFFSET = 16
# Mangled names of the base class's own IOService overrides, which the derived
# vtable references by name. Each is bound to its slot's original method.
NAMED = {
    '4freeEv': 14,
    '4initEP12OSDictionary': 21,
    '13setPropertiesEP8OSObject': 44,
    '18systemWillShutdownEj': 79,
    '5probeEP9IOServicePi': 85,
    '5startEP9IOService': 86,
    '4stopEP9IOService': 87,
    '13newUserClientEP4taskPvjPP12IOUserClient': 141,
    '13setPowerStateEmP9IOService': 155,
}
CONST_NAMED = {'11getWorkLoopEv': 111}
METACLASS = 0xfffffff006bbe580      # returned by the class's gMetaClass accessor
CONSTRUCTOR = 0xfffffff004c1c034    # base constructor that installs the vtable

# The class's own overrides of IOService slots, with the vtable slot each one
# occupies in this kernel (compiler-verified against the object).
BASE_OVERRIDES = {
    14: ('void', 'free', '()'),
    21: ('bool', 'init', '(OSDictionary *properties = nullptr)'),
    44: ('IOReturn', 'setProperties', '(OSObject *properties)'),
    79: ('void', 'systemWillShutdown', '(IOOptionBits spec)'),
    85: ('IOService *', 'probe', '(IOService *provider, SInt32 *score)'),
    86: ('bool', 'start', '(IOService *provider)'),
    87: ('void', 'stop', '(IOService *provider)'),
    111: ('IOWorkLoop *', 'getWorkLoop', '() const'),
    141: ('IOReturn', 'newUserClient',
          '(task_t owningTask, void *securityID, UInt32 type, '
          'IOUserClient **handler)'),
    155: ('IOReturn', 'setPowerState',
          '(unsigned long powerStateOrdinal, IOService *device)'),
}

# Slots the concrete board class implements instead of inheriting. Qualified
# from the original class's own virtual order and call sites:
#   184 isMainDisplay, 188 getDotPitch, 214 supportedFrameInfo (abstract),
#   178 swap_submit, 184 isMainDisplay, 188 getDotPitch, 214
#   supportedFrameInfo (abstract), 232 setPowerStateRequest, 296
#   startHardware, 298 kickSwapQueue, 304 validateSwap, 307
#   create_default_fb_surface, 309 getRefreshAttributes, 347
#   collectCompletionReports (abstract), 355 cancelSwapsAfterTimeout
#   (abstract), 364 applyStateRequest.  swap_submit's calls to 304 then 305
#   and the class's own completeCurrentSwap at 303 match the 21H461/24A446
#   ordering.  332 is the power gate the original selector-6 swap path calls
#   when ready=1 and self+0x17ec is still 0: the base leaf is a zero-return
#   stub (kIOReturnNoPower), while this board keeps the firmware GOP powered.
OWNED = {
    178: ('int', 'swap_submit',
          '(const OriginalLegacySwapRequest *request)'),
    184: ('bool', 'isMainDisplay', '()'),
    187: ('int', 'setCanvasSize', '(uint32_t width, uint32_t height)'),
    188: ('IOReturn', 'getDotPitch', '(uint32_t *pitch)'),
    214: ('IOReturn', 'supportedFrameInfo',
          '(uint32_t index, uint32_t *count, char *key, uint32_t *mask)'),
    232: ('int', 'setPowerStateRequest',
          '(uint64_t powerState, uint64_t flags)'),
    296: ('bool', 'startHardware', '()'),
    298: ('void', 'kickSwapQueue', '()'),
    304: ('bool', 'validateSwap', '(const OriginalLegacySwapRequest *request)'),
    307: ('void', 'create_default_fb_surface', '()'),
    309: ('bool', 'getRefreshAttributes', '(uint64_t *words, bool fixed)'),
    332: ('bool', 'isDisplayPowered', '()'),
    344: ('void', 'applyPendingCanvas', '()'),
    347: ('IOReturn', 'collectCompletionReports',
          '(uint32_t swapID, void *output, uint32_t *count, uint32_t flags)'),
    355: ('bool', 'cancelSwapsAfterTimeout', '()'),
    364: ('int', 'applyStateRequest', '(void *request, bool wait)'),
}
REFRESH_PUBLISHER = 0xfffffff004c26ef8   # IOMobileFramebufferLegacy::setDisplayRefreshProperties()
# Original methods called by the concrete backend through C aliases.
SLOT_COMPLETE_CURRENT_SWAP = 303        # wrapper around the completion body (w1 = true)
SLOT_APPLY_STATE_REQUEST = 364          # original state setter (powered word + notify)
SLOT_GET_DISPLAY_DIMENSIONS = 251       # reads self+0x17c8/self+0x17cc
SLOT_GET_REFRESH_ATTRIBUTES = 309       # original 1/60..1/24 attributes
VSYNC_NOTIFY = 0xfffffff004c23b18       # original six-word vsync sender
VSYNC_CLIENTS = 0x16e0                  # client list the sender walks
SURFACE_CREATE = 0xfffffff004aa6d14     # IOSurfaceRoot factory (22H390 create)
SURFACE_ALLOCATE = 0xfffffff004a98218   # IOSurface::allocate (22H390)
# 0x1730 is the client-visible default surface (slot 343/default_fb_surface
# and the 26/27 default_surface field); 0x1738 is the temporary surface the
# original slot 307 frees as "Default Temp surface".
DISPLAY_DEFAULT_SURFACE = 0x1730
DISPLAY_SURFACE_ROOT = 0x1718
DISPLAY_ONLINE = 0x1898
DISPLAY_FIXED_REFRESH = 0x189a
DISPLAY_REQUESTED = 0x17e4
DISPLAY_POWERED = 0x17e8
DISPLAY_READY = 0x8c

# 22H390 IOMobileFramebufferLegacy request/instance layout, qualified from
# swap_submit (slot 178), completeCurrentSwap (slot 303) and the queue helpers.
REQUEST_RECT0 = 0x11
REQUEST_RECT1 = 0x51
REQUEST_UPDATED = 0x318
REQUEST_DISABLED = 0x31c
REQUEST_BACKGROUND = 0x320
REQUEST_OPTIONS = 0x324
REQUEST_DIMS = 0x330
REQUEST_SURFACES = 0xa48
REQUEST_NEXT = 0xc00
REQUEST_PREV = 0xc08
# The swap's dirty rectangle. QuartzCore's IOMFBDisplay::finish_update (22H390 dyld cache, 0x1843c7c4c) passes the bounds of
# the frame's own damage (Render::Update+0x18, set in Update::added_all_contexts at 0x1843877a0) to
# IOMobileFramebufferSwapDirtyRegion, which stores x, y, w, h as int32 at user request +0x298 and a 1 at +0x2cc; the original
# swap_submit (0xfffffff004c20588) copies them to the kernel request at +0x1a1 (packed) and +0x228.
REQUEST_DIRTY_RECT = 0x1a1
REQUEST_DIRTY_VALID = 0x228
DISPLAY_CURRENT_SWAP = 0x1668
DISPLAY_HEAD_SWAP = 0x1670
DISPLAY_TAIL_SWAP = 0x1678
DISPLAY_WIDTH = 0x17c8
DISPLAY_HEIGHT = 0x17cc

ARCHIVE = 'build/gta4l-legacy-display-22/libGta4lLegacyDisplay22.a'
CXX_RECORD = ('build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/'
              'DEVELOPMENT/IOPlatformExpert.cpo.json')
ROOT = Path(__file__).resolve().parents[1]
IN_TREE = ((ROOT / 'kits/XnuPrelink/native_prelink.py').is_file() and
           (ROOT / '.cache/xnu-work').is_dir())
PROBE = ('kits/gta4l/Gta4lLegacyDisplay22.cpp' if IN_TREE
         else 'package/Gta4lLegacyDisplay22.cpp')
WORK = 'build/gta4l-legacy-display-22'

HEADER = '''\
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by scripts/build-gta4l-legacy-display-22H390.py. Do not edit.
// The original abstract IOMobileFramebufferLegacy of the 22H390 kernel: same
// instance size and 368-slot virtual order. Its vtable, meta class and
// constructor are bound to the kernel's own, so a subclass inherits the real
// behaviour and the real class chain.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>

struct OriginalLegacySwapRequest;

class @CLASS@ : public IOService {
  OSDeclareAbstractStructors(@CLASS@)
 public:
@OVERRIDES@
@SLOTS@
  unsigned char originalPrivate[@PRIVATE_SIZE@ - sizeof(IOService)];
};
'''

CPP = r'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by scripts/build-gta4l-legacy-display-22H390.py. Do not edit.
#include "OriginalLegacyFramebufferABI.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <stdint.h>

static constexpr uint32_t kRequestRect0 = @REQUEST_RECT0@;
static constexpr uint32_t kRequestRect1 = @REQUEST_RECT1@;
static constexpr uint32_t kRequestUpdated = @REQUEST_UPDATED@;
static constexpr uint32_t kRequestDisabled = @REQUEST_DISABLED@;
static constexpr uint32_t kRequestBackground = @REQUEST_BACKGROUND@;
static constexpr uint32_t kRequestOptions = @REQUEST_OPTIONS@;
static constexpr uint32_t kRequestDims = @REQUEST_DIMS@;
static constexpr uint32_t kRequestSurfaces = @REQUEST_SURFACES@;
static constexpr uint32_t kRequestNext = @REQUEST_NEXT@;
static constexpr uint32_t kRequestPrev = @REQUEST_PREV@;
static constexpr uint32_t kRequestDirtyRect = @REQUEST_DIRTY_RECT@;
static constexpr uint32_t kRequestDirtyValid = @REQUEST_DIRTY_VALID@;
static constexpr uint32_t kDisplayCurrentSwap = @DISPLAY_CURRENT_SWAP@;
static constexpr uint32_t kDisplayHeadSwap = @DISPLAY_HEAD_SWAP@;
static constexpr uint32_t kDisplayTailSwap = @DISPLAY_TAIL_SWAP@;
static constexpr uint32_t kDisplayWidth = @DISPLAY_WIDTH@;
static constexpr uint32_t kDisplayHeight = @DISPLAY_HEIGHT@;
static constexpr uint32_t kDisplayDefaultSurface = @DISPLAY_DEFAULT_SURFACE@;
static constexpr uint32_t kDisplaySurfaceRoot = @DISPLAY_SURFACE_ROOT@;
static constexpr uint32_t kDisplayOnline = @DISPLAY_ONLINE@;
static constexpr uint32_t kDisplayFixedRefresh = @DISPLAY_FIXED_REFRESH@;
static constexpr uint32_t kDisplayRequested = @DISPLAY_REQUESTED@;
static constexpr uint32_t kDisplayPowered = @DISPLAY_POWERED@;
static constexpr uint32_t kDisplayReady = @DISPLAY_READY@;
// IOMobileFramebufferLegacy selector 53 stores a requested canvas here and sets the flag; slot 344 applies it.
static constexpr uint32_t kDisplayPendingWidth = 0x19a8;
static constexpr uint32_t kDisplayPendingHeight = 0x19ac;
static constexpr uint32_t kDisplayPendingFlag = 0x19b6;
static unsigned gta4lSwapAccepted, gta4lSwapRejected, gta4lSwapCopied, gta4lSwapRetired;
static unsigned gta4lSwapRejectLogs;

extern "C" void gta4l_set_refresh(void *);
extern "C" bool gta4l_get_refresh_attributes(void *, uint64_t *, bool);
extern "C" void gta4l_complete_current_swap(void *);
extern "C" int gta4l_apply_state_request(void *, void *, bool);
extern "C" int gta4l_original_swap_submit(void *,
    const OriginalLegacySwapRequest *);
extern "C" int gta4l_original_power_request(void *, uint64_t, uint64_t);
extern "C" void gta4l_get_display_dimensions(void *, uint32_t *, uint32_t *);
extern "C" OSObject *native_legacy_surface_create(OSObject *, void *,
    OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *);
extern "C" uint64_t native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint64_t native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *);
extern "C" uint32_t native_legacy_surface_planes(OSObject *);
extern "C" void FlushPoC_DcacheRegion(uintptr_t, size_t);
// Gta4lGpuNative.cpp: returns once the GPU has retired the work submitted before this swap (at most 100 ms).
extern "C" void gta4l_gpu_swap_wait(void);
// Gta4lGpuNative.cpp (gta4l-fb-defer): 1 when the GPU work submitted before this swap still runs and a worker will call
// kick(ctx) once it has retired; 0 when the swap can go now.
extern "C" int gta4l_gpu_swap_defer(void (*kick)(void *), void *ctx);
// Gta4lGpuNative.cpp (gta4l-fb-gpu): 1 when the A610 has copied the frame into the scanout (physical range) and, for a non-null
// back, into back; 0 when the CPU must copy it.
// Gta4lGpuNative.cpp (gta4l-fb-damage): the copy-back and scanout copy rectangles (x, y, w, h; null or w == 0 the whole frame) of
// the gta4l_gpu_present or gta4l_gpu_flip_async that follows.
extern "C" void gta4l_gpu_present_rects(const uint32_t *back, const uint32_t *scan);
// Gta4lGpuNative.cpp (touch mode 5's `touch frames`): this swap's validateSwap time (mach_absolute_time, 0 unknown) and its
// own damage rectangle (null unknown), for the gta4l_gpu_present or gta4l_gpu_flip_async that follows.
extern "C" void gta4l_gpu_present_req(uint64_t at, const uint32_t *rect);
extern "C" int gta4l_gpu_present(IOMemoryDescriptor *source, uint64_t stride, IOMemoryDescriptor *back, uint32_t width,
    uint32_t height, uint32_t backStride, uint32_t targetWidth, uint32_t targetHeight, uint64_t scanoutPhys,
    uint64_t scanoutBytes, uint32_t scanoutPitch);
// Gta4lGpuNative.cpp (gta4l-fb-flip-async): 1 when the flip of this swap's surface is in flight and done(ctx, ok) will be
// called from its worker once the surface is on screen and its copy-back submitted (ok 1), flipped with failed copy-back
// (ok 2), or the flip failed (ok 0); 0 when the swap takes the synchronous paths. It waits for nothing. Optional verify
// runs strictly after the previous copy-back retires and before this frame's copy-back or done().
extern "C" int gta4l_gpu_flip_async(IOMemoryDescriptor *source, uint64_t stride, IOMemoryDescriptor *back, uint32_t width,
    uint32_t height, uint32_t backStride, uint32_t targetWidth, uint32_t targetHeight, uint64_t scanoutPhys,
    uint64_t scanoutBytes, uint32_t scanoutPitch, void (*done)(void *, int), void *ctx,
    void (*verify)(void *, const void *, const void *), void *verifyCtx);
extern "C" void gta4l_gpu_flip_async_superseded(void);
extern "C" void gta4l_gpu_flip_to_gop(void);
extern "C" void gta4l_gpu_flip_canvas_reset(void);
extern "C" void gta4l_gpu_flip_suspend(void);
// Gta4lGpuNative.cpp: the verify hook's damage check (which 0) and frame audit (1) times in us (`metal flip post` dc=/fa=), and
// (gta4l-fb-dmg-dbg) a surface's producer-table generation and whether that write still runs (1 when the table knows it).
extern "C" void gta4l_gpu_flip_verify_cost(uint32_t which, uint32_t us);
extern "C" int gta4l_gpu_surface_producer(IOMemoryDescriptor *desc, uint32_t *gen, uint32_t *running);
// Gta4lGpuNative.cpp (gta4l-dpu-vsync): hook(ctx, abs, cont) runs in the MDSS vsync interrupt; 1 when the interrupt is asked for.
extern "C" int gta4l_dpu_vsync_register(void (*hook)(void *, uint64_t, uint64_t), void *ctx);
extern "C" void native_legacy_vsync_notify(void *, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t mach_continuous_time(void);
extern "C" void native_legacy_client_enter(task_t, uint32_t);
extern "C" void native_legacy_client_observed(IOReturn, IOUserClient *);
extern "C" int gta4l_dsi_panel_sleep(void);
extern "C" int gta4l_dsi_panel_wake(void);

// Request-format helpers, matching the 21H461 backend and the shared
// GopFramebuffer request contract; the field offsets are the 22H390 ones
// above. Only packed fields are read through memcpy.
static inline bool gta4lSingleLayerState(uint32_t updated, uint32_t disabled,
    uint32_t background) {
	const uint32_t known = 0x8000000fU;
	if (((updated | disabled) & ~known) || (disabled & ~updated) ||
	    (updated & ~disabled) != 1U) return false;
	if (updated & 0x80000000U)
		return (disabled & 0x80000000U) && background == 0xff000000U;
	return background == 0;
}

static inline bool gta4lBlankState(uint32_t updated, uint32_t disabled,
    uint32_t background) {
	const uint32_t known = 0x8000000fU;
	if (((updated | disabled) & ~known) || !updated || updated != disabled)
		return false;
	if (updated & 0x80000000U) return background == 0xff000000U;
	return background == 0;
}

static inline bool gta4lRequestGeometry(const unsigned char *request,
    uint32_t width, uint32_t height, uint32_t *sourceWidth,
    uint32_t *sourceHeight) {
	uint32_t source[4] = {}, destination[4] = {};
	memcpy(source, request + kRequestRect0, sizeof(source));
	memcpy(destination, request + kRequestRect1, sizeof(destination));
	if (source[0] || source[1] || !source[2] || !source[3] ||
	    source[2] > 16384 || source[3] > 16384) return false;
	if (destination[0] || destination[1] ||
	    destination[2] != width || destination[3] != height) return false;
	*sourceWidth = source[2];
	*sourceHeight = source[3];
	return true;
}

// iPadOS Display Zoom keeps the published display/panel dimensions at 1200x2000 while the compositor
// renders the zoomed canvas (804x1340 for Balanced/Zoomed) as the swap source. The VIG0 QSEED3 flip
// path scales the source canvas to the physical panel.
static inline bool gta4lScaledCanvasSwap(uint32_t sourceWidth, uint32_t sourceHeight,
    uint32_t width, uint32_t height) {
	if (width != 1200 || height != 2000) return false;
	return (sourceWidth == 840 && sourceHeight == 1400) ||
	       (sourceWidth == 804 && sourceHeight == 1340) ||
	       (sourceWidth == 720 && sourceHeight == 1200);
}

// The swap's dirty rectangle (kRequestDirtyRect, clipped to the frame); false when the swap carries none or it misses the frame.
// When emptyOut is non-null, sets *emptyOut = true if valid == 1 with an explicit 0x0 empty dirty rect.
static inline bool gta4lRequestDirty(const unsigned char *request,
    uint32_t width, uint32_t height, uint32_t rect[4], bool *emptyOut = nullptr) {
	if (emptyOut) *emptyOut = false;
	unsigned char valid = 0;
	int32_t r[4] = {};
	memcpy(&valid, request + kRequestDirtyValid, 1);
	memcpy(r, request + kRequestDirtyRect, sizeof(r));
	if (!valid || r[0] < 0 || r[1] < 0 || r[2] < 0 || r[3] < 0) return false;
	if (r[2] == 0 && r[3] == 0) {
		if (emptyOut) *emptyOut = true;
		return false;
	}
	if (r[2] <= 0 || r[3] <= 0 ||
	    (uint32_t)r[0] >= width || (uint32_t)r[1] >= height) return false;
	rect[0] = (uint32_t)r[0];
	rect[1] = (uint32_t)r[1];
	rect[2] = (uint32_t)r[2] < width - rect[0] ? (uint32_t)r[2] : width - rect[0];
	rect[3] = (uint32_t)r[3] < height - rect[1] ? (uint32_t)r[3] : height - rect[1];
	return true;
}

// The bounding rectangle of a and b (x, y, w, h), into a.
static inline void gta4lRectUnion(uint32_t a[4], const uint32_t b[4]) {
	const uint32_t x0 = a[0] < b[0] ? a[0] : b[0], y0 = a[1] < b[1] ? a[1] : b[1];
	const uint32_t x1 = a[0] + a[2] > b[0] + b[2] ? a[0] + a[2] : b[0] + b[2];
	const uint32_t y1 = a[1] + a[3] > b[1] + b[3] ? a[1] + a[3] : b[1] + b[3];
	a[0] = x0;
	a[1] = y0;
	a[2] = x1 - x0;
	a[3] = y1 - y0;
}

static inline bool gta4lSurfaceBounds(uint32_t width, uint32_t height,
    uint64_t stride, uint64_t allocation, uint64_t descriptorBytes) {
	if (!width || !height || width > 16384 || height > 16384 ||
	    stride < (uint64_t)width * 4 || stride > UINT64_MAX / height)
		return false;
	return allocation >= stride * height && descriptorBytes >= allocation;
}

static inline bool nativeBgra(uint32_t format, uint32_t planes) {
	return (format == 0x42475241 && !planes) ||
	       (format == 0x26424741 && planes <= 1);
}

static inline bool gta4lCopyLayout(volatile void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t width,
    uint32_t height) {
	uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
	if (!dst || !src || (dst & 3) || (destinationStride & 3) ||
	    !gta4lSurfaceBounds(width, height, destinationStride,
	                        destinationBytes, destinationBytes) ||
	    !gta4lSurfaceBounds(width, height, sourceStride, sourceBytes,
	                        sourceBytes) ||
	    destinationBytes > UINTPTR_MAX || sourceBytes > UINTPTR_MAX ||
	    dst > UINTPTR_MAX - destinationBytes ||
	    src > UINTPTR_MAX - sourceBytes) return false;
	return true;
}

static inline bool gta4lCopyPixels(volatile void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t width,
    uint32_t height) {
	if (!gta4lCopyLayout(destination, destinationBytes, destinationStride,
	                     source, sourceBytes, sourceStride, width, height))
		return false;
	uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
	bool wide = !(dst & 7) && !(destinationStride & 7);
	for (uint32_t row = 0; row < height; ++row) {
		volatile uint32_t *out = (volatile uint32_t *)(dst +
		    row * destinationStride);
		const unsigned char *in = (const unsigned char *)(src +
		    row * sourceStride);
		uint32_t column = 0;
		if (wide) {
			volatile uint64_t *out64 = (volatile uint64_t *)out;
			for (; column + 8 <= width; column += 8) {
				uint64_t a, b, c, d;
				memcpy(&a, in + (uint64_t)column * 4, 8);
				memcpy(&b, in + (uint64_t)column * 4 + 8, 8);
				memcpy(&c, in + (uint64_t)column * 4 + 16, 8);
				memcpy(&d, in + (uint64_t)column * 4 + 24, 8);
				out64[column / 2] = a;
				out64[column / 2 + 1] = b;
				out64[column / 2 + 2] = c;
				out64[column / 2 + 3] = d;
			}
		}
		for (; column < width; ++column) {
			uint32_t value;
			memcpy(&value, in + (uint64_t)column * 4, 4);
			out[column] = value;
		}
	}
	return true;
}

static inline bool gta4lFillPixels(volatile void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, uint32_t width,
    uint32_t height, uint32_t value) {
	uintptr_t dst = (uintptr_t)destination;
	if (!dst || (dst & 3) || (destinationStride & 3) ||
	    !gta4lSurfaceBounds(width, height, destinationStride,
	                        destinationBytes, destinationBytes) ||
	    destinationBytes > UINTPTR_MAX ||
	    dst > UINTPTR_MAX - destinationBytes) return false;
	for (uint32_t row = 0; row < height; ++row) {
		volatile uint32_t *out = (volatile uint32_t *)(dst +
		    row * destinationStride);
		for (uint32_t column = 0; column < width; ++column)
			out[column] = value;
	}
	return true;
}

#if defined(__aarch64__)
static inline void gta4lCopy64(void *destination, const void *source) {
	__asm__ volatile(
	    "ldp x9, x10, [%0]\n\t"
	    "ldp x11, x12, [%0, #16]\n\t"
	    "ldp x13, x14, [%0, #32]\n\t"
	    "ldp x15, x16, [%0, #48]\n\t"
	    "stp x9, x10, [%1]\n\t"
	    "stp x11, x12, [%1, #16]\n\t"
	    "stp x13, x14, [%1, #32]\n\t"
	    "stp x15, x16, [%1, #48]"
	    :: "r"(source), "r"(destination)
	    : "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "memory");
}
static inline void gta4lFill64(void *destination, uint64_t pattern) {
	__asm__ volatile(
	    "mov x9, %0\n\t"
	    "mov x10, %0\n\t"
	    "stp x9, x10, [%1]\n\t"
	    "stp x9, x10, [%1, #16]\n\t"
	    "stp x9, x10, [%1, #32]\n\t"
	    "stp x9, x10, [%1, #48]"
	    :: "r"(pattern), "r"(destination)
	    : "x9", "x10", "memory");
}
#else
static inline void gta4lCopy64(void *destination, const void *source) {
	memcpy(destination, source, 64);
}
static inline void gta4lFill64(void *destination, uint64_t pattern) {
	uint64_t block[8];
	for (unsigned i = 0; i < 8; ++i) block[i] = pattern;
	memcpy(destination, block, 64);
}
#endif

static inline bool gta4lCopyPixelsNc(void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t width,
    uint32_t height) {
	if (!gta4lCopyLayout((volatile void *)destination, destinationBytes,
	                     destinationStride, source, sourceBytes, sourceStride,
	                     width, height)) return false;
	uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
	const bool wide = !(dst & 7) && !(destinationStride & 7) &&
	                  !(src & 7) && !(sourceStride & 7);
	for (uint32_t row = 0; row < height; ++row) {
		unsigned char *out = (unsigned char *)(dst +
		    (uint64_t)row * destinationStride);
		const unsigned char *in = (const unsigned char *)(src +
		    (uint64_t)row * sourceStride);
		uint32_t bytes = width * 4, at = 0;
		if (wide) {
			for (; at + 64 <= bytes; at += 64)
				gta4lCopy64(out + at, in + at);
		}
		for (; at < bytes; at += 4) {
			uint32_t value;
			memcpy(&value, in + at, 4);
			*(volatile uint32_t *)(out + at) = value;
		}
	}
	return true;
}

// gta4lCopyPixelsNc, also writing each row into the copy-back surface while the source row is still in the L1 cache, so
// the frame is read from memory once (gpu65: the separate copy-back cost about 7.5 ms a frame on top of a 5.5 ms copy).
static inline bool gta4lCopyPixelsNcBack(void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t width,
    uint32_t height, unsigned char *back, uint64_t backStride) {
	if (!gta4lCopyLayout((volatile void *)destination, destinationBytes,
	                     destinationStride, source, sourceBytes, sourceStride,
	                     width, height)) return false;
	uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
	const bool wide = !(dst & 7) && !(destinationStride & 7) &&
	                  !(src & 7) && !(sourceStride & 7);
	for (uint32_t row = 0; row < height; ++row) {
		unsigned char *out = (unsigned char *)(dst +
		    (uint64_t)row * destinationStride);
		const unsigned char *in = (const unsigned char *)(src +
		    (uint64_t)row * sourceStride);
		uint32_t bytes = width * 4, at = 0;
		if (wide) {
			for (; at + 64 <= bytes; at += 64)
				gta4lCopy64(out + at, in + at);
		}
		for (; at < bytes; at += 4) {
			uint32_t value;
			memcpy(&value, in + at, 4);
			*(volatile uint32_t *)(out + at) = value;
		}
		memcpy(back + (uint64_t)row * backStride, in, bytes);
	}
	return true;
}

// gta4l-fb-damage: the frame's rows y..y+h-1, columns x..x+w-1 (rect; w == 0 the whole frame) into the scanout (null to skip;
// write-combined with wc, as gta4lCopyPixelsNc writes it) and the same rectangle of the copy-back surface (null to skip;
// backStride may differ from sourceStride, since UIKit's rotating surfaces carry 3456 and 3584 at 840x1400). The caller has
// checked the whole frame's layout (gta4lCopyLayout).
static inline void gta4lCopyRect(void *destination, uint64_t destinationStride,
    const void *source, uint64_t sourceStride, uint32_t width,
    uint32_t height, const uint32_t rect[4], bool wc, unsigned char *back,
    uint64_t backStride) {
	const bool full = !rect || !rect[2];
	const uint32_t x = full ? 0u : rect[0], y = full ? 0u : rect[1];
	const uint32_t w = full ? width : rect[2], h = full ? height : rect[3];
	uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
	const bool wide = wc && !(dst & 7) && !(destinationStride & 7) &&
	                  !(src & 7) && !(sourceStride & 7) && !(x & 1);
	for (uint32_t row = y; row < y + h; ++row) {
		const unsigned char *in = (const unsigned char *)(src +
		    (uint64_t)row * sourceStride + (uint64_t)x * 4);
		if (dst) {
			unsigned char *out = (unsigned char *)(dst +
			    (uint64_t)row * destinationStride + (uint64_t)x * 4);
			uint32_t bytes = w * 4, at = 0;
			if (wide) {
				for (; at + 64 <= bytes; at += 64)
					gta4lCopy64(out + at, in + at);
			}
			for (; at < bytes; at += 4) {
				uint32_t value;
				memcpy(&value, in + at, 4);
				*(volatile uint32_t *)(out + at) = value;
			}
		}
		if (back)
			memcpy(back + (uint64_t)row * backStride + (uint64_t)x * 4, in, (size_t)w * 4);
	}
}

static inline bool gta4lFillPixelsNc(void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, uint32_t width,
    uint32_t height, uint32_t value) {
	uintptr_t dst = (uintptr_t)destination;
	if (!dst || (dst & 3) || (destinationStride & 3) ||
	    !gta4lSurfaceBounds(width, height, destinationStride,
	                        destinationBytes, destinationBytes) ||
	    destinationBytes > UINTPTR_MAX ||
	    dst > UINTPTR_MAX - destinationBytes) return false;
	const bool wide = !(dst & 7) && !(destinationStride & 7);
	const uint64_t pattern = ((uint64_t)value << 32) | value;
	for (uint32_t row = 0; row < height; ++row) {
		unsigned char *out = (unsigned char *)(dst +
		    (uint64_t)row * destinationStride);
		uint32_t bytes = width * 4, at = 0;
		if (wide) {
			for (; at + 64 <= bytes; at += 64)
				gta4lFill64(out + at, pattern);
		}
		volatile uint32_t *tail = (volatile uint32_t *)(out + at);
		for (; at < bytes; at += 4) *tail++ = value;
	}
	return true;
}

static inline bool gta4lScaledLayout(void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t sourceWidth,
    uint32_t sourceHeight, uint32_t width, uint32_t height) {
	uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
	if (!dst || !src || (dst & 3) || (destinationStride & 3) ||
	    (sourceStride & 3) ||
	    !gta4lSurfaceBounds(width, height, destinationStride,
	                        destinationBytes, destinationBytes) ||
	    !gta4lSurfaceBounds(sourceWidth, sourceHeight, sourceStride,
	                        sourceBytes, sourceBytes) ||
	    destinationBytes > UINTPTR_MAX || sourceBytes > UINTPTR_MAX ||
	    dst > UINTPTR_MAX - destinationBytes ||
	    src > UINTPTR_MAX - sourceBytes) return false;
	return true;
}

static inline bool gta4lCopyScaled(void *destination,
    uint64_t destinationBytes, uint64_t destinationStride, const void *source,
    uint64_t sourceBytes, uint64_t sourceStride, uint32_t sourceWidth,
    uint32_t sourceHeight, uint32_t width, uint32_t height) {
	if (!gta4lScaledLayout(destination, destinationBytes, destinationStride,
	                       source, sourceBytes, sourceStride, sourceWidth,
	                       sourceHeight, width, height)) return false;
	uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
	uint32_t previousSourceRow = UINT32_MAX;
	uintptr_t previousDestinationRow = 0;
	for (uint32_t y = 0; y < height; ++y) {
		const uint32_t sourceY =
		    (uint32_t)(((uint64_t)y * sourceHeight) / height);
		unsigned char *out = (unsigned char *)(dst +
		    (uint64_t)y * destinationStride);
		if (sourceY == previousSourceRow && previousDestinationRow) {
			const volatile uint32_t *previous =
			    (const volatile uint32_t *)previousDestinationRow;
			volatile uint32_t *target = (volatile uint32_t *)out;
			for (uint32_t x = 0; x < width; ++x)
				target[x] = previous[x];
		} else {
			const unsigned char *in = (const unsigned char *)(src +
			    (uint64_t)sourceY * sourceStride);
			volatile uint32_t *target = (volatile uint32_t *)out;
			for (uint32_t x = 0; x < width; ++x) {
				const uint32_t sourceX =
				    (uint32_t)(((uint64_t)x * sourceWidth) / width);
				uint32_t value;
				memcpy(&value, in + (uint64_t)sourceX * 4, 4);
				target[x] = value;
			}
		}
		previousSourceRow = sourceY;
		previousDestinationRow = (uintptr_t)out;
	}
	return true;
}

static bool gta4lPublishOrMatchWord(IORegistryEntry *entry, const char *key,
    uint32_t value, bool &added) {
	OSObject *previous = entry->getProperty(key);
	if (previous) {
		OSData *data = OSDynamicCast(OSData, previous);
		uint32_t word = 0;
		if (!data || data->getLength() != sizeof(word)) return false;
		memcpy(&word, data->getBytesNoCopy(), sizeof(word));
		return word == value;
	}
	OSData *data = OSData::withBytes(&value, sizeof(value));
	bool result = data && entry->setProperty(key, data);
	OSSafeReleaseNULL(data);
	added = result;
	return result;
}

static bool gta4lPublishUnitScale(const PE_Video &video) {
	unsigned enabled = 1;
	PE_parse_boot_argn("offline-legacy-unit-scale", &enabled,
	                   sizeof(enabled));
	if (!enabled) return true;
	unsigned phase = 4;
	PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
	if (enabled < 1 || enabled > 3 || phase != 4) return false;
	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (!chosen) return false;
	bool addedScale = false, addedRotation = false, ok = false;
	if (gta4lPublishOrMatchWord(chosen, "display-scale", enabled, addedScale) &&
	    gta4lPublishOrMatchWord(chosen, "display-rotation",
	                            (uint32_t)video.v_rotate, addedRotation)) {
		OSData *scale = OSDynamicCast(OSData,
		    chosen->getProperty("display-scale"));
		OSData *rotation = OSDynamicCast(OSData,
		    chosen->getProperty("display-rotation"));
		uint32_t actualScale = 0, actualRotation = 0;
		if (scale && rotation && scale->getLength() == 4 &&
		    rotation->getLength() == 4) {
			memcpy(&actualScale, scale->getBytesNoCopy(), 4);
			memcpy(&actualRotation, rotation->getBytesNoCopy(), 4);
			ok = actualScale == enabled &&
			     actualRotation == (uint32_t)video.v_rotate;
		}
	}
	if (!ok) {
		if (addedScale) chosen->removeProperty("display-scale");
		if (addedRotation) chosen->removeProperty("display-rotation");
	}
	chosen->release();
	return ok;
}

static unsigned gta4lAudit = ~0u;
static uint32_t gta4lAuditFrames;
static inline bool gta4lAuditActive(unsigned mode, uint32_t frames);

class @CONCRETE@ : public @CLASS@ {
  OSDeclareDefaultStructors(@CONCRETE@)
  IOMemoryMap *bootMapping = nullptr;
  bool primary = false;
  bool logicalPM = false;
  bool transferred = false;
  bool kicking = false, rekick = false;
  unsigned optValidate = 1, optTransfer = 1, optRetire = 0, optCpuPresent = 1;
  unsigned optFbWc = 1, optFbCached = 1;
  uint32_t physicalWidth = 0, physicalHeight = 0, canvasWidth = 0, canvasHeight = 0;
  uint32_t streamCanvasWidth = 0, streamCanvasHeight = 0;   // presented swap source geometry
  unsigned optVsyncHz = 60, optVsyncFixed = 1;
  IOTimerEventSource *vsyncTimer = nullptr;
  uint64_t vsyncInterval = 0, vsyncNext = 0;
  unsigned vsyncHz = 0;
  bool vsyncArmed = false;
  const OriginalLegacySwapRequest *validated[8] = {};
  struct CachedSource {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap *map = nullptr;
    uint64_t use = 0;
  };
  CachedSource sources[4];
  uint64_t sourceClock = 0;
  // Copy-back (gta4l-fb-copyback, default 1): the compositor alternates two surfaces and redraws only what changed since
  // the previous frame, so the surface it reuses must hold the frame it last showed. After the copy, the shown frame is
  // also written into the other surface, the previous swap's, before this swap retires and releases it to the compositor.
  unsigned optCopyBack = 1;
  IOMemoryDescriptor *backDesc = nullptr;
  uint64_t backStride = 0;
  uint32_t backWidth = 0, backHeight = 0;
  struct BackMap {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap *map = nullptr;
    uint64_t use = 0;
  };
  BackMap backMaps[2];
  // GPU presentation (gta4l-fb-gpu, default 1): the A610 does the scanout copy and the copy-back (gta4l_gpu_present); a frame it
  // refuses takes the CPU path below. gta4l-fb-gpu=0 opts out.
  unsigned optFbGpu = 1;
  unsigned optFbDefer = 0;   // gta4l-fb-defer
  // Hardware vsync (gta4l-dpu-vsync, default 1): Gta4lGpuNative's MDSS vsync interrupt stamps each vsync and, while vsync
  // clients want it, signals vsyncSource, which notifies them under the work loop with the interrupt's times. The timer then
  // only watches it and notifies again once no vsync came for two intervals (panel off, interrupt off). gta4l-dpu-vsync=0
  // opts out.
  unsigned optDpuVsync = 1;
  IOInterruptEventSource *vsyncSource = nullptr;
  volatile uint64_t hwVsyncAbs = 0, hwVsyncCont = 0;
  volatile bool hwVsyncWanted = false;
  // Asynchronous flip (gta4l-fb-flip-async, default 1): the swap whose flip is in flight and its copy-back geometry. The swap
  // stays current (transferred) until Gta4lGpuNative's worker reports the flip on screen; later swaps wait in the queue.
  // gta4l-fb-flip-async=0 opts out.
  unsigned optFlipAsync = 1;
  const OriginalLegacySwapRequest *asyncRequest = nullptr;
  IOMemoryDescriptor *asyncMemory = nullptr;
  IOMemoryDescriptor *asyncBackDesc = nullptr;
  OSObject *asyncSurface = nullptr;
  uint64_t asyncStride = 0;
  uint32_t asyncWidth = 0, asyncHeight = 0;
  uint32_t asyncBackStride = 0;
  bool asyncBack = false, asyncDamageCut = false, asyncZeroSkip = false;
  uint32_t asyncBackRect[4] = {};
  bool asyncCheck = false;           // the verify hook runs the damage check against asyncBackRect (w == 0: the whole frame)
  // Damage-limited copies (gta4l-fb-damage, default 1; =0 opts out). QuartzCore keeps a damage shape per framebuffer surface and redraws a
  // reused surface over everything drawn since it last rendered into it (docs/gpu-audit.md, 1.4), and it reports each frame's
  // own damage as the swap's dirty rectangle (gta4lRequestDirty). The previous swap's surface (the copy-back target) and the GOP
  // framebuffer hold exactly the previous frame, so the copy-back (1) and also the scanout copy (2, not with a flip) only need
  // the union of this swap's and the previous swap's rectangles. Every swap validateSwap sees takes a sequence number; a gap
  // (a swap rejected or cancelled in between), a blank swap, a swap without a rectangle and gta4l-fb-damage-full=N's every
  // Nth copy copy the whole frame. gta4l-fb-damage-log=N logs the first N swaps' rectangles (also with the mode off);
  // gta4l-fb-damage-check=1 checks, before the copy-back, that the frame equals the previous one outside the rectangle.
  // gta4l-fb-damage-hist=1 tracks per-surface accumulated damage across up to 4 surfaces (supporting 3+ surface rotations and
  // skipping copy-back when a surface has zero accumulated damage); default 2, which keeps a presented surface's missed damage
  // until a copy-back covers it (damageCommit); =0 opts out. gta4l-fb-dmg-dbg=<bits> (default 0, diagnostic, with
  // gta4l-fb-damage-check=1): 1 logs each failing check's tiles, RGB and alpha-only rows and the surfaces' histories, 2 copies
  // the whole frame (control arm) while the check still uses the rectangle the history chose.
  unsigned optFbDamage = 1, optFbDamageLog = 0, optFbDamageCheck = 0, optFbDamageFull = 0, optFbFlip = 1;
  unsigned optFbDamageHist = 2, optFbEventLog = 0, optFrameAudit = 0, optNoBack = 0;
  unsigned optDmgDbg = 0;
  // gta4l-fb-dmg-dbg: per surface, presentations, the last presented and copied-back swaps, where that copy came from and the
  // producer generation then (updated in damageCommit, read by the check). dmgPrevBack is the last copy-back target.
  // QuartzCore redraws a buffer over the damage of every frame since it last rendered into it (docs/gpu-audit.md, Phase 1.4).
  // sinceDraw approximates that shape from the reported rectangles since the surface's last presentation, drawShape the one
  // of that presentation; *Full: unknown (new surface, a gap, a swap without a rectangle), the whole frame.
  struct DmgDbgSurface {
    IOMemoryDescriptor *desc = nullptr;   // not retained: a tag only, compared and never dereferenced
    uint32_t presents = 0, presentSeq = 0, backSeq = 0, backGen = 0;
    uint16_t backFrom = 0;
    uint64_t use = 0;
    uint32_t sinceDraw[4] = {}, drawShape[4] = {};
    bool sinceFull = true, drawFull = true;
  };
  DmgDbgSurface dmgDbg[4];
  uint64_t dmgDbgClock = 0;
  IOMemoryDescriptor *dmgPrevBack = nullptr;
  DmgDbgSurface *dmgDbgFind(IOMemoryDescriptor *desc, bool add);
  void damageCheckRun(const void *frame, const void *previous, IOMemoryDescriptor *srcDesc, IOMemoryDescriptor *dstDesc,
      uint64_t stride, uint64_t previousStride, uint32_t width, uint32_t height, const uint32_t rect[4], bool invalidate);
  struct DamageSeq {
    const OriginalLegacySwapRequest *request = nullptr;
    uint32_t seq = 0;
    uint64_t at = 0;   // mach_absolute_time at validateSwap
  };
  DamageSeq damageSeqs[16];
  uint32_t damageNext = 0, damageCursor = 0;
  uint32_t damageSeq = 0;           // the last presented swap's sequence number, 0 after a blank swap or none yet
  uint32_t damagePrev[4] = {};      // its rectangle, w == 0 when it had none
  bool damageGop = false;           // the GOP framebuffer holds the last presented frame
  uint32_t damageNowSeq = 0, damageNow[4] = {};   // this swap's, from damageRects until damageCommit
  bool damageNowValid = false, damageNowChained = false;
  struct SurfaceDamageState {
    IOMemoryDescriptor *desc = nullptr;
    uint32_t lastSeq = 0;
    uint32_t accRect[4] = {};
    bool fullNeeded = true;
    uint64_t use = 0;
  };
  SurfaceDamageState damageSurf[4];
  uint64_t damageSurfClock = 0;
  SurfaceDamageState *damageSurfFind(IOMemoryDescriptor *desc);
  SurfaceDamageState *damageSurfTouch(IOMemoryDescriptor *desc);
  void damageResetAll();
  void damageNote(const OriginalLegacySwapRequest *request);
  bool damageRects(const OriginalLegacySwapRequest *request, uint32_t width, uint32_t height, uint32_t back[4],
      uint32_t scan[4], IOMemoryDescriptor *backTarget, bool *zeroSkip);
  void damageCommit(bool gop, IOMemoryDescriptor *presented, IOMemoryDescriptor *copiedBack, bool backFailed = false);
  bool hwVsyncLive(uint64_t now) const;
  static void hwVsync(void *ctx, uint64_t abs, uint64_t cont);
  static void hwVsyncFired(OSObject *owner, IOInterruptEventSource *source, int count);
  static void asyncFlipDone(void *ctx, int ok);
  static void asyncFlipVerify(void *ctx, const void *srcPixels, const void *dstPixels);
  void runAsyncFlipVerify(const void *srcPixels, const void *dstPixels);
  void finishAsyncFlip(int ok);
  bool copyBackWanted(IOMemoryDescriptor *memory, uint32_t width, uint32_t height) const;
  unsigned char *copyBackTarget(IOMemoryDescriptor *memory, uint32_t width, uint32_t height);
  void copyBackFinish(IOMemoryDescriptor *memory, unsigned char *back, uint64_t stride, uint32_t width, uint32_t height,
      bool gpuBack = false, const uint32_t *rect = nullptr, bool zeroSkip = false);
  void parseFrameOptions();
  IOMemoryMap *cachedSource(IOMemoryDescriptor *memory, uint64_t allocation);
  void releaseSources();
  void announcePoweredByFirmware();
  bool startDisplay(IOService *provider);
  const OriginalLegacySwapRequest *pendingSwapRequest() const;
  bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request);
  bool isValidated(const OriginalLegacySwapRequest *request) const;
  void removeValidated(const OriginalLegacySwapRequest *request);
  bool addValidated(const OriginalLegacySwapRequest *request);
  bool retireSwap(const OriginalLegacySwapRequest *request, bool force = false);
  void finishTransfer(const OriginalLegacySwapRequest *request, bool force = false);
  void kickOnce();
  void publishOneLayer();
  bool vsyncWanted() const;
  void armVsync();
  void vsyncTick();
  static void vsyncFired(OSObject *owner, IOTimerEventSource *timer);
  void startVsync();
  void stopVsync();
 public:
  void deferredKick();   // gta4l-fb-defer: the queue again, under the work loop (from Gta4lGpuNative's swap worker)
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  void registerService(IOOptionBits options = 0) override;
  IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *device) override;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
      IOUserClient **handler) override;
@OWNED@
@LEAVES@
};

OSDefineMetaClassAndStructors(@CONCRETE@, @CLASS@)

// The original class's destructor slots are brk stubs, so its destructor body
// is unreachable. The base subobject only needs a definition to link.
@CLASS@::~@CLASS@() {}

void
@CONCRETE@::registerService(IOOptionBits options)
{
	/* Nothing in the family publishes the display refresh intervals by itself;
	 * its platform subclass does. Publish them before clients can find the
	 * display, then register as usual. */
	gta4l_set_refresh(this);
	IOService::registerService(options);
}

IOReturn
@CONCRETE@::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    IOUserClient **handler)
{
	native_legacy_client_enter(owningTask, type);
	IOReturn status = @CLASS@::newUserClient(owningTask, securityID, type,
	    handler);
	native_legacy_client_observed(status,
	    status == kIOReturnSuccess && handler ? *handler : nullptr);
	return status;
}

void
@CONCRETE@::parseFrameOptions()
{
	PE_parse_boot_argn("offline-legacy-validate", &optValidate,
	                   sizeof(optValidate));
	PE_parse_boot_argn("offline-legacy-transfer", &optTransfer,
	                   sizeof(optTransfer));
	PE_parse_boot_argn("offline-legacy-retire", &optRetire,
	                   sizeof(optRetire));
	PE_parse_boot_argn("offline-legacy-cpu-present", &optCpuPresent,
	                   sizeof(optCpuPresent));
	PE_parse_boot_argn("gta4l-fb-wc", &optFbWc, sizeof(optFbWc));
	PE_parse_boot_argn("gta4l-fb-cached", &optFbCached, sizeof(optFbCached));
	PE_parse_boot_argn("gta4l-fb-copyback", &optCopyBack, sizeof(optCopyBack));
	PE_parse_boot_argn("gta4l-fb-noback", &optNoBack, sizeof(optNoBack));
	if (optNoBack == 1) optCopyBack = 0;
	const bool damageGiven = PE_parse_boot_argn("gta4l-fb-damage", &optFbDamage, sizeof(optFbDamage));
	PE_parse_boot_argn("gta4l-fb-damage-log", &optFbDamageLog, sizeof(optFbDamageLog));
	PE_parse_boot_argn("gta4l-fb-damage-check", &optFbDamageCheck, sizeof(optFbDamageCheck));
	PE_parse_boot_argn("gta4l-fb-damage-full", &optFbDamageFull, sizeof(optFbDamageFull));
	PE_parse_boot_argn("gta4l-fb-damage-hist", &optFbDamageHist, sizeof(optFbDamageHist));
	PE_parse_boot_argn("gta4l-fb-dmg-dbg", &optDmgDbg, sizeof(optDmgDbg));
	PE_parse_boot_argn("gta4l-fb-event-log", &optFbEventLog, sizeof(optFbEventLog));
	PE_parse_boot_argn("gta4l-frame-audit", &optFrameAudit, sizeof(optFrameAudit));
	gta4lAudit = optFrameAudit;
	PE_parse_boot_argn("gta4l-fb-flip", &optFbFlip, sizeof(optFbFlip));
	if (optFbDamage > 2) optFbDamage = 0;
	if (optFbDamageHist > 2) optFbDamageHist = 0;
	if (optFbDamageHist && !damageGiven && !optFbDamage) optFbDamage = 1;
	if (!optFbDamage) optFbDamageHist = 0;
	PE_parse_boot_argn("gta4l-fb-gpu", &optFbGpu, sizeof(optFbGpu));
	PE_parse_boot_argn("gta4l-fb-defer", &optFbDefer, sizeof(optFbDefer));
	PE_parse_boot_argn("gta4l-dpu-vsync", &optDpuVsync, sizeof(optDpuVsync));
	PE_parse_boot_argn("gta4l-fb-flip-async", &optFlipAsync, sizeof(optFlipAsync));
	PE_parse_boot_argn("sheng-vsync", &optVsyncHz, sizeof(optVsyncHz));
	PE_parse_boot_argn("sheng-vsync-fixed", &optVsyncFixed,
	                   sizeof(optVsyncFixed));
}

IOMemoryMap *
@CONCRETE@::cachedSource(IOMemoryDescriptor *memory, uint64_t allocation)
{
	for (auto &entry : sources) if (entry.desc == memory) {
		if (entry.map && entry.map->getLength() >= allocation) {
			entry.use = ++sourceClock;
			return entry.map;
		}
		OSSafeReleaseNULL(entry.map);
		IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapReadOnly |
		                               kIOMapCopybackCache);
		if (!map || map->getLength() < allocation) {
			OSSafeReleaseNULL(map);
			return nullptr;
		}
		entry.map = map;
		entry.use = ++sourceClock;
		return map;
	}
	CachedSource *slot = nullptr;
	for (auto &entry : sources) if (!entry.desc) { slot = &entry; break; }
	if (!slot) {
		slot = &sources[0];
		for (auto &entry : sources) if (entry.use < slot->use) slot = &entry;
	}
	OSSafeReleaseNULL(slot->map);
	OSSafeReleaseNULL(slot->desc);
	IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapReadOnly |
	                               kIOMapCopybackCache);
	if (!map || map->getLength() < allocation) {
		OSSafeReleaseNULL(map);
		return nullptr;
	}
	memory->retain();
	slot->desc = memory;
	slot->map = map;
	slot->use = ++sourceClock;
	return map;
}

void
@CONCRETE@::releaseSources()
{
	for (auto &entry : sources) {
		OSSafeReleaseNULL(entry.map);
		OSSafeReleaseNULL(entry.desc);
	}
	for (auto &entry : backMaps) {
		OSSafeReleaseNULL(entry.map);
		OSSafeReleaseNULL(entry.desc);
	}
	for (auto &entry : damageSurf) {
		OSSafeReleaseNULL(entry.desc);
		entry = SurfaceDamageState{};
	}
	for (auto &entry : dmgDbg) entry = DmgDbgSurface{};
	dmgPrevBack = nullptr;
	OSSafeReleaseNULL(backDesc);
	asyncRequest = nullptr;
	asyncSurface = nullptr;
	asyncBackStride = 0;
	asyncDamageCut = false;
	asyncZeroSkip = false;
	asyncCheck = false;
	OSSafeReleaseNULL(asyncBackDesc);
	OSSafeReleaseNULL(asyncMemory);
	streamCanvasWidth = 0;
	streamCanvasHeight = 0;
}

static uint32_t gta4lCopyBacks, gta4lCopyBackSkips;

// Whether this swap may copy into the previous swap's surface (same canvas geometry, another surface). The previous surface's
// own stride is used for the copy: at 840x1400 UIKit alternates surfaces with 3456- and 3584-byte rows.
bool
@CONCRETE@::copyBackWanted(IOMemoryDescriptor *memory, uint32_t width, uint32_t height) const
{
	return optCopyBack == 1 && memory && backDesc && backDesc != memory && backStride &&
	    backWidth == width && backHeight == height;
}

// The previous swap's surface as a writable Copyback mapping when this swap may copy into it; null otherwise.
unsigned char *
@CONCRETE@::copyBackTarget(IOMemoryDescriptor *memory, uint32_t width, uint32_t height)
{
	if (!copyBackWanted(memory, width, height)) return nullptr;
	const uint64_t bytes = backStride * height;
	BackMap *slot = nullptr;
	for (auto &entry : backMaps) if (entry.desc == backDesc) slot = &entry;
	if (!slot) {
		slot = &backMaps[0];
		for (auto &entry : backMaps) if (entry.use < slot->use) slot = &entry;
		OSSafeReleaseNULL(slot->map);
		OSSafeReleaseNULL(slot->desc);
		IOMemoryMap *fresh = backDesc->map(kIOMapAnywhere | kIOMapCopybackCache);
		if (fresh && fresh->getLength() >= bytes) {
			backDesc->retain();
			slot->desc = backDesc;
			slot->map = fresh;
		} else {
			OSSafeReleaseNULL(fresh);
		}
	}
	slot->use = ++sourceClock;
	return slot->map ? reinterpret_cast<unsigned char *>(slot->map->getVirtualAddress()) : nullptr;
}

// After the copy that wrote the previous surface (back non-null): clean it to memory for the GPU, which does not snoop the
// CPU caches. gpuBack: the A610 wrote it, and no CPU cache holds a line of it to clean. Then this swap's surface becomes the
// next copy-back target. rect (gta4l-fb-damage, w non-zero): the copy wrote only that rectangle, and only its rows are cleaned.
void
@CONCRETE@::copyBackFinish(IOMemoryDescriptor *memory, unsigned char *back, uint64_t stride, uint32_t width, uint32_t height,
    bool gpuBack, const uint32_t *rect, bool zeroSkip)
{
	if (optCopyBack != 1 || !memory) return;
	const uint64_t dstStride = backStride;
	if (back || gpuBack) {
		if (back && rect && rect[2] && rect[3])
			FlushPoC_DcacheRegion((uintptr_t)back + (uintptr_t)(rect[1] * dstStride + rect[0] * 4),
			    (size_t)((rect[3] - 1) * dstStride + rect[2] * 4));
		else if (back) FlushPoC_DcacheRegion((uintptr_t)back, (size_t)(dstStride * height));
		if (gta4lCopyBacks++ == 0)
			IOLog("gta4l legacy display: copy-back on, %ux%u stride %llu/%llu%s\n", (unsigned)width, (unsigned)height,
			    (unsigned long long)stride, (unsigned long long)dstStride, gpuBack ? " (gpu)" : "");
	} else if (!zeroSkip && backDesc && backDesc != memory && gta4lCopyBackSkips++ < 4) {
		IOLog("gta4l legacy display: copy-back skipped %ux%u stride %llu/%llu\n", (unsigned)width, (unsigned)height,
		    (unsigned long long)stride, (unsigned long long)dstStride);
	}
	if (backDesc != memory) {
		OSSafeReleaseNULL(backDesc);
		memory->retain();
		backDesc = memory;
		backStride = stride;
		backWidth = width;
		backHeight = height;
	}
}

static uint32_t gta4lDamageSwaps, gta4lDamageCut, gta4lDamageFull, gta4lDamageNone, gta4lDamageGap, gta4lDamageLogged;
static uint32_t gta4lDamageZeroSkip;
static uint64_t gta4lDamagePixels, gta4lDamageFrame;
static uint32_t gta4lDamageChecks, gta4lDamageCheckBad, gta4lDamageCheckLogs;

@CONCRETE@::SurfaceDamageState *
@CONCRETE@::damageSurfFind(IOMemoryDescriptor *desc)
{
	if (!desc) return nullptr;
	for (auto &entry : damageSurf) if (entry.desc == desc) return &entry;
	return nullptr;
}

@CONCRETE@::SurfaceDamageState *
@CONCRETE@::damageSurfTouch(IOMemoryDescriptor *desc)
{
	if (!desc) return nullptr;
	if (SurfaceDamageState *found = damageSurfFind(desc)) {
		found->use = ++damageSurfClock;
		return found;
	}
	SurfaceDamageState *slot = nullptr;
	for (auto &entry : damageSurf) if (!entry.desc) { slot = &entry; break; }
	if (!slot) {
		slot = &damageSurf[0];
		for (auto &entry : damageSurf) if (entry.use < slot->use) slot = &entry;
		OSSafeReleaseNULL(slot->desc);
	}
	*slot = SurfaceDamageState{};
	desc->retain();
	slot->desc = desc;
	slot->fullNeeded = true;
	slot->use = ++damageSurfClock;
	return slot;
}

void
@CONCRETE@::damageResetAll()
{
	damageSeq = 0;
	for (unsigned i = 0; i < 4; ++i) damagePrev[i] = 0;
	for (auto &entry : damageSurf) {
		if (!entry.desc) continue;
		entry.fullNeeded = true;
		for (unsigned i = 0; i < 4; ++i) entry.accRect[i] = 0;
	}
}

// Every swap validateSwap sees takes the next sequence number (rejected ones too: the compositor drew them, so the next
// swap's rectangle is not relative to the frame shown before).
void
@CONCRETE@::damageNote(const OriginalLegacySwapRequest *request)
{
	const uint32_t seq = ++damageNext ? damageNext : ++damageNext;
	const uint64_t at = mach_absolute_time();
	for (auto &entry : damageSeqs) if (entry.request == request) {
		entry.seq = seq;
		entry.at = at;
		return;
	}
	damageSeqs[damageCursor].request = request;
	damageSeqs[damageCursor].seq = seq;
	damageSeqs[damageCursor].at = at;
	damageCursor = (damageCursor + 1) % (sizeof(damageSeqs) / sizeof(damageSeqs[0]));
}

// gta4l-fb-damage: this swap's copy-back (back) and scanout copy (scan) rectangles, w == 0 for the whole frame; true when
// either is cut. Also notes the swap's own rectangle for damageCommit and logs the first gta4l-fb-damage-log swaps.
// With gta4l-fb-damage-hist=1, computes back from backTarget's accumulated damage history across up to 4 surfaces and sets
// *zeroSkip = true when backTarget needs zero copy-back.
bool
@CONCRETE@::damageRects(const OriginalLegacySwapRequest *request, uint32_t width, uint32_t height, uint32_t back[4],
    uint32_t scan[4], IOMemoryDescriptor *backTarget, bool *zeroSkip)
{
	auto bytes = reinterpret_cast<const unsigned char *>(request);
	for (unsigned i = 0; i < 4; ++i) back[i] = scan[i] = damageNow[i] = 0;
	if (zeroSkip) *zeroSkip = false;
	damageNowSeq = 0;
	for (auto &entry : damageSeqs) if (entry.request == request) damageNowSeq = entry.seq;
	bool emptyDirty = false;
	const bool dirty = gta4lRequestDirty(bytes, width, height, damageNow, &emptyDirty);
	if (!dirty) for (unsigned i = 0; i < 4; ++i) damageNow[i] = 0;
	damageNowValid = dirty || emptyDirty;
	const bool chained = damageNowSeq && damageSeq && damageNowSeq == damageSeq + 1;
	damageNowChained = chained;
	const bool periodic = optFbDamageFull && gta4lDamageSwaps % optFbDamageFull == optFbDamageFull - 1;
	const char *why = "cut";
	bool cut = false;
	bool zskip = false;
	if (optFbDamageHist && optFbDamage) {
		SurfaceDamageState *target = damageSurfFind(backTarget);
		if (!damageNowValid) why = "none";
		else if (!chained) why = "gap";
		else if (periodic) why = "full";
		else if (!target || target->fullNeeded) why = "full";
		else {
			uint32_t rect[4] = {target->accRect[0], target->accRect[1], target->accRect[2], target->accRect[3]};
			if (damageNow[2] && damageNow[3]) {
				if (rect[2] && rect[3]) gta4lRectUnion(rect, damageNow);
				else for (unsigned i = 0; i < 4; ++i) rect[i] = damageNow[i];
			}
			if (!rect[2] || !rect[3]) {
				why = "zero";
				zskip = true;
				if (zeroSkip) *zeroSkip = true;
				++gta4lDamageZeroSkip;
			} else {
				const uint32_t x1 = rect[0] + rect[2], right = x1 > ((width - 1) & ~15u) ? width : (x1 + 15) & ~15u;
				rect[0] &= ~15u;
				rect[2] = right - rect[0];
				for (unsigned i = 0; i < 4; ++i) {
					back[i] = rect[i];
					scan[i] = optFbDamage == 2 && !optFbFlip && optFlipAsync != 1 && damageGop ? rect[i] : 0;
				}
				cut = true;
			}
		}
	} else {
		if (!optFbDamage) why = "off";
		else if (!dirty || !damagePrev[2]) why = "none";
		else if (!chained) why = "gap";
		else if (periodic) why = "full";
		cut = why[0] == 'c';
		if (cut) {
			uint32_t rect[4] = {damageNow[0], damageNow[1], damageNow[2], damageNow[3]};
			gta4lRectUnion(rect, damagePrev);
			// Whole 16-pixel columns, as Gta4lGpuPresent.h gta4l_present_copy_rect cuts the GPU's copies.
			const uint32_t x1 = rect[0] + rect[2], right = x1 > ((width - 1) & ~15u) ? width : (x1 + 15) & ~15u;
			rect[0] &= ~15u;
			rect[2] = right - rect[0];
			for (unsigned i = 0; i < 4; ++i) {
				back[i] = rect[i];
				scan[i] = optFbDamage == 2 && !optFbFlip && optFlipAsync != 1 && damageGop ? rect[i] : 0;
			}
		}
	}
	if (optFbDamage) {
		++gta4lDamageSwaps;
		if (cut) ++gta4lDamageCut;
		else if (zskip) { /* counted in gta4lDamageZeroSkip; 0 copied pixels */ }
		else if (why[0] == 'n') ++gta4lDamageNone;
		else if (why[0] == 'g') ++gta4lDamageGap;
		else ++gta4lDamageFull;
		gta4lDamagePixels += zskip ? 0ull : (cut ? (uint64_t)back[2] * back[3] : (uint64_t)width * height);
		gta4lDamageFrame += (uint64_t)width * height;
	}
	if (gta4lDamageLogged < optFbDamageLog) {
		++gta4lDamageLogged;
		unsigned char valid = 0;
		int32_t raw[4] = {};
		memcpy(&valid, bytes + kRequestDirtyValid, 1);
		memcpy(raw, bytes + kRequestDirtyRect, sizeof(raw));
		IOLog("GTA4L-FB damage n=%u seq=%u/%u valid=%u raw=%d,%d,%d,%d back=%u,%u,%u,%u scan=%u %s\n", gta4lDamageLogged,
		    damageNowSeq, damageSeq, (unsigned)valid, raw[0], raw[1], raw[2], raw[3], back[0], back[1], back[2], back[3],
		    scan[2] ? 1u : 0u, why);
	}
	return cut;
}

// The swap damageRects looked at was presented: the next one chains on its rectangle. gop: the GOP framebuffer got it too.
// When backFailed is true (async copy-back failed), resets damageSeq and marks all other tracked surfaces fullNeeded.
void
@CONCRETE@::damageCommit(bool gop, IOMemoryDescriptor *presented, IOMemoryDescriptor *copiedBack, bool backFailed)
{
	if (backFailed) {
		damageSeq = 0;
		for (unsigned i = 0; i < 4; ++i) damagePrev[i] = 0;
	} else {
		damageSeq = damageNowSeq;
		for (unsigned i = 0; i < 4; ++i) damagePrev[i] = damageNow[i];
	}
	damageGop = gop;
	if (optDmgDbg && presented) {
		uint32_t gen = 0, running = 0;
		// The redraw shapes: this swap's rectangle joins every other surface's, and the presented surface's becomes its
		// drawShape. A swap without a usable rectangle, a gap or a failed copy-back leaves every shape unknown.
		const bool known = !backFailed && damageNowValid && damageNowChained;
		for (auto &entry : dmgDbg) {
			if (!entry.desc || entry.desc == presented) continue;
			if (!known) entry.sinceFull = true;
			else if (!entry.sinceFull && damageNow[2] && damageNow[3]) {
				if (entry.sinceDraw[2] && entry.sinceDraw[3]) gta4lRectUnion(entry.sinceDraw, damageNow);
				else for (unsigned i = 0; i < 4; ++i) entry.sinceDraw[i] = damageNow[i];
			}
		}
		if (DmgDbgSurface *d = dmgDbgFind(presented, true)) {
			++d->presents;
			d->presentSeq = damageNowSeq;
			d->drawFull = d->sinceFull || !known;
			for (unsigned i = 0; i < 4; ++i) d->drawShape[i] = d->sinceDraw[i];
			if (!d->drawFull && damageNow[2] && damageNow[3]) {
				if (d->drawShape[2] && d->drawShape[3]) gta4lRectUnion(d->drawShape, damageNow);
				else for (unsigned i = 0; i < 4; ++i) d->drawShape[i] = damageNow[i];
			}
			d->sinceFull = false;
			for (unsigned i = 0; i < 4; ++i) d->sinceDraw[i] = 0;
		}
		if (copiedBack && !backFailed) {
			if (DmgDbgSurface *d = dmgDbgFind(copiedBack, true)) {
				(void)gta4l_gpu_surface_producer(copiedBack, &gen, &running);
				d->backSeq = damageNowSeq;
				d->backGen = gen;
				d->backFrom = (uint16_t)(((uintptr_t)presented >> 4) & 0xffffu);
			}
			dmgPrevBack = copiedBack;
		}
	}
	if (optFbDamageHist && presented) {
		SurfaceDamageState *cur = damageSurfTouch(presented);
		const bool validStep = !backFailed && damageNowValid && damageNowChained;
		for (auto &entry : damageSurf) {
			if (!entry.desc || entry.desc == presented) continue;
			if (!backFailed && copiedBack && entry.desc == copiedBack) {
				entry.fullNeeded = false;
				entry.lastSeq = damageNowSeq;
				for (unsigned i = 0; i < 4; ++i) entry.accRect[i] = 0;
			} else if (!validStep) {
				entry.fullNeeded = true;
				for (unsigned i = 0; i < 4; ++i) entry.accRect[i] = 0;
			} else if (!entry.fullNeeded && damageNow[2] && damageNow[3]) {
				if (entry.accRect[2] && entry.accRect[3]) gta4lRectUnion(entry.accRect, damageNow);
				else for (unsigned i = 0; i < 4; ++i) entry.accRect[i] = damageNow[i];
			}
		}
		if (cur && optFbDamageHist == 2) {
			// The compositor surely redrew only this swap's own rectangle in the presented surface. What the surface missed
			// while another one was presented (accRect: three or more surfaces in rotation) stays until a copy-back into it
			// covers it, unless this rectangle covers it now; an unknown surface (fullNeeded) stays unknown and gets a whole
			// copy once it is the copy-back target. With 1 both were dropped here, one swap before the history was used, so
			// a surface left stale in a region (gpu113-gpu115: two of every three checks failing at one spot) stayed stale.
			cur->lastSeq = damageNowSeq;
			const uint32_t *a = cur->accRect, *d = damageNow;
			if (validStep && a[2] && a[3] && d[2] && d[3] && d[0] <= a[0] && d[1] <= a[1] &&
			    d[0] + d[2] >= a[0] + a[2] && d[1] + d[3] >= a[1] + a[3])
				for (unsigned i = 0; i < 4; ++i) cur->accRect[i] = 0;
			if (!validStep) {
				cur->fullNeeded = true;
				for (unsigned i = 0; i < 4; ++i) cur->accRect[i] = 0;
			}
		} else if (cur) {
			cur->fullNeeded = false;
			cur->lastSeq = damageNowSeq;
			for (unsigned i = 0; i < 4; ++i) cur->accRect[i] = 0;
		}
	}
	if (optFbDamage && gta4lDamageSwaps && (gta4lDamageSwaps & 255u) == 0 && gta4lDamageFrame) {
		IOLog("GTA4L-FB damage sum swaps=%u cut=%u full=%u none=%u gap=%u zero_skip=%u copied_pct=%llu checks=%u bad=%u\n",
		    gta4lDamageSwaps, gta4lDamageCut, gta4lDamageFull, gta4lDamageNone, gta4lDamageGap, gta4lDamageZeroSkip,
		    (unsigned long long)(gta4lDamagePixels * 100 / gta4lDamageFrame), gta4lDamageChecks, gta4lDamageCheckBad);
		gta4lDamagePixels = gta4lDamageFrame = 0;
	}
}

// gta4l-fb-damage-check=1 (diagnostic): outside rect, this frame must equal the previous one, which the copy-back target still
// holds. Every 8th row is compared (cleaning D-cache lines when invalidate is true; false for uncached/WC RO mappings); the
// first differing pixels are logged. whole: a rectangle with w == 0 excludes nothing (gta4l-fb-dmg-dbg=2's check of a swap
// the history would not have copied). detail (gta4l-fb-dmg-dbg): every sampled row is scanned to its end, and differing
// pixels are split into RGB ones and alpha-only ones (BGRA8: alpha is the top byte), each marked in the frame audit's 8x10
// tile grid (bit ty * 8 + tx); returns whether the frame differed.
struct Gta4lDamageDetail {
	uint32_t rgbRows = 0, alphaRows = 0;
	uint64_t tiles = 0, alphaTiles = 0;   // tiles 0-63
	uint32_t tilesHi = 0, alphaTilesHi = 0;   // tiles 64-79
};
static uint32_t gta4lDmgDbgRgb, gta4lDmgDbgAlpha, gta4lDmgDbgLogs, gta4lDmgDbgSame, gta4lDmgDbgLastF;
// gta4l-fb-dmg-dbg: failing checks by where their RGB tiles lie against the two surfaces' redraw shapes (DmgDbgSurface): some
// tile outside both (unreached), else some inside the frame's surface's shape (redrawn_src), else inside the previous one's.
static uint32_t gta4lDmgDbgUnreached, gta4lDmgDbgRedrawnSrc, gta4lDmgDbgRedrawnDst;
// The frame audit's 8x10 tiles (bit ty * 8 + tx) a rectangle touches; full: all 80.
static void
gta4lTileMask(const uint32_t rect[4], bool full, uint32_t width, uint32_t height, uint64_t *lo, uint32_t *hi)
{
	*lo = 0;
	*hi = 0;
	if (full) {
		*lo = ~0ull;
		*hi = 0xffffu;
		return;
	}
	if (!rect[2] || !rect[3] || !width || !height || rect[0] >= width || rect[1] >= height) return;
	const uint32_t x1 = rect[0] + rect[2] > width ? width : rect[0] + rect[2];
	const uint32_t y1 = rect[1] + rect[3] > height ? height : rect[1] + rect[3];
	for (uint32_t ty = rect[1] * 10u / height; ty <= (y1 - 1) * 10u / height; ++ty)
		for (uint32_t tx = rect[0] * 8u / width; tx <= (x1 - 1) * 8u / width; ++tx) {
			const uint32_t t = ty * 8u + tx;
			if (t < 64) *lo |= 1ull << t;
			else *hi |= 1u << (t - 64);
		}
}
static uint64_t gta4lDmgDbgLastTiles;
static uint32_t gta4lDmgDbgLastTilesHi;
static bool
gta4lDamageCheck(const unsigned char *frame, const unsigned char *previous, uint64_t stride,
    uint64_t previousStride, uint32_t width, uint32_t height,
    const uint32_t rect[4], bool invalidate = true, bool whole = false, Gta4lDamageDetail *detail = nullptr)
{
	if (!frame || !previous || (!rect[2] && !whole) || width < 8 || height < 10) return false;
	++gta4lDamageChecks;
	uint32_t bad = 0, badRow = 0, badColumn = 0;
	for (uint32_t y = 0; y < height; y += 8) {
		const uint32_t *a = reinterpret_cast<const uint32_t *>(frame + (uint64_t)y * stride);
		const uint32_t *b = reinterpret_cast<const uint32_t *>(previous + (uint64_t)y * previousStride);
		if (invalidate) {
			FlushPoC_DcacheRegion((uintptr_t)a, (size_t)width * 4);
			FlushPoC_DcacheRegion((uintptr_t)b, (size_t)width * 4);
		}
		const bool inside = rect[2] && y >= rect[1] && y < rect[1] + rect[3];
		bool rowBad = false, rowRgb = false, rowAlpha = false;
		for (uint32_t x = 0; x < width; ++x) {
			if (inside && x >= rect[0] && x < rect[0] + rect[2]) {
				x = rect[0] + rect[2] - 1;
				continue;
			}
			const uint32_t diff = a[x] ^ b[x];
			if (!diff) continue;
			if (!rowBad) {
				rowBad = true;
				if (!bad++) {
					badRow = y;
					badColumn = x;
				}
			}
			if (!detail) break;
			const uint32_t t = (y * 10u / height) * 8u + x * 8u / width;
			if (diff & 0x00ffffffu) {
				rowRgb = true;
				if (t < 64) detail->tiles |= 1ull << t;
				else detail->tilesHi |= 1u << (t - 64);
			} else {
				rowAlpha = true;
				if (t < 64) detail->alphaTiles |= 1ull << t;
				else detail->alphaTilesHi |= 1u << (t - 64);
			}
		}
		if (detail) {
			detail->rgbRows += rowRgb;
			detail->alphaRows += rowAlpha && !rowRgb;
		}
	}
	if (!bad) return false;
	++gta4lDamageCheckBad;
	if (gta4lDamageCheckLogs++ < 16)
		IOLog("GTA4L-FB damage check f=%u rows=%u first=%u,%u rect=%u,%u,%u,%u\n", gta4lDamageChecks, bad, badColumn, badRow,
		    rect[0], rect[1], rect[2], rect[3]);
	return true;
}

@CONCRETE@::DmgDbgSurface *
@CONCRETE@::dmgDbgFind(IOMemoryDescriptor *desc, bool add)
{
	if (!desc) return nullptr;
	for (auto &entry : dmgDbg) if (entry.desc == desc) {
		entry.use = ++dmgDbgClock;
		return &entry;
	}
	if (!add) return nullptr;
	DmgDbgSurface *slot = &dmgDbg[0];
	for (auto &entry : dmgDbg) if (entry.use < slot->use) slot = &entry;
	*slot = DmgDbgSurface{};
	slot->desc = desc;
	slot->use = ++dmgDbgClock;
	return slot;
}

// The damage check of this swap (frame: its surface srcDesc, previous: the copy-back target dstDesc). gta4l-fb-dmg-dbg=1 logs a
// failing check (the first 48): the check, the control arm, RGB and alpha-only sampled rows, their tiles, whether the RGB tiles
// equal the previous failing check's (stable alternating content rather than a new change) and which check that was; then per
// surface (src, dst) its tag, presentations, last presented swap, the swap of the last copy-back into it, the producer
// generation then and the tag of that copy's source, and from Adreno740's producer table now whether the compositor wrote it
// after that copy (w: the first write the copy had to precede) and whether its last write still runs (r); pb: the previous
// copy-back target; then this swap's own rectangle (own), both surfaces' redraw shapes (shape: the frame's surface's, the
// target's at its presentation; F unknown), the differing RGB tiles inside the frame's shape and inside only the target's
// (in) and outside both (out). Every 256th check also logs `GTA4L-FB dmgdbg sum` (failing checks with RGB differences,
// alpha-only ones, RGB ones on the same tiles as the previous failing check, and the failing RGB checks by redraw shape:
// redrawn_src, redrawn_dst, unreached).
void
@CONCRETE@::damageCheckRun(const void *frame, const void *previous, IOMemoryDescriptor *srcDesc, IOMemoryDescriptor *dstDesc,
    uint64_t stride, uint64_t previousStride, uint32_t width, uint32_t height, const uint32_t rect[4], bool invalidate)
{
	const bool whole = (optDmgDbg & 2) != 0;
	Gta4lDamageDetail detail;
	const bool bad = gta4lDamageCheck(reinterpret_cast<const unsigned char *>(frame),
	    reinterpret_cast<const unsigned char *>(previous), stride, previousStride, width, height, rect, invalidate,
	    whole, optDmgDbg ? &detail : nullptr);
	if (!optDmgDbg) return;
	if (bad) {
		if (detail.rgbRows) ++gta4lDmgDbgRgb;
		else ++gta4lDmgDbgAlpha;
		const bool same = detail.rgbRows && detail.tiles == gta4lDmgDbgLastTiles && detail.tilesHi == gta4lDmgDbgLastTilesHi;
		gta4lDmgDbgSame += same;
		// Where QuartzCore last redrew each surface, from the reported rectangles: the frame's surface over everything since its
		// previous presentation and this swap's own rectangle (damageNow), the copy-back target at its own presentation. A
		// differing tile inside the frame's shape but outside this swap's rectangle was redrawn this frame with other pixels
		// than the previous frame shows there, without being reported as changed; one outside both shapes was redrawn by
		// neither, so the difference is older than both renders (the copy-back history, or drawing outside the rectangles).
		uint32_t srcShape[4] = {}, dstShape[4] = {};
		bool srcFull = true, dstFull = true;
		if (const DmgDbgSurface *d = dmgDbgFind(srcDesc, false)) {
			srcFull = d->sinceFull || !damageNowValid || !damageNowChained;
			for (unsigned i = 0; i < 4; ++i) srcShape[i] = d->sinceDraw[i];
			if (!srcFull && damageNow[2] && damageNow[3]) {
				if (srcShape[2] && srcShape[3]) gta4lRectUnion(srcShape, damageNow);
				else for (unsigned i = 0; i < 4; ++i) srcShape[i] = damageNow[i];
			}
		}
		if (const DmgDbgSurface *d = dmgDbgFind(dstDesc, false)) {
			dstFull = d->drawFull;
			for (unsigned i = 0; i < 4; ++i) dstShape[i] = d->drawShape[i];
		}
		uint64_t srcLo = 0, dstLo = 0;
		uint32_t srcHi = 0, dstHi = 0;
		gta4lTileMask(srcShape, srcFull, width, height, &srcLo, &srcHi);
		gta4lTileMask(dstShape, dstFull, width, height, &dstLo, &dstHi);
		const uint64_t inSrcLo = detail.tiles & srcLo, inDstLo = detail.tiles & dstLo & ~srcLo;
		const uint32_t inSrcHi = detail.tilesHi & srcHi, inDstHi = detail.tilesHi & dstHi & ~srcHi;
		const uint64_t outLo = detail.tiles & ~(srcLo | dstLo);
		const uint32_t outHi = detail.tilesHi & ~(srcHi | dstHi) & 0xffffu;
		if (detail.rgbRows) {
			if (outLo || outHi) ++gta4lDmgDbgUnreached;
			else if (inSrcLo || inSrcHi) ++gta4lDmgDbgRedrawnSrc;
			else ++gta4lDmgDbgRedrawnDst;
		}
		if ((optDmgDbg & 1) && gta4lDmgDbgLogs < 48) {
			++gta4lDmgDbgLogs;
			uint32_t v[2][8] = {};
			IOMemoryDescriptor *const descs[2] = {srcDesc, dstDesc};
			for (unsigned k = 0; k < 2; ++k) {
				uint32_t gen = 0, running = 0;
				const int known = gta4l_gpu_surface_producer(descs[k], &gen, &running);
				v[k][0] = (uint32_t)(((uintptr_t)descs[k] >> 4) & 0xffffu);
				if (const DmgDbgSurface *d = dmgDbgFind(descs[k], false)) {
					v[k][1] = d->presents;
					v[k][2] = d->presentSeq;
					v[k][3] = d->backSeq;
					v[k][4] = d->backGen;
					v[k][5] = d->backFrom;
					v[k][6] = known && d->backSeq && gen != d->backGen;
				}
				v[k][7] = known ? running : 2u;
			}
			IOLog("GTA4L-FB dmgdbg f=%u ctl=%u rgb=%u alpha=%u tiles=%04x%016llx atiles=%04x%016llx same=%u/%u "
			    "rect=%u,%u,%u,%u src=%04x/%u/%u/%u/%u/%04x/w%u/r%u dst=%04x/%u/%u/%u/%u/%04x/w%u/r%u pb=%04x "
			    "own=%u,%u,%u,%u shape=%u,%u,%u,%u%s/%u,%u,%u,%u%s in=%04x%016llx/%04x%016llx out=%04x%016llx\n",
			    gta4lDamageChecks, (optDmgDbg & 2) ? 1u : 0u, detail.rgbRows, detail.alphaRows, detail.tilesHi,
			    (unsigned long long)detail.tiles, detail.alphaTilesHi, (unsigned long long)detail.alphaTiles, same ? 1u : 0u,
			    gta4lDmgDbgLastF, rect[0], rect[1], rect[2], rect[3], v[0][0], v[0][1], v[0][2], v[0][3], v[0][4], v[0][5],
			    v[0][6], v[0][7], v[1][0], v[1][1], v[1][2], v[1][3], v[1][4], v[1][5], v[1][6], v[1][7],
			    (unsigned)(((uintptr_t)dmgPrevBack >> 4) & 0xffffu), damageNow[0], damageNow[1], damageNow[2], damageNow[3],
			    srcShape[0], srcShape[1], srcShape[2], srcShape[3], srcFull ? "F" : "", dstShape[0], dstShape[1], dstShape[2],
			    dstShape[3], dstFull ? "F" : "", inSrcHi, (unsigned long long)inSrcLo, inDstHi, (unsigned long long)inDstLo,
			    outHi, (unsigned long long)outLo);
		}
		if (detail.rgbRows) {
			gta4lDmgDbgLastTiles = detail.tiles;
			gta4lDmgDbgLastTilesHi = detail.tilesHi;
			gta4lDmgDbgLastF = gta4lDamageChecks;
		}
	}
	static uint32_t sumAt;
	if (gta4lDamageChecks && (gta4lDamageChecks & 255u) == 0 && gta4lDamageChecks != sumAt && (sumAt = gta4lDamageChecks))
		IOLog("GTA4L-FB dmgdbg sum checks=%u bad=%u rgb=%u alpha_only=%u same=%u ctl=%u hist=%u redrawn_src=%u redrawn_dst=%u "
		    "unreached=%u\n", gta4lDamageChecks, gta4lDamageCheckBad, gta4lDmgDbgRgb, gta4lDmgDbgAlpha, gta4lDmgDbgSame,
		    (optDmgDbg & 2) ? 1u : 0u, optFbDamageHist, gta4lDmgDbgRedrawnSrc, gta4lDmgDbgRedrawnDst, gta4lDmgDbgUnreached);
}

void
@CONCRETE@::publishOneLayer()
{
	OSDictionary *layers = OSDictionary::withCapacity(1);
	OSNumber *count = OSNumber::withNumber(1ULL, 32);
	if (layers && count && layers->setObject("MaxNumLayers", count))
		setProperty("IOMFBNumLayers", layers);
	OSSafeReleaseNULL(count);
	OSSafeReleaseNULL(layers);
}

int
@CONCRETE@::swap_submit(const OriginalLegacySwapRequest *request)
{
	static unsigned logs;
	static unsigned evLogs;
	// 22H390 IOMobileFramebufferLegacy::swap_submit (0xfffffff004c20408) takes the 0x514-byte user IOMFBSwap struct and
	// does not copy user +0x50 (waitValue[4]) or +0x2a8 (eventPort[4]) into the kernel request. gta4l-fb-event-log=N
	// observes those raw user fields on entry before forwarding to the original implementation.
	if (optFbEventLog && request && evLogs < optFbEventLog) {
		const unsigned char *u = reinterpret_cast<const unsigned char *>(request);
		uint32_t swapId = 0, surf0 = 0, upd = 0, evPort0 = 0;
		uint64_t waitVal0 = 0;
		memcpy(&swapId, u + 0x98, sizeof(swapId));
		memcpy(&surf0, u + 0x9c, sizeof(surf0));
		memcpy(&upd, u + 0x14c, sizeof(upd));
		memcpy(&evPort0, u + 0x2a8, sizeof(evPort0));
		memcpy(&waitVal0, u + 0x50, sizeof(waitVal0));
		++evLogs;
		IOLog("GTA4L-FB event n=%u swap=%u surf0=%u upd=%08x ev0=%08x val0=%llu\n",
		    evLogs, swapId, surf0, upd, evPort0, (unsigned long long)waitVal0);
	}
	if (logs >= 4) return gta4l_original_swap_submit(this, request);
	logs++;
	IOLog("gta4l legacy display: swap_submit %p\n", request);
	int result = gta4l_original_swap_submit(this, request);
	IOLog("gta4l legacy display: swap_submit %p -> 0x%x\n",
	    request, (unsigned)result);
	return result;
}

int
@CONCRETE@::setPowerStateRequest(uint64_t powerState, uint64_t flags)
{
	static bool seen;
	static bool panelParsed;
	static uint64_t lastPower;
	static uint32_t panelPower = 1;
	unsigned ready = (unsigned)(reinterpret_cast<const unsigned char *>(this)[kDisplayReady]);
	int result = gta4l_original_power_request(this, powerState, flags);
	int panel = -1;
	if (!panelParsed) {
		panelParsed = true;
		(void)PE_parse_boot_argn("gta4l-panel-power", &panelPower,
		    sizeof(panelPower));
	}
	if (panelPower == 1u) {
		panel = (powerState == 0u) ? gta4l_dsi_panel_sleep() :
		    gta4l_dsi_panel_wake();
	}
	if (result != 0 || !seen || powerState != lastPower ||
	    (panel >= 0 && panel == 0)) {
		IOLog("gta4l legacy display: power request %llu flags %llu ready %u -> 0x%x panel=%d\n",
		    (unsigned long long)powerState, (unsigned long long)flags,
		    ready, (unsigned)result, panel);
		seen = true;
		lastPower = powerState;
	}
	return result;
}

int
@CONCRETE@::applyStateRequest(void *request, bool wait)
{
	uint32_t skipRequested = 0, requested = 0, skipPowered = 0, powered = 0;
	unsigned changed = 0;
	if (request) {
		memcpy(&skipRequested, request, 4);
		memcpy(&requested, reinterpret_cast<const char *>(request) + 4, 4);
		memcpy(&skipPowered, reinterpret_cast<const char *>(request) + 8, 4);
		memcpy(&powered, reinterpret_cast<const char *>(request) + 12, 4);
		memcpy(&changed, reinterpret_cast<const char *>(request) + 16, 1);
	}
	int result = gta4l_apply_state_request(this, request, wait);
	auto self = reinterpret_cast<const unsigned char *>(this);
	uint32_t nowRequested = 0, nowPowered = 0;
	memcpy(&nowRequested, self + kDisplayRequested, sizeof(nowRequested));
	memcpy(&nowPowered, self + kDisplayPowered, sizeof(nowPowered));
	static bool seen;
	static uint32_t lastRequested, lastPowered;
	if (result != 0 || !seen || changed || nowRequested != lastRequested ||
	    nowPowered != lastPowered) {
		IOLog("gta4l legacy display: applyState skipReq=%u req=%u skipPow=%u pow=%u chg=%u wait=%u -> 0x%x state req=%u pow=%u\n",
		    skipRequested, requested, skipPowered, powered, changed,
		    wait ? 1 : 0, (unsigned)result, nowRequested, nowPowered);
		seen = true;
		lastRequested = nowRequested;
		lastPowered = nowPowered;
	}
	return result;
}

void
@CONCRETE@::create_default_fb_surface()
{
	auto self = reinterpret_cast<unsigned char *>(this);
	/* Keep the original slot's fixed parameter-block initialization, then
	 * build the surface through the standard IOSurfaceRoot properties path.
	 * The original PurpleGfxMem path expects a /vram region this provider
	 * does not publish and dereferences its null region in layout_buffers. */
	bzero(self + 0x130, 0x514);
	*reinterpret_cast<uint32_t *>(self + 0x27c) = 0xffffffffU;
	*reinterpret_cast<uint32_t *>(self + 0x280) = 0xffffffffU;
	memcpy(self + 0x644, self + 0x130, 0x514);
	bzero(self + 0xb58, 0x588);
	uint32_t width = 0, height = 0;
	gta4l_get_display_dimensions(this, &width, &height);
	if (!primary || !bootMapping || !width || !height) return;
	OSObject *existing = nullptr;
	memcpy(&existing, self + kDisplayDefaultSurface, sizeof(existing));
	if (existing) return;
	OSObject *root = nullptr;
	memcpy(&root, self + kDisplaySurfaceRoot, sizeof(root));
	if (!root) {
		IOLog("gta4l legacy display: default surface has no root\n");
		return;
	}
	const uint64_t stride = ((uint64_t)width * 4 + 127) & ~(uint64_t)127;
	const uint64_t bytes = (stride * height + 4095) & ~(uint64_t)4095;
	OSDictionary *properties = OSDictionary::withCapacity(6);
	const char *keys[] = {
		"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerRow",
		"IOSurfaceBytesPerElement", "IOSurfacePixelFormat",
		"IOSurfaceAllocSize",
	};
	const uint64_t values[] = {
		width, height, stride, 4, 0x42475241U, bytes,
	};
	bool valid = properties != nullptr;
	for (unsigned i = 0; i < 6 && valid; ++i) {
		OSNumber *number = OSNumber::withNumber(values[i], 64);
		valid = number && properties->setObject(keys[i], number);
		OSSafeReleaseNULL(number);
	}
	OSObject *surface = valid
	    ? native_legacy_surface_create(root, nullptr, properties) : nullptr;
	OSSafeReleaseNULL(properties);
	if (!surface) {
		IOLog("gta4l legacy display: default surface factory failed\n");
		return;
	}
	IOReturn status = native_legacy_surface_allocate(surface);
	IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
	valid = status == kIOReturnSuccess && memory &&
	    memory->getLength() >= bytes &&
	    native_legacy_surface_width(surface) == width &&
	    native_legacy_surface_height(surface) == height &&
	    native_legacy_surface_stride(surface) == stride &&
	    native_legacy_surface_format(surface) == 0x42475241U &&
	    native_legacy_surface_planes(surface) == 0;
	IOLog("gta4l legacy display: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\n",
	    surface, status, valid ? 1 : 0, (unsigned)width,
	    (unsigned)height, (unsigned long long)stride,
	    (unsigned long long)bytes);
	if (!valid) {
		surface->release();
		return;
	}
	memcpy(self + kDisplayDefaultSurface, &surface, sizeof(surface));
}

// IOMobileFramebufferLegacy slot 187 (user-client selector 53): iPadOS changes its Display Zoom canvas
// (swap source rectangle) and MobileGestalt preferences; the panel/display geometry stays physical so
// the next compositor restart submits the zoomed source to the panel-sized swap, where VIG0 scales it.
int
@CONCRETE@::setCanvasSize(uint32_t width, uint32_t height)
{
	IOLog("gta4l legacy display: canvas request selector53 %ux%u (panel %ux%u)\n",
	    (unsigned)width, (unsigned)height, (unsigned)physicalWidth,
	    (unsigned)physicalHeight);
	return 0;
}

// Kept as an owned slot for the 22H390 vtable; canvas geometry is established by each validated swap.
void
@CONCRETE@::applyPendingCanvas()
{
}

void
@CONCRETE@::announcePoweredByFirmware()
{
	struct StateRequest {
		uint32_t skipRequested, requested, skipPowered, powered;
		uint8_t changed;
		uint8_t pad[11];
	};
	StateRequest request = {1, 0, 0, 1, 1, {}};
	IOLog("gta4l legacy display: announce powered by firmware\n");
	gta4l_apply_state_request(this, &request, false);
}

bool
@CONCRETE@::startDisplay(IOService *provider)
{
	if (!@CLASS@::start(provider)) return false;
	if (primary && bootMapping) announcePoweredByFirmware();
	unsigned enabled = 1;
	PE_parse_boot_argn("offline-legacy-pm", &enabled, sizeof(enabled));
	if (!enabled) return true;
	unsigned phase = 4;
	PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
	if (enabled != 1 || phase != 4 || !provider || !bootMapping || !primary) {
		@CLASS@::stop(provider);
		return false;
	}
	static IOPMPowerState states[2] = {};
	states[0].version = states[1].version = 1;
	states[1].capabilityFlags = kIOPMDeviceUsable;
	PMinit();
	logicalPM = initialized;
	if (!logicalPM) {
		@CLASS@::stop(provider);
		return false;
	}
	provider->joinPMtree(this);
	IOReturn status = registerPowerDriver(this, states, 2);
	if (status == kIOReturnSuccess) status = changePowerStateToPriv(1);
	if (status != kIOReturnSuccess) {
		PMstop();
		logicalPM = false;
		@CLASS@::stop(provider);
		return false;
	}
	return true;
}

bool
@CONCRETE@::start(IOService *provider)
{
	parseFrameOptions();
	if (!startDisplay(provider)) return false;
	auto self = reinterpret_cast<const unsigned char *>(this);
	unsigned online = 0, fixed = 0, ready = 0;
	uint32_t requested = 0, powered = 0;
	const void *defaultSurface = nullptr;
	memcpy(&online, self + kDisplayOnline, 1);
	memcpy(&fixed, self + kDisplayFixedRefresh, 1);
	memcpy(&ready, self + kDisplayReady, 1);
	memcpy(&requested, self + kDisplayRequested, sizeof(requested));
	memcpy(&powered, self + kDisplayPowered, sizeof(powered));
	memcpy(&defaultSurface, self + kDisplayDefaultSurface,
	    sizeof(defaultSurface));
	IOLog("gta4l legacy display: state online=%u fixed=%u ready=%u requested=%u powered=%u default=%p\n",
	    online, fixed, ready, requested, powered, defaultSurface);
	publishOneLayer();
	startVsync();
	return true;
}

void
@CONCRETE@::stop(IOService *provider)
{
	if (optFbFlip) gta4l_gpu_flip_to_gop();
	stopVsync();
	releaseSources();
	transferred = false;
	for (auto &entry : validated) entry = nullptr;
	if (logicalPM) {
		PMstop();
		logicalPM = false;
	}
	primary = false;
	@CLASS@::stop(provider);
	OSSafeReleaseNULL(bootMapping);
}

void
@CONCRETE@::free()
{
	stopVsync();
	releaseSources();
	if (logicalPM) {
		PMstop();
		logicalPM = false;
	}
	primary = false;
	OSSafeReleaseNULL(bootMapping);
	@CLASS@::free();
}

IOReturn
@CONCRETE@::setPowerState(unsigned long ordinal, IOService *device)
{
	IOLog("gta4l legacy display: setPowerState ordinal=%lu logicalPM=%u\n",
	    ordinal, logicalPM ? 1 : 0);
	if (!logicalPM) return @CLASS@::setPowerState(ordinal, device);
	if (ordinal > 1 || !bootMapping) return kIOReturnUnsupported;
	return @CLASS@::setPowerState(ordinal, device);
}

bool
@CONCRETE@::isMainDisplay()
{
	return primary;
}

bool
@CONCRETE@::isDisplayPowered()
{
	uint32_t powered = 0;
	memcpy(&powered,
	    reinterpret_cast<const unsigned char *>(this) + kDisplayPowered,
	    sizeof(powered));
	return powered != 0;
}

IOReturn
@CONCRETE@::getDotPitch(uint32_t *pitch)
{
	if (!pitch) return kIOReturnBadArgument;
	*pitch = 0;
	return kIOReturnNotFound;
}

IOReturn
@CONCRETE@::supportedFrameInfo(uint32_t index, uint32_t *count, char *key,
    uint32_t *mask)
{
	(void)index;
	if (!count || !key || !mask) return kIOReturnBadArgument;
	*count = 0;
	*mask = 0;
	bzero(key, 64);
	return kIOReturnUnsupported;
}

IOReturn
@CONCRETE@::collectCompletionReports(uint32_t swapID, void *output,
    uint32_t *count, uint32_t flags)
{
	(void)swapID;
	(void)output;
	(void)flags;
	if (count) *count = 0;
	return kIOReturnUnsupported;
}

bool
@CONCRETE@::cancelSwapsAfterTimeout()
{
	for (auto &entry : validated) entry = nullptr;
	transferred = false;
	asyncRequest = nullptr;   // a flip still in flight finishes without retiring anything
	return true;
}

static bool gta4lRefreshAttributes(unsigned hz, unsigned fixed)
{
	return hz >= 15 && hz <= 240 && (hz != 60 || fixed == 1);
}

bool
@CONCRETE@::getRefreshAttributes(uint64_t *words, bool fixed)
{
	if (!gta4l_get_refresh_attributes(this, words, fixed) || !words)
		return false;
	if (!gta4lRefreshAttributes(optVsyncHz, optVsyncFixed)) return true;
	const unsigned hz = optVsyncHz;
	const uint64_t interval = (1ull << 32) / hz;
	uint64_t machTime = 0;
	nanoseconds_to_absolutetime(interval * 1000000000ull >> 32, &machTime);
	words[0] = interval;
	words[1] = machTime;
	if (fixed || optVsyncFixed == 1) {
		words[2] = interval;
		words[3] = machTime;
	}
	return true;
}

bool
@CONCRETE@::vsyncWanted() const
{
	const void *head = nullptr;
	memcpy(&head, reinterpret_cast<const unsigned char *>(this) + @VSYNC_CLIENTS@,
	    sizeof(head));
	return head != nullptr;
}

void
@CONCRETE@::armVsync()
{
	if (vsyncSource && vsyncWanted()) hwVsyncWanted = true;
	if (!vsyncTimer || vsyncArmed || !vsyncWanted()) return;
	vsyncArmed = true;
	vsyncNext = mach_absolute_time() + vsyncInterval;
	vsyncTimer->wakeAtTime(vsyncNext);
}

void
@CONCRETE@::vsyncFired(OSObject *owner, IOTimerEventSource *timer)
{
	(void)timer;
	static_cast<@CONCRETE@ *>(owner)->vsyncTick();
}

void
@CONCRETE@::vsyncTick()
{
	vsyncArmed = false;
	auto self = reinterpret_cast<unsigned char *>(this);
	if (!vsyncTimer) return;
	if (!vsyncWanted()) return;
	const uint64_t now = mach_absolute_time();
	// gta4l-dpu-vsync: while the hardware vsync delivers, the timer only checks on it, every third interval.
	if (hwVsyncLive(now)) {
		vsyncNext = now + 3 * vsyncInterval;
		vsyncArmed = true;
		vsyncTimer->wakeAtTime(vsyncNext);
		return;
	}
	native_legacy_vsync_notify(this, now, mach_continuous_time(),
	                           vsyncInterval);
	vsyncNext += vsyncInterval;
	if (vsyncNext <= now) vsyncNext = now + vsyncInterval;
	vsyncArmed = true;
	vsyncTimer->wakeAtTime(vsyncNext);
}

void
@CONCRETE@::startVsync()
{
	unsigned hz = optVsyncHz;
	if (!hz || hz > 240 || !primary || !bootMapping || vsyncTimer) return;
	IOWorkLoop *loop = getWorkLoop();
	if (!loop) return;
	IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(
	    this, &@CONCRETE@::vsyncFired);
	if (!timer) return;
	if (loop->addEventSource(timer) != kIOReturnSuccess) {
		timer->release();
		return;
	}
	nanoseconds_to_absolutetime(1000000000ull / hz, &vsyncInterval);
	vsyncHz = hz;
	vsyncTimer = timer;
	IOLog("gta4l legacy display: vsync timer %u Hz\n", hz);
	if (optDpuVsync == 1) {
		IOInterruptEventSource *source = IOInterruptEventSource::interruptEventSource(this, &@CONCRETE@::hwVsyncFired);
		if (source && loop->addEventSource(source) == kIOReturnSuccess) {
			vsyncSource = source;
			const int asked = gta4l_dpu_vsync_register(&@CONCRETE@::hwVsync, this);
			IOLog("gta4l legacy display: hardware vsync hook asked=%d\n", asked);
		} else {
			OSSafeReleaseNULL(source);
		}
	}
	loop->runAction([](OSObject *owner, void *, void *, void *, void *)
	    -> IOReturn {
		static_cast<@CONCRETE@ *>(owner)->armVsync();
		return kIOReturnSuccess;
	}, this);
}

void
@CONCRETE@::stopVsync()
{
	if (vsyncSource) {
		hwVsyncWanted = false;
		gta4l_dpu_vsync_register(nullptr, nullptr);
		if (IOWorkLoop *loop = getWorkLoop()) loop->removeEventSource(vsyncSource);
		OSSafeReleaseNULL(vsyncSource);
	}
	vsyncArmed = false;
	if (!vsyncTimer) return;
	vsyncTimer->cancelTimeout();
	if (IOWorkLoop *loop = getWorkLoop()) loop->removeEventSource(vsyncTimer);
	OSSafeReleaseNULL(vsyncTimer);
}

// A hardware vsync within the last two intervals.
bool
@CONCRETE@::hwVsyncLive(uint64_t now) const
{
	const uint64_t last = hwVsyncAbs;
	return vsyncSource && last && now >= last && now - last < 2 * vsyncInterval;
}

// In the MDSS interrupt: the vsync's times, and the work loop signalled while vsync clients want it.
void
@CONCRETE@::hwVsync(void *ctx, uint64_t abs, uint64_t cont)
{
	auto self = static_cast<@CONCRETE@ *>(ctx);
	self->hwVsyncCont = cont;
	self->hwVsyncAbs = abs;
	if (self->hwVsyncWanted && self->vsyncSource)
		self->vsyncSource->interruptOccurred(nullptr, nullptr, 0);
}

void
@CONCRETE@::hwVsyncFired(OSObject *owner, IOInterruptEventSource *source, int count)
{
	(void)source;
	(void)count;
	auto self = static_cast<@CONCRETE@ *>(owner);
	if (!self->vsyncWanted()) {
		self->hwVsyncWanted = false;
		return;
	}
	native_legacy_vsync_notify(self, self->hwVsyncAbs, self->hwVsyncCont,
	                           self->vsyncInterval);
}

bool
@CONCRETE@::startHardware()
{
	unsigned enabled = 1;
	PE_parse_boot_argn("offline-legacy-gop", &enabled, sizeof(enabled));
	if (enabled != 1) return false;
	PE_Video video = {};
	IOService *provider = getProvider();
	if (!provider || PE_current_console(&video) || !video.v_baseAddr ||
	    !video.v_width || !video.v_height || video.v_depth != 32 ||
	    video.v_rotate || video.v_width > 16384 || video.v_height > 16384 ||
	    video.v_rowBytes < video.v_width * 4 ||
	    video.v_rowBytes > UINT64_MAX / video.v_height) return false;
	IOMemoryMap *mapping = provider->mapDeviceMemoryWithIndex(0,
	    optFbWc == 1 ? kIOMapWriteCombineCache : kIOMapInhibitCache);
	if (!mapping) return false;
	bool valid = mapping->getVirtualAddress() &&
	    mapping->getPhysicalAddress() == video.v_baseAddr &&
	    mapping->getLength() == video.v_rowBytes * video.v_height;
	if (valid) {
		physicalWidth = (uint32_t)video.v_width;
		physicalHeight = (uint32_t)video.v_height;
		canvasWidth = physicalWidth;
		canvasHeight = physicalHeight;
		unsigned zoom = 0;
		if (PE_parse_boot_argn("gta4l-zoom", &zoom, sizeof(zoom)) && zoom) {
			if (zoom == 70 && physicalWidth == 1200 && physicalHeight == 2000) {
				canvasWidth = 840;
				canvasHeight = 1400;
			} else if (zoom == 67 && physicalWidth == 1200 && physicalHeight == 2000) {
				canvasWidth = 804;
				canvasHeight = 1340;
			} else if (zoom == 60 && physicalWidth == 1200 && physicalHeight == 2000) {
				canvasWidth = 720;
				canvasHeight = 1200;
			} else if (zoom != 100) {
				IOLog("gta4l legacy display: gta4l-zoom=%u unsupported; native canvas %ux%u\n",
				    zoom, (unsigned)physicalWidth, (unsigned)physicalHeight);
				zoom = 0;
			} else {
				zoom = 0;
			}
		}
		*reinterpret_cast<uint32_t *>(reinterpret_cast<char *>(this) +
		    kDisplayWidth) = canvasWidth;
		*reinterpret_cast<uint32_t *>(reinterpret_cast<char *>(this) +
		    kDisplayHeight) = canvasHeight;
		*reinterpret_cast<unsigned char *>(reinterpret_cast<char *>(this) +
		    kDisplayOnline) = 1;
		*reinterpret_cast<unsigned char *>(reinterpret_cast<char *>(this) +
		    kDisplayFixedRefresh) = optVsyncFixed == 1 ? 1 : 0;
		*reinterpret_cast<unsigned char *>(reinterpret_cast<char *>(this) +
		    kDisplayReady) = 1;
		uint32_t width = 0, height = 0;
		gta4l_get_display_dimensions(this, &width, &height);
		valid = width == canvasWidth && height == canvasHeight;
		if (valid) {
			OSSafeReleaseNULL(bootMapping);
			bootMapping = mapping;
			mapping = nullptr;
			primary = video.v_display == 1;
			valid = gta4lPublishUnitScale(video);
			IOLog("gta4l legacy display: gop %ux%u canvas %ux%u zoom=%u primary=%u wc=%u cached=%u scale=%s\n",
			    (unsigned)physicalWidth, (unsigned)physicalHeight, (unsigned)canvasWidth,
			    (unsigned)canvasHeight, zoom, primary ? 1 : 0, optFbWc, optFbCached,
			    valid ? "ok" : "failed");
		}
	}
	OSSafeReleaseNULL(mapping);
	return valid;
}

const OriginalLegacySwapRequest *
@CONCRETE@::pendingSwapRequest() const
{
	const OriginalLegacySwapRequest *request = nullptr;
	memcpy(&request, reinterpret_cast<const unsigned char *>(this) +
	    kDisplayHeadSwap, sizeof(request));
	return request;
}

bool
@CONCRETE@::isValidated(const OriginalLegacySwapRequest *request) const
{
	if (!request) return false;
	for (auto entry : validated) if (entry == request) return true;
	return false;
}

void
@CONCRETE@::removeValidated(const OriginalLegacySwapRequest *request)
{
	for (auto &entry : validated) if (entry == request) entry = nullptr;
}

bool
@CONCRETE@::addValidated(const OriginalLegacySwapRequest *request)
{
	if (!request) return false;
	for (auto entry : validated) if (entry == request) return true;
	for (auto &entry : validated) if (!entry) {
		entry = request;
		return true;
	}
	return false;
}

bool
@CONCRETE@::activateOnlyPendingSwap(const OriginalLegacySwapRequest *request)
{
	auto self = reinterpret_cast<unsigned char *>(this);
	auto bytes = reinterpret_cast<const unsigned char *>(request);
	const void *current = nullptr, *head = nullptr, *tail = nullptr;
	const void *next = nullptr, *previous = nullptr;
	memcpy(&current, self + kDisplayCurrentSwap, 8);
	memcpy(&head, self + kDisplayHeadSwap, 8);
	memcpy(&tail, self + kDisplayTailSwap, 8);
	if (!request || current || head != request) return false;
	memcpy(&next, bytes + kRequestNext, 8);
	memcpy(&previous, bytes + kRequestPrev, 8);
	if (previous != self + kDisplayHeadSwap) return false;
	if (next) {
		const void *link = self + kDisplayHeadSwap;
		memcpy(const_cast<unsigned char *>(
		    reinterpret_cast<const unsigned char *>(next)) + kRequestPrev,
		    &link, 8);
	} else if (tail != bytes + kRequestNext) return false;
	memcpy(self + kDisplayCurrentSwap, &request, 8);
	if (next) {
		memcpy(self + kDisplayHeadSwap, &next, 8);
	} else {
		const void *empty = nullptr, *emptyTail = self + kDisplayHeadSwap;
		memcpy(self + kDisplayHeadSwap, &empty, 8);
		memcpy(self + kDisplayTailSwap, &emptyTail, 8);
	}
	return true;
}

bool
@CONCRETE@::retireSwap(const OriginalLegacySwapRequest *request, bool force)
{
	if (!(optRetire == 1 || optCpuPresent == 1 || force)) return false;
	if (!activateOnlyPendingSwap(request)) return false;
	removeValidated(request);
	gta4l_complete_current_swap(this);
	if (gta4lSwapRetired++ == 0)
		IOLog("gta4l legacy display: first swap retired\n");
	return true;
}

extern "C" IOService *
native_legacy_display_allocate(void)
{
	return new @CONCRETE@;
}

void
@CONCRETE@::finishTransfer(const OriginalLegacySwapRequest *request, bool force)
{
	if (!retireSwap(request, force)) return;
	transferred = false;
	kickSwapQueue();
}

void
@CONCRETE@::deferredKick()
{
	if (IOWorkLoop *loop = getWorkLoop())
		loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
			static_cast<@CONCRETE@ *>(owner)->kickSwapQueue();
			return kIOReturnSuccess;
		}, this);
}

void
@CONCRETE@::kickSwapQueue()
{
	armVsync();
	if (kicking) {
		rekick = true;
		return;
	}
	kicking = true;
	do {
		rekick = false;
		kickOnce();
	} while (rekick && !transferred);
	kicking = false;
}

static void gta4lFrameAudit(const void *, uint64_t, uint32_t, uint32_t, const void *, bool);
// Per-swap CPU cost of the presentation path, summed over the frames the frame audit reports in each summary line (absolute
// time units): the GPU wait, the source cache invalidate, the scanout copy, the audit hash and the copy-back. With
// gta4l-fb-gpu the copy is the A610 job (submit and fence wait); gpu and fallback count its frames and the CPU's.
static uint64_t gta4lCostWait, gta4lCostFlush, gta4lCostCopy, gta4lCostAudit, gta4lCostBack, gta4lCostMax, gta4lCostFrom;
static uint32_t gta4lCostFrames, gta4lCostGpu, gta4lCostFallback;
static uint32_t gta4lGpuPresented;

void
@CONCRETE@::kickOnce()
{
	if (optTransfer != 1 || transferred || !logicalPM || !bootMapping ||
	    !primary) return;
	const OriginalLegacySwapRequest *request = pendingSwapRequest();
	if (!request || !isValidated(request)) return;
	// A flip still in flight after cancelSwapsAfterTimeout (transferred cleared, asyncMemory kept): its finishAsyncFlip
	// commits the damage history for its own swap (damageCommit reads damageNow) and kicks the queue again. Taking the next
	// swap now would overwrite damageNow in damageRects first, so that commit would record this swap's rectangle against the
	// earlier surface.
	if (asyncMemory) return;
	auto bytes = reinterpret_cast<const unsigned char *>(request);
	OSObject *surface = nullptr;
	memcpy(&surface, bytes + kRequestSurfaces, sizeof(surface));
	uint32_t width = 0, height = 0;
	gta4l_get_display_dimensions(this, &width, &height);
	if (!surface) {
		PE_Video blank = {};
		if (PE_current_console(&blank) ||
		    blank.v_baseAddr != bootMapping->getPhysicalAddress() ||
		    blank.v_width != physicalWidth || blank.v_height != physicalHeight ||
		    blank.v_depth != 32 || blank.v_rotate ||
		    !gta4lSurfaceBounds(physicalWidth, physicalHeight, blank.v_rowBytes,
		                        bootMapping->getLength(),
		                        bootMapping->getLength())) return;
		// A blank swap returns the scanning pipe to the GOP framebuffer (and zoom to its original scaler state) before filling it.
		// With asynchronous flips keep the flip pipeline ready so the next nonblank swap after sleep/wake re-arms VIG0.
		if (optFbFlip && optFlipAsync == 1) gta4l_gpu_flip_suspend();
		else if (optFbFlip) gta4l_gpu_flip_to_gop();
		volatile void *destination =
		    reinterpret_cast<volatile void *>(
		        bootMapping->getVirtualAddress());
		bool filled = optFbWc == 1
		    ? gta4lFillPixelsNc(const_cast<void *>(destination),
		        bootMapping->getLength(), blank.v_rowBytes, physicalWidth, physicalHeight,
		        0xff000000U)
		    : gta4lFillPixels(destination, bootMapping->getLength(),
		        blank.v_rowBytes, physicalWidth, physicalHeight, 0xff000000U);
		if (!filled) return;
		__asm__ volatile("dsb sy" ::: "memory");
		damageResetAll();
		transferred = true;
		finishTransfer(request);
		return;
	}
	if (!surface->metaCast("IOSurface")) return;
	// gta4l-fb-defer=1 (with gta4l-fb-gpu): while the compositor's GPU work into this surface still runs, the swap waits on
	// Gta4lGpuNative's worker instead of here, so the compositor's swap call returns and its next frame's CPU work overlaps
	// the GPU (gpu97: about 20 ms of CPU and 23 ms of GPU a frame ran back to back). The worker kicks the queue again under
	// this work loop once the GPU has retired that work; the job then follows it in the ring, and the swap retires as before.
	// gta4l-fb-flip-async=1 waits in Gta4lGpuNative instead (below), so it leaves this off.
	if (optFbGpu && optFbDefer && optFlipAsync != 1 &&
	    gta4l_gpu_swap_defer([](void *ctx) {static_cast<@CONCRETE@ *>(ctx)->deferredKick();}, this)) return;
	IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
	PE_Video video = {};
	uint32_t sourceWidth = 0, sourceHeight = 0;
	if (!gta4lRequestGeometry(bytes, width, height, &sourceWidth,
	                          &sourceHeight)) return;
	const bool sameCanvas = sourceWidth == width && sourceHeight == height;
	// Boot-saved Display Zoom arrives as a zoomed source rectangle (e.g. 804x1340) scaled to the
	// panel-sized swap destination (1200x2000); route it through the same VIG0 QSEED3 flip path as
	// a boot-argument zoom canvas, with copy-back/damage/audit in source-canvas coordinates.
	const bool scaledCanvas = !sameCanvas &&
	    gta4lScaledCanvasSwap(sourceWidth, sourceHeight, width, height);
	const bool canvasSwap = sameCanvas || scaledCanvas;
	const bool nativePanel = sourceWidth == physicalWidth && sourceHeight == physicalHeight;
	const uint32_t canvasW = sourceWidth, canvasH = sourceHeight;
	uint64_t sourceStride = native_legacy_surface_stride(surface);
	uint64_t allocation = native_legacy_surface_allocation(surface);
	if (!memory || !memory->metaCast("IOMemoryDescriptor") ||
	    !gta4lSurfaceBounds(sourceWidth, sourceHeight, sourceStride,
	                        allocation, memory->getLength()) ||
	    native_legacy_surface_width(surface) < sourceWidth ||
	    native_legacy_surface_height(surface) < sourceHeight ||
	    !nativeBgra(native_legacy_surface_format(surface),
	                native_legacy_surface_planes(surface)) ||
	    PE_current_console(&video) ||
	    video.v_baseAddr != bootMapping->getPhysicalAddress() ||
	    video.v_width != physicalWidth || video.v_height != physicalHeight ||
	    video.v_depth != 32 || video.v_rotate ||
	    !gta4lSurfaceBounds(physicalWidth, physicalHeight, video.v_rowBytes,
	                        bootMapping->getLength(),
	                        bootMapping->getLength())) return;
	if (streamCanvasWidth != canvasW || streamCanvasHeight != canvasH) {
		if (streamCanvasWidth)
			IOLog("gta4l legacy display: canvas geometry %ux%u -> %ux%u\n",
			    (unsigned)streamCanvasWidth, (unsigned)streamCanvasHeight,
			    (unsigned)canvasW, (unsigned)canvasH);
		releaseSources();
		damageResetAll();
		streamCanvasWidth = canvasW;
		streamCanvasHeight = canvasH;
	}
	// gta4l-fb-damage: the copy rectangles of this swap (whole frame unless both swaps carry a rectangle and follow each other).
	uint32_t backRect[4] = {}, scanRect[4] = {};
	bool damageZeroSkip = false;
	const bool backEligible = copyBackWanted(memory, canvasW, canvasH);
	bool damageCut = false;
	if (sameCanvas) {
		damageCut = damageRects(request, canvasW, canvasH, backRect, scanRect,
		    backEligible ? backDesc : nullptr, &damageZeroSkip);
	} else if (scaledCanvas) {
		// Full source-sized copy-back until the dirty-rectangle coordinate space is verified for scaled swaps.
		damageNowSeq = 0;
		damageNowValid = damageNowChained = false;
		for (unsigned i = 0; i < 4; ++i) damageNow[i] = 0;
		damageZeroSkip = false;
	}
	// gta4l-fb-damage-check=1: the check compares outside checkRect (the copy-back's rectangle). gta4l-fb-dmg-dbg=2 (control
	// arm): the whole frame is copied back and scanned out, while the check still compares outside the rectangle the history
	// chose, or everywhere for a swap it would not have copied back at all.
	const bool damageControl = (optDmgDbg & 2) && optFbDamage && sameCanvas && (damageCut || damageZeroSkip);
	const bool checkOn = optFbDamageCheck == 1 && (damageCut || damageControl);
	const uint32_t checkRect[4] = {backRect[0], backRect[1], backRect[2], backRect[3]};
	if (damageControl) {
		damageCut = false;
		damageZeroSkip = false;
	}
	if (optFbDamage && optFbGpu) gta4l_gpu_present_rects(damageCut ? backRect : nullptr, damageCut ? scanRect : nullptr);
	if (optFbGpu) {
		uint64_t requestAt = 0;
		for (auto &entry : damageSeqs) if (entry.request == request) requestAt = entry.at;
		gta4l_gpu_present_req(requestAt, sameCanvas && damageNowValid ? damageNow : nullptr);
	}
	// gta4l-fb-flip-async=1 (with gta4l-fb-flip, gta4l-fb-gpu, gta4l-fb-gpu-async and the hardware vsync): Gta4lGpuNative arms
	// the flip once the compositor's GPU work into the surface has retired and finds it applied at a vsync; this thread waits
	// for neither. The swap stays current until asyncFlipDone reports the surface on screen and the copy-back into the previous
	// swap's surface submitted, and then retires under this work loop (finishAsyncFlip). A swap it refuses takes the paths
	// below. The state is set before the call, which may complete on the flip worker before it returns.
	if (canvasSwap && optFbGpu && optFlipAsync == 1 && !asyncMemory) {
		const bool wantBack = !damageZeroSkip && backEligible;
		const bool wantVerify = (checkOn && wantBack) || gta4lAuditActive(optFrameAudit, gta4lAuditFrames);
		memory->retain();
		asyncMemory = memory;
		if (wantBack && backDesc) {
			backDesc->retain();
			asyncBackDesc = backDesc;
		} else {
			asyncBackDesc = nullptr;
		}
		asyncRequest = request;
		asyncSurface = surface;
		asyncStride = sourceStride;
		asyncWidth = canvasW;
		asyncHeight = canvasH;
		asyncBackStride = (wantBack && backDesc) ? (uint32_t)backStride : 0u;
		asyncBack = wantBack;
		asyncDamageCut = damageCut;
		asyncZeroSkip = damageZeroSkip;
		asyncCheck = checkOn && wantBack;
		for (unsigned i = 0; i < 4; ++i) asyncBackRect[i] = checkRect[i];
		transferred = true;
		if (gta4l_gpu_flip_async(memory, sourceStride, wantBack ? backDesc : nullptr, canvasW, canvasH,
		    asyncBackStride, physicalWidth, physicalHeight, bootMapping->getPhysicalAddress(), bootMapping->getLength(),
		    (uint32_t)video.v_rowBytes, &@CONCRETE@::asyncFlipDone, this,
		    wantVerify ? &@CONCRETE@::asyncFlipVerify : nullptr, wantVerify ? this : nullptr) == 1) return;
		asyncRequest = nullptr;
		asyncSurface = nullptr;
		asyncBackStride = 0;
		asyncDamageCut = false;
		asyncZeroSkip = false;
		asyncCheck = false;
		OSSafeReleaseNULL(asyncBackDesc);
		OSSafeReleaseNULL(asyncMemory);
		transferred = false;
	}
	IOMemoryMap *source = optFbCached == 1
	    ? cachedSource(memory, allocation) : nullptr;
	bool sourceOwned = source == nullptr;
	if (!source) source = memory->map(kIOMapAnywhere | kIOMapReadOnly);
	if (!source || !source->getVirtualAddress() ||
	    source->getLength() < allocation) {
		if (sourceOwned) OSSafeReleaseNULL(source);
		return;
	}
	volatile void *scanout = reinterpret_cast<volatile void *>(
	    bootMapping->getVirtualAddress());
	const void *sourcePixels = reinterpret_cast<const void *>(
	    source->getVirtualAddress());
	// The compositor swaps before its GPU work into the surface has
	// finished; copy only the finished frame.
	const uint64_t costT0 = mach_absolute_time();
	gta4l_gpu_swap_wait();
	const uint64_t costT1 = mach_absolute_time();
	// gta4l-fb-gpu: the A610 copies the frame into the scanout and into the copy-back surface, and the CPU reads nothing, so
	// the source is not invalidated; a frame the GPU refuses is copied by the CPU as before. The 2D engine is 1:1 only, so
	// the zoom mode takes the scaled CPU fallback instead (the DPU VIG0 flip path is the performance path).
	const bool tryGpu = sameCanvas && nativePanel && optFbGpu != 0;
	uint64_t flushBytes = (uint64_t)sourceStride * sourceHeight;
	if (flushBytes > source->getLength())
		flushBytes = source->getLength();
	if (!sourceOwned && !tryGpu)
		FlushPoC_DcacheRegion((uintptr_t)sourcePixels,
		                      (size_t)flushBytes);
	const uint64_t costT2 = mach_absolute_time();
	if (checkOn && copyBackWanted(memory, canvasW, canvasH))
		damageCheckRun(sourcePixels, copyBackTarget(memory, canvasW, canvasH), memory, backDesc, sourceStride, backStride, canvasW,
		    canvasH, checkRect, true);
	bool gpuPresented = false, gpuBack = false;
	if (tryGpu) {
		IOMemoryDescriptor *gpuBackDesc = (!damageZeroSkip && copyBackWanted(memory, canvasW, canvasH)) ? backDesc : nullptr;
		gpuPresented = gta4l_gpu_present(memory, sourceStride, gpuBackDesc, canvasW, canvasH,
		    gpuBackDesc ? (uint32_t)backStride : 0u, physicalWidth, physicalHeight,
		    bootMapping->getPhysicalAddress(), bootMapping->getLength(), (uint32_t)video.v_rowBytes) == 1;
		gpuBack = gpuPresented && gpuBackDesc;
		if (gpuPresented) {
			++gta4lCostGpu;
			if (gta4lGpuPresented++ == 0)
				IOLog("gta4l legacy display: first frame presented by the gpu %ux%u back=%u\n", (unsigned)canvasW,
				    (unsigned)canvasH, gpuBack ? 1 : 0);
		} else {
			++gta4lCostFallback;
			if (!sourceOwned)
				FlushPoC_DcacheRegion((uintptr_t)sourcePixels, (size_t)flushBytes);
		}
	}
	unsigned char *back = (canvasSwap && !gpuPresented && !damageZeroSkip) ? copyBackTarget(memory, canvasW, canvasH) : nullptr;
	bool copied;
	if (gpuPresented) {
		copied = true;
	} else if (sameCanvas && nativePanel && damageCut) {
		copied = gta4lCopyLayout(scanout, bootMapping->getLength(), video.v_rowBytes, sourcePixels, source->getLength(),
		    sourceStride, canvasW, canvasH);
		if (copied) {
			gta4lCopyRect(const_cast<void *>(scanout), video.v_rowBytes, sourcePixels, sourceStride, canvasW, canvasH, scanRect,
			    optFbWc == 1, nullptr, 0);
			if (back)
				gta4lCopyRect(nullptr, 0, sourcePixels, sourceStride, canvasW, canvasH, backRect, false, back, backStride);
		}
	} else if (sameCanvas && nativePanel && back && optFbWc == 1) {
		copied = gta4lCopyPixelsNcBack(const_cast<void *>(scanout),
		    bootMapping->getLength(), video.v_rowBytes, sourcePixels,
		    source->getLength(), sourceStride, canvasW, canvasH, back, backStride);
	} else if (sameCanvas && nativePanel) {
		if (back) {
			for (uint32_t y = 0; y < canvasH; ++y)
				memcpy(back + (uint64_t)y * backStride,
				    reinterpret_cast<const unsigned char *>(sourcePixels) + (uint64_t)y * sourceStride,
				    (size_t)canvasW * 4);
		}
		copied = optFbWc == 1
		    ? gta4lCopyPixelsNc(const_cast<void *>(scanout),
		        bootMapping->getLength(), video.v_rowBytes, sourcePixels,
		        source->getLength(), sourceStride, canvasW, canvasH)
		    : gta4lCopyPixels(scanout, bootMapping->getLength(),
		        video.v_rowBytes, sourcePixels, source->getLength(),
		        sourceStride, canvasW, canvasH);
	} else if (canvasSwap) {
		if (optFbFlip) gta4l_gpu_flip_to_gop();
		copied = gta4lCopyScaled(const_cast<void *>(scanout),
		    bootMapping->getLength(), video.v_rowBytes, sourcePixels,
		    source->getLength(), sourceStride, sourceWidth, sourceHeight,
		    physicalWidth, physicalHeight);
		if (copied && back) {
			if (damageCut)
				gta4lCopyRect(nullptr, 0, sourcePixels, sourceStride, canvasW, canvasH, backRect, false, back, backStride);
			else
				gta4lCopyRect(nullptr, 0, sourcePixels, sourceStride, canvasW, canvasH, nullptr, false, back, backStride);
		}
	} else {
		copied = gta4lCopyScaled(const_cast<void *>(scanout),
		    bootMapping->getLength(), video.v_rowBytes, sourcePixels,
		    source->getLength(), sourceStride, sourceWidth, sourceHeight,
		    physicalWidth, physicalHeight);
	}
	if (!copied) {
		if (sourceOwned) OSSafeReleaseNULL(source);
		return;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	const uint64_t costT3 = mach_absolute_time();
	uint64_t costT4 = costT3, costT5 = costT3;
	if (canvasSwap) {
		IOMemoryDescriptor *copiedBackDesc = (gpuBack || back) ? backDesc : nullptr;
		if (copiedBackDesc) copiedBackDesc->retain();
		gta4lFrameAudit(sourcePixels, sourceStride, canvasW, canvasH, surface, gpuPresented && !sourceOwned);
		costT4 = mach_absolute_time();
		copyBackFinish(memory, back, sourceStride, canvasW, canvasH, gpuBack, damageCut ? backRect : nullptr, damageZeroSkip);
		costT5 = mach_absolute_time();
		damageCommit(!optFbFlip || !gpuPresented, memory, copiedBackDesc, false);
		OSSafeReleaseNULL(copiedBackDesc);
	} else {
		damageResetAll();
	}
	gta4lCostWait += costT1 - costT0;
	gta4lCostFlush += costT2 - costT1;
	gta4lCostCopy += costT3 - costT2;
	gta4lCostAudit += costT4 - costT3;
	gta4lCostBack += costT5 - costT4;
	if (costT5 - costT0 > gta4lCostMax) gta4lCostMax = costT5 - costT0;
	if (!gta4lCostFrom) gta4lCostFrom = costT0;
	++gta4lCostFrames;
	if (sourceOwned) OSSafeReleaseNULL(source);
	if (gta4lSwapCopied++ == 0)
		IOLog("gta4l legacy display: first frame copied %ux%u from %ux%u\n",
		    (unsigned)width, (unsigned)height, (unsigned)sourceWidth,
		    (unsigned)sourceHeight);
	transferred = true;
	finishTransfer(request);
}

// From Gta4lGpuNative's flip worker (gta4l-fb-flip-async): the swap in flight is on screen and its copy-back submitted (ok
// 1), or its flip failed and the flip is off (ok 0). The rest runs under the work loop.
void
@CONCRETE@::asyncFlipDone(void *ctx, int ok)
{
	auto self = static_cast<@CONCRETE@ *>(ctx);
	if (IOWorkLoop *loop = self->getWorkLoop())
		loop->runAction([](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
			static_cast<@CONCRETE@ *>(owner)->finishAsyncFlip((int)(uintptr_t)arg);
			return kIOReturnSuccess;
		}, self, reinterpret_cast<void *>((uintptr_t)ok));
}

// From Gta4lGpuNative's flip worker (gta4l-fb-flip-async): runs strictly after the previous copy-back retired and before
// this frame's copy-back or asyncFlipDone. Both views are read-only write-combined DRAM mappings (no D-cache invalidate).
void
@CONCRETE@::asyncFlipVerify(void *ctx, const void *srcPixels, const void *dstPixels)
{
	static_cast<@CONCRETE@ *>(ctx)->runAsyncFlipVerify(srcPixels, dstPixels);
}

void
@CONCRETE@::runAsyncFlipVerify(const void *srcPixels, const void *dstPixels)
{
	// Each part's wall time goes to Gta4lGpuNative's `metal flip post` (dc=, fa=).
	auto elapsedUs = [](uint64_t from) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
		return (uint32_t)(ns / 1000 < 0xffffffffull ? ns / 1000 : 0xffffffffull);
	};
	if (asyncCheck && optFbDamageCheck == 1 && asyncBack && srcPixels && dstPixels) {
		const uint64_t t0 = mach_absolute_time();
		damageCheckRun(srcPixels, dstPixels, asyncMemory, asyncBackDesc, asyncStride, asyncBackStride, asyncWidth, asyncHeight,
		    asyncBackRect, false);
		gta4l_gpu_flip_verify_cost(0, elapsedUs(t0));
	}
	if (gta4lAuditActive(optFrameAudit, gta4lAuditFrames) && srcPixels) {
		const uint64_t t0 = mach_absolute_time();
		gta4lFrameAudit(srcPixels, asyncStride, asyncWidth, asyncHeight, asyncSurface, false);
		gta4l_gpu_flip_verify_cost(1, elapsedUs(t0));
	}
}

static uint32_t gta4lAsyncFlips;

// On success the swap's surface becomes the next copy-back target and the swap retires, which kicks the queue; a newer swap
// already queued behind it (it was shown for one refresh) counts as superseded. ok == 2 means the frame flipped on screen
// but copy-back failed: retire as shown and invalidate damage history so the next swap copies the full frame. On failure
// (ok == 0) the same swap goes again through the copy path. A swap cancelled meanwhile (cancelSwapsAfterTimeout) or no
// longer at the head retires nothing.
void
@CONCRETE@::finishAsyncFlip(int ok)
{
	const OriginalLegacySwapRequest *request = asyncRequest;
	IOMemoryDescriptor *memory = asyncMemory;
	IOMemoryDescriptor *copiedBack = asyncBackDesc;
	asyncRequest = nullptr;
	asyncMemory = nullptr;
	asyncBackDesc = nullptr;
	asyncSurface = nullptr;
	asyncBackStride = 0;
	const bool backWanted = asyncBack;
	const bool zeroSkip = asyncZeroSkip;
	asyncBack = false;
	asyncDamageCut = false;
	asyncZeroSkip = false;
	asyncCheck = false;
	if (!memory) {
		OSSafeReleaseNULL(copiedBack);
		return;   // stopped meanwhile
	}
	if (request && request != pendingSwapRequest()) request = nullptr;
	const bool flipped = ok != 0;
	const bool backFailed = ok == 2;
	if (flipped) {
		copyBackFinish(memory, nullptr, asyncStride, asyncWidth, asyncHeight, backWanted && !backFailed, nullptr, zeroSkip);
		damageCommit(false, memory, (backWanted && !backFailed) ? copiedBack : nullptr, backFailed);
		if (gta4lAsyncFlips++ == 0)
			IOLog("gta4l legacy display: first swap flipped asynchronously %ux%u back=%u\n", (unsigned)asyncWidth,
			    (unsigned)asyncHeight, backWanted ? 1 : 0);
		if (request) {
			const void *next = nullptr;
			memcpy(&next, reinterpret_cast<const unsigned char *>(request) + kRequestNext, sizeof(next));
			if (next) gta4l_gpu_flip_async_superseded();
		}
	}
	OSSafeReleaseNULL(copiedBack);
	memory->release();
	if (flipped && request) {
		finishTransfer(request);
		return;
	}
	transferred = false;
	kickSwapQueue();
}

// Frame audit (gta4l-frame-audit=1|2, default 0: diagnostic profiling off). Each copied frame is hashed as an 8x10 tile grid (every 8th pixel of every
// 4th row). A tile whose hash equals frame N-2's but not N-1's went back to older content: that is the owner's flicker
// (gpu53-gpu58: parts of the screen showing an earlier frame). The event names the tiles, the frame gaps and the
// surfaces of N, N-1 and N-2: the same surface as N-2 means the compositor did not redraw the region in a reused
// buffer; a different one means the GPU drew stale content.
// A black interval during motion can have different images on both sides.
// State 1 is a light tile, 2..4 count one to three dark samples after it.
// Mixed, sustained dark and initial dark tiles cannot complete a pulse.
static inline bool gta4lNearBlack(uint32_t pixel)
{
	return (pixel & 0x00f0f0f0u) == 0;
}

static inline bool gta4lBlackPulse(uint8_t *state, uint32_t dark, uint32_t samples)
{
	const uint8_t before = *state;
	if (samples && dark <= samples / 4) {
		*state = 1;
		return before >= 2 && before <= 4;
	}
	*state = samples && dark >= samples - samples / 4 && before && before < 4 ? before + 1 : 0;
	return false;
}

// Mode 2 ends after five summaries. Stop requesting the worker callback
// as well as the pixel reads, so later motion loops have no audit work.
static inline bool gta4lAuditActive(unsigned mode, uint32_t frames)
{
	return mode && (mode != 2 || frames < 5u * 256u);
}

static uint8_t gta4lBlackState[80];
static uint32_t gta4lBlackFrames, gta4lBlackTiles, gta4lBlackPeak;
static uint32_t gta4lAuditHash[2][80];
static uint64_t gta4lAuditTime[2];
static uint32_t gta4lAuditSurf[2];
static uint32_t gta4lAuditFlipFrames, gta4lAuditFlipTiles, gta4lAuditSameSurf, gta4lAuditLogged;
static void
gta4lFrameAudit(const void *pixels, uint64_t stride, uint32_t width, uint32_t height, const void *surface, bool invalidate)
{
	if (gta4lAudit == ~0u) {
		unsigned value = 0;
		PE_parse_boot_argn("gta4l-frame-audit", &value, sizeof(value));
		gta4lAudit = value;
	}
	if (!gta4lAuditActive(gta4lAudit, gta4lAuditFrames) || !pixels || width < 64 || height < 80) return;
	uint32_t hash[80];
	const uint32_t tileW = width / 8, tileH = height / 10;
	const uint32_t samples = ((tileW + 7) / 8) * ((tileH + 3) / 4);
	uint32_t pulses = 0;
	// The A610 presented this frame, so the source's cached mapping was not invalidated: drop the sampled rows' lines first (a
	// quarter of the frame), or the hash could read an earlier frame's lines.
	for (uint32_t ty = 0; invalidate && ty < 10; ++ty) {
		for (uint32_t y = ty * tileH; y < (ty + 1) * tileH; y += 4)
			FlushPoC_DcacheRegion((uintptr_t)pixels + (uintptr_t)y * stride, (size_t)tileW * 8 * 4);
	}
	for (uint32_t ty = 0; ty < 10; ++ty) {
		for (uint32_t tx = 0; tx < 8; ++tx) {
			uint32_t h = 2166136261u, dark = 0;
			for (uint32_t y = ty * tileH; y < (ty + 1) * tileH; y += 4) {
				const uint32_t *row = reinterpret_cast<const uint32_t *>(
				    reinterpret_cast<const uint8_t *>(pixels) + (uint64_t)y * stride);
				for (uint32_t x = tx * tileW; x < (tx + 1) * tileW; x += 8) {
					const uint32_t pixel = row[x];
					dark += gta4lNearBlack(pixel);
					h ^= pixel;
					h *= 16777619u;
				}
			}
			hash[ty * 8 + tx] = h;
			pulses += gta4lBlackPulse(&gta4lBlackState[ty * 8 + tx], dark, samples);
		}
	}
	if (pulses) {
		++gta4lBlackFrames;
		gta4lBlackTiles += pulses;
		if (pulses > gta4lBlackPeak) gta4lBlackPeak = pulses;
		if (gta4lBlackFrames <= 64)
			IOLog("GTA4L-FA pulse f=%u tiles=%u\n", gta4lAuditFrames, pulses);
	}
	const uint64_t now = mach_absolute_time();
	const uint32_t surf = (uint32_t)(((uintptr_t)surface >> 4) & 0xffffu);
	if (gta4lAuditFrames >= 2) {
		uint64_t lo = 0;
		uint32_t hi = 0, flips = 0, changed = 0;
		for (unsigned t = 0; t < 80; ++t) {
			if (hash[t] != gta4lAuditHash[0][t]) ++changed;
			if (hash[t] == gta4lAuditHash[1][t] && hash[t] != gta4lAuditHash[0][t]) {
				++flips;
				if (t < 64) lo |= 1ull << t;
				else hi |= 1u << (t - 64);
			}
		}
		if (flips) {
			++gta4lAuditFlipFrames;
			gta4lAuditFlipTiles += flips;
			if (surf == gta4lAuditSurf[1]) ++gta4lAuditSameSurf;
			if (gta4lAuditLogged < 400) {
				++gta4lAuditLogged;
				uint64_t d1 = 0, d2 = 0;
				absolutetime_to_nanoseconds(now - gta4lAuditTime[0], &d1);
				absolutetime_to_nanoseconds(gta4lAuditTime[0] - gta4lAuditTime[1], &d2);
				IOLog("GTA4L-FA flip f=%u n=%u changed=%u dt=%llu/%llums surf=%04x/%04x/%04x tiles=%04x%016llx\n",
				    gta4lAuditFrames, flips, changed, (unsigned long long)(d1 / 1000000),
				    (unsigned long long)(d2 / 1000000), surf, gta4lAuditSurf[0], gta4lAuditSurf[1], hi,
				    (unsigned long long)lo);
			}
		}
	}
	memcpy(gta4lAuditHash[1], gta4lAuditHash[0], sizeof(gta4lAuditHash[0]));
	memcpy(gta4lAuditHash[0], hash, sizeof(hash));
	gta4lAuditTime[1] = gta4lAuditTime[0];
	gta4lAuditTime[0] = now;
	gta4lAuditSurf[1] = gta4lAuditSurf[0];
	gta4lAuditSurf[0] = surf;
	if ((++gta4lAuditFrames & 255u) == 0) {
		IOLog("GTA4L-FA black frames=%u returns=%u tiles=%u peak=%u\n", gta4lAuditFrames,
		    gta4lBlackFrames, gta4lBlackTiles, gta4lBlackPeak);
		IOLog("GTA4L-FA sum frames=%u flip_frames=%u flip_tiles=%u same_surface=%u copybacks=%u\n", gta4lAuditFrames,
		    gta4lAuditFlipFrames, gta4lAuditFlipTiles, gta4lAuditSameSurf, gta4lCopyBacks);
		// Presentation cost per frame (us) since the previous summary, and the frame rate over that span. This frame's own
		// costs land in the next span (its copy-back runs after this hash).
		if (gta4lCostFrames) {
			uint64_t ns[7] = {};
			const uint64_t sums[6] = {gta4lCostWait, gta4lCostFlush, gta4lCostCopy, gta4lCostAudit, gta4lCostBack, gta4lCostMax};
			for (unsigned i = 0; i < 6; ++i) absolutetime_to_nanoseconds(sums[i], &ns[i]);
			absolutetime_to_nanoseconds(now - gta4lCostFrom, &ns[6]);
			const uint64_t n = gta4lCostFrames;
			IOLog("GTA4L-FA cost frames=%u us/frame wait=%llu inval=%llu copy=%llu audit=%llu back=%llu max=%llu fps_x10=%llu "
			    "gpu=%u fallback=%u\n",
			    gta4lCostFrames, ns[0] / n / 1000, ns[1] / n / 1000, ns[2] / n / 1000, ns[3] / n / 1000, ns[4] / n / 1000,
			    ns[5] / 1000, ns[6] ? (uint64_t)n * 10000000000ull / ns[6] : 0ull, gta4lCostGpu, gta4lCostFallback);
		}
		gta4lCostWait = gta4lCostFlush = gta4lCostCopy = gta4lCostAudit = gta4lCostBack = gta4lCostMax = 0;
		gta4lCostFrom = now;
		gta4lCostFrames = gta4lCostGpu = gta4lCostFallback = 0;
	}
}

bool
@CONCRETE@::validateSwap(const OriginalLegacySwapRequest *request)
{
	auto bytes = reinterpret_cast<const unsigned char *>(request);
	auto word = [&](uint32_t offset) {
		uint32_t value = 0;
		if (bytes) memcpy(&value, bytes + offset, 4);
		return value;
	};
	bool accepted = false;
	uint32_t width = 0, height = 0;
	gta4l_get_display_dimensions(this, &width, &height);
	if (request) damageNote(request);
	if (optValidate == 1 && logicalPM && primary && bootMapping && request) {
		OSObject *surfaces[4] = {};
		memcpy(surfaces, bytes + kRequestSurfaces, sizeof(surfaces));
		OSObject *surface = surfaces[0];
		if (surface && surface->metaCast("IOSurface") && !surfaces[1] &&
		    !surfaces[2] && !surfaces[3] &&
		    gta4lSingleLayerState(word(kRequestUpdated),
		                          word(kRequestDisabled),
		                          word(kRequestBackground))) {
			bool options = true;
			for (uint32_t offset = kRequestOptions;
			     offset <= kRequestOptions + 8; offset += 4)
				options = options && word(offset) == 0;
			uint32_t sourceWidth = 0, sourceHeight = 0;
			if (options && gta4lRequestGeometry(bytes, width, height,
			                                    &sourceWidth,
			                                    &sourceHeight)) {
				IOMemoryDescriptor *memory =
				    native_legacy_surface_descriptor(surface);
				if (native_legacy_surface_width(surface) >=
				        sourceWidth &&
				    native_legacy_surface_height(surface) >=
				        sourceHeight &&
				    nativeBgra(native_legacy_surface_format(surface),
				               native_legacy_surface_planes(surface)) &&
				    memory && memory->metaCast("IOMemoryDescriptor") &&
				    gta4lSurfaceBounds(sourceWidth, sourceHeight,
				        native_legacy_surface_stride(surface),
				        native_legacy_surface_allocation(surface),
				        memory->getLength()))
					accepted = true;
			}
		}
		if (!accepted) {
			OSObject *none[4] = {};
			memcpy(none, bytes + kRequestSurfaces, sizeof(none));
			bool options = true;
			for (uint32_t offset = kRequestOptions;
			     offset <= kRequestOptions + 8; offset += 4)
				options = options && word(offset) == 0;
			if (!none[0] && !none[1] && !none[2] && !none[3] &&
			    width && height && options &&
			    gta4lBlankState(word(kRequestUpdated),
			                    word(kRequestDisabled),
			                    word(kRequestBackground)))
				accepted = true;
		}
	}
	if (accepted) {
		if (!addValidated(request)) accepted = false;
	}
	if (accepted) {
		if (gta4lSwapAccepted++ == 0)
			IOLog("gta4l legacy display: first swap accepted\n");
	} else {
		removeValidated(request);
		gta4lSwapRejected++;
		if (gta4lSwapRejectLogs++ < 3 && bytes) {
			OSObject *surfaces[4] = {};
			memcpy(surfaces, bytes + kRequestSurfaces, sizeof(surfaces));
			uint32_t source[4] = {}, destination[4] = {};
			memcpy(source, bytes + kRequestRect0, sizeof(source));
			memcpy(destination, bytes + kRequestRect1, sizeof(destination));
			IOLog("gta4l legacy display: swap rejected masks=%08x/%08x/%08x "
			    "opts=%08x/%08x/%08x dims=%ux%u rect0=%u,%u,%u,%u "
			    "rect1=%u,%u,%u,%u surfaces=%p,%p,%p,%p\n",
			    word(kRequestUpdated), word(kRequestDisabled),
			    word(kRequestBackground), word(kRequestOptions),
			    word(kRequestOptions + 4), word(kRequestOptions + 8),
			    word(kRequestDims), word(kRequestDims + 4),
			    source[0], source[1], source[2], source[3],
			    destination[0], destination[1], destination[2],
			    destination[3], surfaces[0], surfaces[1], surfaces[2],
			    surfaces[3]);
		}
	}
	return accepted;
}
'''

# The concrete backend implements the abstract client leaves declared below;
# the remaining abstract slots keep the original class's zero-returning stub.

LEAF_STUB = r'''
__attribute__((naked)) void @CONCRETE@::opaque@INDEX@()
{
	__asm__ volatile("mov x0, #0\n\tret");
}
'''


def write_bootstrap_stub(out: Path) -> None:
    """First-pass bootstrap archive before a prelinked kernel exists."""
    out.mkdir(parents=True, exist_ok=True)
    stub = out / 'FirstPassStub.c'
    stub.write_text(
        '/* Bootstrap only: the next kernel build derives the 22H390 fixture. */\n'
        'void native_legacy_display_probe(void);\n'
        'void native_legacy_display_late_probe(void);\n'
        'void native_legacy_display_probe(void) {}\n'
        'void native_legacy_display_late_probe(void) {}\n')
    obj = out / 'FirstPassStub.o'
    subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64',
                    '-mkernel', '-miphoneos-version-min=18.0', '-Os', '-c',
                    str(stub), '-o', str(obj)], check=True)
    archive = ROOT / ARCHIVE
    archive.parent.mkdir(parents=True, exist_ok=True)
    archive.unlink(missing_ok=True)
    subprocess.run(['ar', 'rcs', str(archive), str(obj)], check=True)
    print('gta4l legacy display 22H390: no reference kernel yet; linked a '
          'no-op bootstrap archive')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('fixture', type=Path, nargs='?')
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    if IN_TREE:
        out = args.out or ROOT / WORK
        if args.fixture is None:
            kernel = ROOT.parent / 'kernel/kernel.macho'
            if (os.environ.get('XNU_BOOTSTRAP') == '1' or
                    not kernel.is_file() or not (ROOT / CXX_RECORD).is_file()):
                write_bootstrap_stub(out)
                return 0
            fixture_path = out / 'fixture.json'
            subprocess.run([sys.executable,
                            str(ROOT / 'scripts/derive-gta4l-legacy-display-abi.py'),
                            str(kernel), '--out', str(fixture_path)], check=True)
        else:
            fixture_path = args.fixture
    else:
        if args.fixture is None or args.out is None:
            raise SystemExit('pass the fixture and --out outside the tree')
        fixture_path = args.fixture
        out = args.out
    fixture = json.loads(Path(fixture_path).read_text())
    slots = [int(value, 16) for value in fixture['slots']]
    abstract = set(fixture['abstract_slots'])
    if len(slots) != 368:
        raise SystemExit(f'fixture has {len(slots)} slots, not 368')
    if not abstract <= set(range(BASE_SLOTS, len(slots))):
        raise SystemExit('abstract slots outside the declared range')
    if not set(OWNED) <= set(range(BASE_SLOTS, len(slots))):
        raise SystemExit('owned slots outside the declared range')
    out.mkdir(parents=True, exist_ok=True)

    overrides = [f'  {ret} {name}{arguments} override;'
                 for _, (ret, name, arguments) in sorted(BASE_OVERRIDES.items())]
    declarations = []
    for index in range(BASE_SLOTS, len(slots)):
        if index in OWNED:
            ret, name, arguments = OWNED[index]
            declarations.append(f'  virtual {ret} {name}{arguments};')
        elif index in abstract:
            declarations.append(f'  virtual void opaque{index}() = 0;')
        else:
            declarations.append(f'  virtual void opaque{index}();')
    (out / 'OriginalLegacyFramebufferABI.h').write_text(
        HEADER.replace('@CLASS@', CLASS)
              .replace('@OVERRIDES@', '\n'.join(overrides))
              .replace('@SLOTS@', '\n'.join(declarations))
              .replace('@PRIVATE_SIZE@', hex(INSTANCE_SIZE)))

    owned = [f'  {OWNED[index][0]} {OWNED[index][1]}'
             f'{OWNED[index][2]} override;' for index in sorted(OWNED)]
    leaves = [f'  void opaque{index}() override;'
              for index in sorted(abstract - set(OWNED))]
    concrete_cpp = CPP
    for key, value in {
        'CONCRETE': CONCRETE,
        'CLASS': CLASS,
        'REQUEST_RECT0': f'0x{REQUEST_RECT0:x}',
        'REQUEST_RECT1': f'0x{REQUEST_RECT1:x}',
        'REQUEST_UPDATED': f'0x{REQUEST_UPDATED:x}',
        'REQUEST_DISABLED': f'0x{REQUEST_DISABLED:x}',
        'REQUEST_BACKGROUND': f'0x{REQUEST_BACKGROUND:x}',
        'REQUEST_OPTIONS': f'0x{REQUEST_OPTIONS:x}',
        'REQUEST_DIMS': f'0x{REQUEST_DIMS:x}',
        'REQUEST_SURFACES': f'0x{REQUEST_SURFACES:x}',
        'REQUEST_NEXT': f'0x{REQUEST_NEXT:x}',
        'REQUEST_PREV': f'0x{REQUEST_PREV:x}',
        'REQUEST_DIRTY_RECT': f'0x{REQUEST_DIRTY_RECT:x}',
        'REQUEST_DIRTY_VALID': f'0x{REQUEST_DIRTY_VALID:x}',
        'DISPLAY_CURRENT_SWAP': f'0x{DISPLAY_CURRENT_SWAP:x}',
        'DISPLAY_HEAD_SWAP': f'0x{DISPLAY_HEAD_SWAP:x}',
        'DISPLAY_TAIL_SWAP': f'0x{DISPLAY_TAIL_SWAP:x}',
        'DISPLAY_WIDTH': f'0x{DISPLAY_WIDTH:x}',
        'DISPLAY_HEIGHT': f'0x{DISPLAY_HEIGHT:x}',
        'DISPLAY_DEFAULT_SURFACE': f'0x{DISPLAY_DEFAULT_SURFACE:x}',
        'DISPLAY_SURFACE_ROOT': f'0x{DISPLAY_SURFACE_ROOT:x}',
        'DISPLAY_ONLINE': f'0x{DISPLAY_ONLINE:x}',
        'DISPLAY_FIXED_REFRESH': f'0x{DISPLAY_FIXED_REFRESH:x}',
        'DISPLAY_REQUESTED': f'0x{DISPLAY_REQUESTED:x}',
        'DISPLAY_POWERED': f'0x{DISPLAY_POWERED:x}',
        'DISPLAY_READY': f'0x{DISPLAY_READY:x}',
        'VSYNC_CLIENTS': f'0x{VSYNC_CLIENTS:x}',
    }.items():
        concrete_cpp = concrete_cpp.replace('@' + key + '@', value)
    concrete_cpp = concrete_cpp.replace('@CONCRETE@::', CONCRETE + '::')
    concrete_cpp = concrete_cpp.replace('@OWNED@', '\n'.join(owned))
    concrete_cpp = concrete_cpp.replace('@LEAVES@', '\n'.join(leaves))
    stubs = ''
    for index in sorted(abstract - set(OWNED)):
        stubs += LEAF_STUB.replace('@CONCRETE@', CONCRETE).replace(
            '@INDEX@', str(index))
    concrete_cpp += stubs
    (out / 'LegacyDisplay.cpp').write_text(concrete_cpp)

    assembly = [f'.globl _gta4l_set_refresh\n'
                f'.set _gta4l_set_refresh, {REFRESH_PUBLISHER:#x}\n'
                f'.globl _gta4l_complete_current_swap\n'
                f'.set _gta4l_complete_current_swap, '
                f'{slots[SLOT_COMPLETE_CURRENT_SWAP]:#x}\n'
                f'.globl _gta4l_apply_state_request\n'
                f'.set _gta4l_apply_state_request, '
                f'{slots[SLOT_APPLY_STATE_REQUEST]:#x}\n'
                f'.globl _gta4l_get_display_dimensions\n'
                f'.set _gta4l_get_display_dimensions, '
                f'{slots[SLOT_GET_DISPLAY_DIMENSIONS]:#x}\n'
                f'.globl _gta4l_get_refresh_attributes\n'
                f'.set _gta4l_get_refresh_attributes, '
                f'{slots[SLOT_GET_REFRESH_ATTRIBUTES]:#x}\n'
                f'.globl _native_legacy_vsync_notify\n'
                f'.set _native_legacy_vsync_notify, {VSYNC_NOTIFY:#x}\n'
                f'.globl _native_legacy_surface_create\n'
                f'.set _native_legacy_surface_create, {SURFACE_CREATE:#x}\n'
                f'.globl _native_legacy_surface_allocate\n'
                f'.set _native_legacy_surface_allocate, {SURFACE_ALLOCATE:#x}\n'
                f'.globl _gta4l_original_swap_submit\n'
                f'.set _gta4l_original_swap_submit, {slots[178]:#x}\n'
                f'.globl _gta4l_original_power_request\n'
                f'.set _gta4l_original_power_request, {slots[232]:#x}\n']
    for name, address in fixture['iosurface_getters'].items():
        assembly.append(f'.globl _native_legacy_surface_{name}\n'
                        f'.set _native_legacy_surface_{name}, {int(address, 16):#x}\n')
    assembly += [
        f'.globl __ZTV25{CLASS}\n'
        f'.set __ZTV25{CLASS}, {fixture["legacy_vtable"]:#x} - {ZTV_OFFSET}\n'
        f'.globl __ZN25{CLASS}10gMetaClassE\n'
        f'.set __ZN25{CLASS}10gMetaClassE, {METACLASS:#x}\n'
        f'.globl __ZN25{CLASS}C2EPK11OSMetaClass\n'
        f'.set __ZN25{CLASS}C2EPK11OSMetaClass, {CONSTRUCTOR:#x}\n']
    for name, slot in NAMED.items():
        assembly.append(f'.globl __ZN25{CLASS}{name}\n'
                        f'.set __ZN25{CLASS}{name}, {slots[slot]:#x}\n')
    for name, slot in CONST_NAMED.items():
        assembly.append(f'.globl __ZNK25{CLASS}{name}\n'
                        f'.set __ZNK25{CLASS}{name}, {slots[slot]:#x}\n')
    for index in range(BASE_SLOTS, len(slots)):
        if index in OWNED:
            continue
        assembly.append(f'.globl __ZN25{CLASS}9opaque{index}Ev\n'
                        f'.set __ZN25{CLASS}9opaque{index}Ev, {slots[index]:#x}\n')
    (out / 'original-bindings.S').write_text(''.join(assembly))

    print(f'{out}: {len(slots)} slots, {len(abstract)} abstract, '
          f'{len(OWNED)} owned, {len(slots) - len(abstract) - len(OWNED)} bound')
    if IN_TREE:
        sources = [out / 'LegacyDisplay.cpp', ROOT / PROBE,
                   out / 'original-bindings.S']
        compile_archive(ROOT, sources, out)


def record(path):
    return json.loads(Path(path).read_text().strip().rstrip(','))


def compile_archive(tree, sources, include):
    entry = tree / CXX_RECORD
    if not entry.is_file():
        raise SystemExit(f'no compile record at {entry}')
    unit = record(entry)
    flags = []
    values = list(unit['arguments'])
    index = 0
    while index < len(values):
        value = values[index]
        if value == '-c':
            index += 1
            continue
        if value == '-o':
            index += 2
            continue
        if value == unit['file'] or value.endswith('.cpo'):
            index += 1
            continue
        flags.append(value)
        index += 1
    objects = []
    for source in sources:
        obj = include / (source.name + '.o')
        if source.suffix == '.S':
            subprocess.run(['clang', '-c', '--target=arm64-apple-ios18.0',
                            str(source), '-o', str(obj)], check=True)
        else:
            command = flags + ['-c', str(source), '-o', str(obj),
                               '-I', str(include), '-I', str(source.parent)]
            subprocess.run(command, cwd=unit['directory'], check=True)
        objects.append(obj)
    # The class initializer must only run from the probe: the kernel executes
    # force-loaded __mod_init_func entries at boot, and registering the class
    # twice clears its meta class fields mid-registration.
    for obj in objects:
        if obj.name.startswith('LegacyDisplay'):
            subprocess.run(['llvm-objcopy',
                            '--globalize-symbol=__GLOBAL__sub_I_LegacyDisplay.cpp',
                            '--remove-section=__DATA,__mod_init_func',
                            str(obj)], check=True)
    archive = tree / ARCHIVE
    archive.parent.mkdir(parents=True, exist_ok=True)
    archive.unlink(missing_ok=True)
    subprocess.run(['llvm-ar', 'rcs', str(archive)] +
                   [str(obj) for obj in objects], check=True)
    print(f'{archive}: {len(objects)} objects')


if __name__ == '__main__':
    sys.exit(main())
