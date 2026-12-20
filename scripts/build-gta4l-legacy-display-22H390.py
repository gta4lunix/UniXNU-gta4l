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
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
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

class @CONCRETE@ : public @CLASS@ {
  OSDeclareDefaultStructors(@CONCRETE@)
  IOMemoryMap *bootMapping = nullptr;
  bool primary = false;
  bool logicalPM = false;
  bool transferred = false;
  bool kicking = false, rekick = false;
  unsigned optValidate = 1, optTransfer = 1, optRetire = 0, optCpuPresent = 1;
  unsigned optFbWc = 1, optFbCached = 1;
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
	if (!vsyncTimer) return;
	if (!vsyncWanted()) return;
	const uint64_t now = mach_absolute_time();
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
	loop->runAction([](OSObject *owner, void *, void *, void *, void *)
	    -> IOReturn {
		static_cast<@CONCRETE@ *>(owner)->armVsync();
		return kIOReturnSuccess;
	}, this);
}

void
@CONCRETE@::stopVsync()
{
	vsyncArmed = false;
	if (!vsyncTimer) return;
	vsyncTimer->cancelTimeout();
	if (IOWorkLoop *loop = getWorkLoop()) loop->removeEventSource(vsyncTimer);
	OSSafeReleaseNULL(vsyncTimer);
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
		*reinterpret_cast<uint32_t *>(reinterpret_cast<char *>(this) +
		    kDisplayWidth) = (uint32_t)video.v_width;
		*reinterpret_cast<uint32_t *>(reinterpret_cast<char *>(this) +
		    kDisplayHeight) = (uint32_t)video.v_height;
		*reinterpret_cast<unsigned char *>(reinterpret_cast<char *>(this) +
		    kDisplayOnline) = 1;
		*reinterpret_cast<unsigned char *>(reinterpret_cast<char *>(this) +
		    kDisplayFixedRefresh) = optVsyncFixed == 1 ? 1 : 0;
		*reinterpret_cast<unsigned char *>(reinterpret_cast<char *>(this) +
		    kDisplayReady) = 1;
		uint32_t width = 0, height = 0;
		gta4l_get_display_dimensions(this, &width, &height);
		valid = width == video.v_width && height == video.v_height;
		if (valid) {
			OSSafeReleaseNULL(bootMapping);
			bootMapping = mapping;
			mapping = nullptr;
			primary = video.v_display == 1;
			valid = gta4lPublishUnitScale(video);
			IOLog("gta4l legacy display: gop %ux%u primary=%u wc=%u cached=%u scale=%s\n",
			    (unsigned)video.v_width, (unsigned)video.v_height,
			    primary ? 1 : 0, optFbWc, optFbCached,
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

void
@CONCRETE@::kickOnce()
{
	if (optTransfer != 1 || transferred || !logicalPM || !bootMapping ||
	    !primary) return;
	const OriginalLegacySwapRequest *request = pendingSwapRequest();
	if (!request || !isValidated(request)) return;
	auto bytes = reinterpret_cast<const unsigned char *>(request);
	OSObject *surface = nullptr;
	memcpy(&surface, bytes + kRequestSurfaces, sizeof(surface));
	uint32_t width = 0, height = 0;
	gta4l_get_display_dimensions(this, &width, &height);
	if (!surface) {
		PE_Video blank = {};
		if (PE_current_console(&blank) ||
		    blank.v_baseAddr != bootMapping->getPhysicalAddress() ||
		    blank.v_width != width || blank.v_height != height ||
		    blank.v_depth != 32 || blank.v_rotate ||
		    !gta4lSurfaceBounds(width, height, blank.v_rowBytes,
		                        bootMapping->getLength(),
		                        bootMapping->getLength())) return;
		volatile void *destination =
		    reinterpret_cast<volatile void *>(
		        bootMapping->getVirtualAddress());
		bool filled = optFbWc == 1
		    ? gta4lFillPixelsNc(const_cast<void *>(destination),
		        bootMapping->getLength(), blank.v_rowBytes, width, height,
		        0xff000000U)
		    : gta4lFillPixels(destination, bootMapping->getLength(),
		        blank.v_rowBytes, width, height, 0xff000000U);
		if (!filled) return;
		__asm__ volatile("dsb sy" ::: "memory");
		transferred = true;
		finishTransfer(request);
		return;
	}
	if (!surface->metaCast("IOSurface")) return;
	IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
	PE_Video video = {};
	uint32_t sourceWidth = 0, sourceHeight = 0;
	if (!gta4lRequestGeometry(bytes, width, height, &sourceWidth,
	                          &sourceHeight)) return;
	bool sameSize = sourceWidth == width && sourceHeight == height;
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
	    video.v_width != width || video.v_height != height ||
	    video.v_depth != 32 || video.v_rotate ||
	    !gta4lSurfaceBounds(width, height, video.v_rowBytes,
	                        bootMapping->getLength(),
	                        bootMapping->getLength())) return;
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
	if (!sourceOwned) {
		uint64_t flushBytes = (uint64_t)sourceStride * sourceHeight;
		if (flushBytes > source->getLength())
			flushBytes = source->getLength();
		FlushPoC_DcacheRegion((uintptr_t)sourcePixels,
		                      (size_t)flushBytes);
	}
	bool copied;
	if (sameSize) {
		copied = optFbWc == 1
		    ? gta4lCopyPixelsNc(const_cast<void *>(scanout),
		        bootMapping->getLength(), video.v_rowBytes, sourcePixels,
		        source->getLength(), sourceStride, width, height)
		    : gta4lCopyPixels(scanout, bootMapping->getLength(),
		        video.v_rowBytes, sourcePixels, source->getLength(),
		        sourceStride, width, height);
	} else {
		copied = gta4lCopyScaled(const_cast<void *>(scanout),
		    bootMapping->getLength(), video.v_rowBytes, sourcePixels,
		    source->getLength(), sourceStride, sourceWidth, sourceHeight,
		    width, height);
	}
	if (!copied) {
		if (sourceOwned) OSSafeReleaseNULL(source);
		return;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (sourceOwned) OSSafeReleaseNULL(source);
	if (gta4lSwapCopied++ == 0)
		IOLog("gta4l legacy display: first frame copied %ux%u from %ux%u\n",
		    (unsigned)width, (unsigned)height, (unsigned)sourceWidth,
		    (unsigned)sourceHeight);
	transferred = true;
	finishTransfer(request);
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('fixture', type=Path, nargs='?')
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    if IN_TREE:
        out = args.out or ROOT / WORK
        if args.fixture is None:
            kernel = ROOT.parent / 'kernel/kernel.macho'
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
