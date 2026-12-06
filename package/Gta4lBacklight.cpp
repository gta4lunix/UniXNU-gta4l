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

extern "C" int gta4l_dsi_set_brightness(uint32_t dbv);
extern "C" volatile uint32_t gta4l_dsi_bright_state[8];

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
	static void timerFired(OSObject *owner, IOTimerEventSource *)
	{
		Gta4lBacklight *self = OSDynamicCast(Gta4lBacklight, owner);
		if (!self) {
			return;
		}
		self->lastDone = (uint32_t)gta4l_dsi_set_brightness(self->target);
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

bool
Gta4lBacklight::startBacklight()
{
	loop = IOWorkLoop::workLoop();
	timer = IOTimerEventSource::timerEventSource(this,
	    &Gta4lBacklight::timerFired);
	if (!loop || !timer || loop->addEventSource(timer) != kIOReturnSuccess) {
		return false;
	}
	publish(kBootLevel);
	const bool impersonated = impersonate();
	setProperty("gta4l-backlight-stage",
	    OSNumber::withNumber(impersonated ? 2ULL : 1ULL, 32));
	if (impersonated) {
		setProperty("NativeSandboxGrantProcess", "backboardd");
		setProperty("backlight-control", kOSBooleanTrue);
	}
	registerService();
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
	uint32_t value = brightness->unsigned32BitValue();
	if (value < kMinLevel) {
		value = kMinLevel;
	}
	if (value > kMaxLevel) {
		value = kMaxLevel;
	}
	target = value;
	requests++;
	if (timer) {
		timer->setTimeoutUS(1);
	}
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
