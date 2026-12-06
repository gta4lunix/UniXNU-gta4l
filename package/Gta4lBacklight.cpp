// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// gta4l panel backlight service. The DCS 0x51 path is already proven by the
// diagnostic image: this class only publishes the OS-facing brightness
// interface and forwards requests to gta4l_dsi_set_brightness().
//
// The class cannot be named AppleARMBacklight: AppleARMPlatform already owns
// that class. Like the sheng reference, it copies its vtable and answers the
// getMetaClass slot with the AppleARMBacklight metaclass, so CoreBrightness
// and the sandbox treat it as the built-in display's backlight.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

extern "C" int gta4l_dsi_set_brightness(uint32_t dbv);
extern "C" int gta4l_dsi_panel_sleep(void);
extern "C" int gta4l_dsi_panel_wake(void);
extern "C" int gta4l_dsi_panel_is_asleep(void);
extern "C" volatile uint32_t gta4l_panel_power_state[7];
extern "C" volatile uint32_t gta4l_backlight_sleep[4];
extern "C" volatile uint32_t gta4l_dsi_bright_state[8];
extern "C" volatile uint32_t gta4l_backlight_state[8];

namespace {
constexpr uint32_t kMinLevel = 0x2d;
constexpr uint32_t kMaxLevel = 0xfff;
constexpr uint32_t kBootLevel = 0x7ff;
}

class Gta4lBacklight : public IOService {
	OSDeclareDefaultStructors(Gta4lBacklight)
public:
	bool startBacklight();
	IOReturn setProperties(OSObject *properties) override;
	void free() override;
private:
	IOWorkLoop *loop = nullptr;
	IOTimerEventSource *timer = nullptr;
	uint32_t target = kBootLevel;
	uint32_t requests = 0;
	uint32_t lastDone = 0;
	static const OSMetaClass *gAppleClass;

	static const OSMetaClass *appleMetaClass(const OSMetaClassBase *)
	{
		return gAppleClass;
	}
	bool impersonate()
	{
		enum { kSlots = 320, kGetMetaClass = 7 };
		const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
		gAppleClass = name ?
		    OSMetaClass::getMetaClassWithName(name) : nullptr;
		OSSafeReleaseNULL(name);
		if (!gAppleClass) {
			return false;
		}
		uintptr_t *copy = static_cast<uintptr_t *>(
		    IOMalloc(kSlots * sizeof(uintptr_t)));
		if (!copy) {
			return false;
		}
		memcpy(copy, *reinterpret_cast<uintptr_t **>(this),
		    kSlots * sizeof(uintptr_t));
		copy[kGetMetaClass] = reinterpret_cast<uintptr_t>(&appleMetaClass);
		__asm__ volatile("dmb ish" ::: "memory");
		*reinterpret_cast<uintptr_t **>(this) = copy;
		return true;
	}
	void publish(uint32_t value)
	{
		OSDictionary *brightness = OSDictionary::withCapacity(3);
		OSDictionary *parameters = OSDictionary::withCapacity(1);
		OSNumber *min = OSNumber::withNumber((unsigned long long)kMinLevel, 32);
		OSNumber *max = OSNumber::withNumber((unsigned long long)kMaxLevel, 32);
		OSNumber *current = OSNumber::withNumber((unsigned long long)value, 32);
		if (brightness && parameters && min && max && current) {
			brightness->setObject("min", min);
			brightness->setObject("max", max);
			brightness->setObject("value", current);
			parameters->setObject("brightness", brightness);
			setProperty("IODisplayParameters", parameters);
		}
		OSSafeReleaseNULL(min);
		OSSafeReleaseNULL(max);
		OSSafeReleaseNULL(current);
		OSSafeReleaseNULL(brightness);
		OSSafeReleaseNULL(parameters);
	}
	static IOReturn begin(OSObject *owner, void *, void *, void *, void *)
	{
		(void)owner;
		return kIOReturnSuccess;
	}
	static void timerFired(OSObject *owner, IOTimerEventSource *)
	{
		Gta4lBacklight *self = OSDynamicCast(Gta4lBacklight, owner);
		if (!self) {
			return;
		}
		self->lastDone = (uint32_t)gta4l_dsi_set_brightness(self->target);
		gta4l_backlight_state[3] = self->lastDone;
		gta4l_backlight_state[4] = gta4l_backlight_state[4] + 1;
		gta4l_backlight_state[5] = gta4l_dsi_bright_state[0];
		gta4l_backlight_state[6] = gta4l_dsi_bright_state[1];
		gta4l_backlight_state[7] = gta4l_dsi_bright_state[2];
		self->publish(self->target);
		self->setProperty("gta4l-backlight-requests",
		    OSNumber::withNumber((unsigned long long)self->requests, 32));
		self->setProperty("gta4l-backlight-level",
		    OSNumber::withNumber((unsigned long long)self->target, 32));
		self->setProperty("gta4l-backlight-done",
		    OSNumber::withNumber((unsigned long long)self->lastDone, 32));
	}
};

OSDefineMetaClassAndStructors(Gta4lBacklight, IOService)
const OSMetaClass *Gta4lBacklight::gAppleClass = nullptr;
extern "C" volatile uint32_t gta4l_backlight_state[8] = {0};
extern "C" volatile uint32_t gta4l_backlight_sleep[4] = {0};

extern "C" int
gta4l_backlight_report(char *out, size_t size)
{
	if (!out || !size) {
		return 0;
	}
	return snprintf(out, size,
	    "\ngta4l bl: st=%u req=%u lvl=%03x done=%u set=%u "
	    "dsi=%u/%08x/%08x slp=%u/%u/%u/%u "
	    "pp=%u/%u/%u/%u/%u/%u",
	    gta4l_backlight_state[0], gta4l_backlight_state[1],
	    gta4l_backlight_state[2], gta4l_backlight_state[3],
	    gta4l_backlight_state[4], gta4l_backlight_state[5],
	    gta4l_backlight_state[6], gta4l_backlight_state[7],
	    gta4l_backlight_sleep[0], gta4l_backlight_sleep[1],
	    gta4l_backlight_sleep[2], gta4l_backlight_sleep[3],
	    gta4l_panel_power_state[0], gta4l_panel_power_state[1],
	    gta4l_panel_power_state[3], gta4l_panel_power_state[4],
	    gta4l_panel_power_state[5], gta4l_panel_power_state[6]);
}

bool
Gta4lBacklight::startBacklight()
{
	loop = IOWorkLoop::workLoop();
	timer = IOTimerEventSource::timerEventSource(this,
	    &Gta4lBacklight::timerFired);
	if (!loop || !timer || loop->addEventSource(timer) != kIOReturnSuccess) {
		return false;
	}
	if (loop->runAction(&Gta4lBacklight::begin, this) != kIOReturnSuccess) {
		return false;
	}
	publish(kBootLevel);
	gta4l_backlight_state[0] = 1;
	const bool impersonated = impersonate();
	gta4l_backlight_state[0] = impersonated ? 2 : 1;
	setProperty("gta4l-backlight-stage",
	    OSNumber::withNumber(impersonated ? 2ULL : 1ULL, 32));
	if (impersonated) {
		setProperty("NativeSandboxGrantProcess", "backboardd");
		setProperty("backlight-control", kOSBooleanTrue);
	}
	registerService();
	gta4l_backlight_state[0] = 3;
	return true;
}

IOReturn
Gta4lBacklight::setProperties(OSObject *properties)
{
	OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
	if (!dictionary) {
		return kIOReturnBadArgument;
	}
	OSNumber *brightness = OSDynamicCast(OSNumber,
	    dictionary->getObject("brightness"));
	if (!brightness) {
		return kIOReturnSuccess;
	}
	uint32_t raw = brightness->unsigned32BitValue();
	requests++;
	gta4l_backlight_state[1] = requests;

	if (raw == 0) {
		gta4l_backlight_sleep[0] = gta4l_backlight_sleep[0] + 1;
		gta4l_backlight_sleep[2] =
		    (uint32_t)gta4l_dsi_panel_sleep();
		gta4l_backlight_state[2] = 0;
		gta4l_backlight_state[3] = gta4l_backlight_sleep[2];
		publish(0);
		return kIOReturnSuccess;
	}

	/*
	 * The panel may have been put to sleep by the framebuffer's selector-12
	 * RequestPowerChange hook rather than by brightness 0. The shared state
	 * makes this wake idempotent.
	 */
	if (gta4l_dsi_panel_is_asleep()) {
		gta4l_backlight_sleep[1] = gta4l_backlight_sleep[1] + 1;
		gta4l_backlight_sleep[3] =
		    (uint32_t)gta4l_dsi_panel_wake();
	}

	uint32_t value = raw;
	if (value < kMinLevel) {
		value = kMinLevel;
	}
	if (value > kMaxLevel) {
		value = kMaxLevel;
	}
	target = value;
	gta4l_backlight_state[2] = target;
	lastDone = (uint32_t)gta4l_dsi_set_brightness(target);
	gta4l_backlight_state[3] = lastDone;
	gta4l_backlight_state[4] = gta4l_backlight_state[4] + 1;
	gta4l_backlight_state[5] = gta4l_dsi_bright_state[0];
	gta4l_backlight_state[6] = gta4l_dsi_bright_state[1];
	gta4l_backlight_state[7] = gta4l_dsi_bright_state[2];
	publish(target);
	return kIOReturnSuccess;
}

void
Gta4lBacklight::free()
{
	OSSafeReleaseNULL(timer);
	OSSafeReleaseNULL(loop);
	IOService::free();
}

extern "C" void
gta4l_backlight_start(void)
{
	Gta4lBacklight *backlight = OSTypeAlloc(Gta4lBacklight);
	if (!backlight || !backlight->init() ||
	    !backlight->attach(IOService::getPlatform()) ||
	    !backlight->startBacklight()) {
		if (backlight) {
			backlight->release();
		}
		return;
	}
	backlight->release();
}
