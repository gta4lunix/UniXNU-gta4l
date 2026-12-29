// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board-local lifecycle for the catalog AppleKeyStoreState component.
//
// This is deliberately narrower than the reference probe it is adapted from
// (xVanTuring/UniXNU-tb128fu a9c3863 package/KeyStoreProbe.cpp): it publishes
// the owned AppleKeyStore only for an explicit ephemeral offline fixture.  It
// never loads or substitutes AppleSEPKeyStore, never supplies a keybag,
// passcode or data-protection operation, and never writes boot-progress
// extension rows.  The component wraps keys in software from the platform
// identity returned below; that is not hardware protection and secures
// nothing.  The component refuses selector 31 and every other selector
// outside the qualified state/bookkeeping/wrapping set.
//
// The publication gate requires all of:
//   offline-key-events=1  - explicit request for this offline probe
//   aks=1                 - state answers and software wrapping enabled
//   /chosen/ephemeral-storage == u32 1, or persistent /chosen with the
//   explicit gta4l-key-fixture=1 opt-in
//   offline-keystore absent/0
//   no AppleKeyStore metaclass already registered
//
// The service is not published at all when any gate fails.  Counters are
// read-only observations for the panic suffix; nothing here changes policy.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <kern/task.h>
#include <sys/proc.h>
#include <stdarg.h>
#include <stdint.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_keyevents_static_init(void)
    __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);

extern "C" {
volatile uint32_t native_keyevents_stage;
volatile uint32_t native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;

volatile uint32_t native_aks_opens;
volatile uint32_t native_aks_calls;
volatile uint32_t native_aks_errors;
volatile uint32_t native_aks_last_selector = UINT32_MAX;
volatile int32_t native_aks_last_status;

static volatile uint32_t aks_selector_calls[128];
static volatile uint32_t aks_selector_errors[128];
static volatile int32_t aks_selector_status[128];

#define AKS_PROC_MAX 4
struct AksProc {
	int pid;
	char name[12];
	uint32_t opens, calls, errors;
	uint32_t selector10_calls, selector10_errors;
};
struct AksIdentity {
	int pid;
	char name[12];
};
struct AksSelectorFail {
	bool valid;
	uint32_t pid;
	uint32_t count;
	int32_t status;
	char name[12];
};
static AksProc aksProcs[AKS_PROC_MAX];
static unsigned aksProcCount;
static uint32_t aks_untracked_opens, aks_untracked_calls, aks_untracked_errors;
static AksSelectorFail aksSelectorFail[2];

static int
aks_selector_fail_slot(uint32_t selector)
{
	if (selector == 10) {
		return 0;
	}
	if (selector == 31) {
		return 1;
	}
	return -1;
}

static void
aks_read_identity(AksIdentity *identity)
{
	task_t task = current_task();
	proc_t proc = (task != TASK_NULL) ? (proc_t)get_bsdtask_info(task) : nullptr;
	const char *name = (proc != nullptr) ? proc_best_name(proc) : nullptr;

	identity->pid = (proc != nullptr) ? proc_pid(proc) : 0;
	if (name != nullptr) {
		strlcpy(identity->name, name, sizeof(identity->name));
	} else {
		identity->name[0] = 0;
	}
}

static AksProc *
aks_proc_for(const AksIdentity *identity)
{
	for (unsigned i = 0; i < aksProcCount; ++i) {
		if (aksProcs[i].pid == identity->pid) {
			return &aksProcs[i];
		}
	}
	if (identity->pid == 0 || aksProcCount >= AKS_PROC_MAX) {
		return nullptr;
	}
	AksProc *slot = &aksProcs[aksProcCount++];
	slot->pid = identity->pid;
	slot->opens = slot->calls = slot->errors = 0;
	slot->selector10_calls = slot->selector10_errors = 0;
	strlcpy(slot->name, identity->name, sizeof(slot->name));
	return slot;
}

void
native_keyevents_open_refused(void)
{
	native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}

// aks=1 enables the state answers.  It is cached because this is read
// from every user-client open.
bool
native_aks_state_enabled(void)
{
	static int cached = -1;

	if (cached < 0) {
		unsigned value = 1;

		(void)PE_parse_boot_argn("aks", &value, sizeof(value));
		cached = value == 1;
	}
	return cached == 1;
}

// aks-sls=<0..7> overrides the reported lock state.  The default is
// 0 (unlocked), matching the reference state convention; 3 is MobileKeyBag's
// "no passcode" value and is available only as an explicit diagnostic.
uint32_t
native_aks_lock_state(void)
{
	static int cached = -1;

	if (cached < 0) {
		unsigned value = 3;

		if (!PE_parse_boot_argn("aks-sls", &value,
		    sizeof(value)) || value > 7) {
			value = 3;
		}
		cached = (int)value;
	}
	return (uint32_t)cached;
}

// The upstream component derives its software wrap key from the device identity
// the board returns here.  /chosen/unique-chip-id is the payload's declared
// platform identity; it is public and predictable on this fixture, so the
// wrapping protects nothing.  At least 8 non-zero bytes are required.
size_t
native_aks_device_id(uint8_t *out, size_t capacity)
{
	IORegistryEntry *chosen;
	OSData *id;
	size_t length = 0;

	if ((out == nullptr) || (capacity == 0)) {
		return 0;
	}
	chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	id = (chosen != nullptr) ?
	    OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
	if ((id != nullptr) && (id->getLength() >= 8) &&
	    (id->getLength() <= capacity)) {
		const uint8_t *bytes =
		    static_cast<const uint8_t *>(id->getBytesNoCopy());
		bool nonzero = false;

		for (unsigned i = 0; i < id->getLength(); ++i) {
			out[i] = bytes[i];
			nonzero |= bytes[i] != 0;
		}
		if (nonzero) {
			length = id->getLength();
		}
	}
	if (chosen != nullptr) {
		chosen->release();
	}
	return length;
}

void
native_aks_opened(void)
{
	AksIdentity identity;
	AksProc *proc;

	native_aks_opens = native_aks_opens + 1;
	aks_read_identity(&identity);
	proc = aks_proc_for(&identity);
	if (proc != nullptr) {
		proc->opens = proc->opens + 1;
	} else {
		aks_untracked_opens = aks_untracked_opens + 1;
	}
	if (native_aks_opens <= 8) {
		IOLog("gta4l key store: open pid=%d name=%s opens=%u\n",
		    identity.pid, identity.name[0] ? identity.name : "?",
		    native_aks_opens);
	}
}

void
native_aks_call(uint32_t selector, int32_t result)
{
	AksIdentity identity;
	AksProc *proc;

	native_aks_calls = native_aks_calls + 1;
	native_aks_last_selector = selector;
	native_aks_last_status = result;
	aks_read_identity(&identity);
	proc = aks_proc_for(&identity);
	if (proc != nullptr) {
		proc->calls = proc->calls + 1;
		if (selector == 10) {
			proc->selector10_calls = proc->selector10_calls + 1;
		}
		if (result != 0) {
			proc->errors = proc->errors + 1;
			if (selector == 10) {
				proc->selector10_errors = proc->selector10_errors + 1;
			}
		}
	} else {
		aks_untracked_calls = aks_untracked_calls + 1;
		if (result != 0) {
			aks_untracked_errors = aks_untracked_errors + 1;
		}
	}
	if (result != 0) {
		int slot = aks_selector_fail_slot(selector);

		native_aks_errors = native_aks_errors + 1;
		if (slot >= 0) {
			AksSelectorFail *fail = &aksSelectorFail[slot];

			if (!fail->valid || fail->pid != (uint32_t)identity.pid) {
				fail->count = 0;
			}
			fail->valid = true;
			fail->pid = (uint32_t)identity.pid;
			fail->status = result;
			fail->count = fail->count + 1;
			strlcpy(fail->name, identity.name,
			    sizeof(fail->name));
		}
	}
	if (selector < 128) {
		aks_selector_calls[selector] = aks_selector_calls[selector] + 1;
		aks_selector_status[selector] = result;
		if (result != 0) {
			aks_selector_errors[selector] =
			    aks_selector_errors[selector] + 1;
		}
	}
}

static unsigned
aks_appendf(char *out, unsigned capacity, unsigned at, const char *format, ...)
    __attribute__((format(printf, 4, 5)));

static unsigned
aks_appendf(char *out, unsigned capacity, unsigned at, const char *format, ...)
{
	va_list arguments;
	int written;

	if (at >= capacity) {
		return capacity;
	}
	va_start(arguments, format);
	written = vsnprintf(out + at, capacity - at, format, arguments);
	va_end(arguments);
	if (written < 0) {
		return capacity;
	}
	if ((unsigned)written >= capacity - at) {
		return capacity;
	}
	return at + (unsigned)written;
}

// Bounded, read-only text for the panic suffix.  Only selectors that were
// actually called are listed; failures are named separately so a later
// selector cannot hide an earlier refused operation.
unsigned
native_aks_summary(char *out, unsigned capacity)
{
	unsigned at = 0;

	if (out == nullptr || capacity == 0) {
		return 0;
	}
	out[0] = 0;
	at = aks_appendf(out, capacity, at, "%u/%d/%u/%u/%u/%u",
	    native_keyevents_stage, (int)native_keyevents_status,
	    native_keyevents_refused_opens, native_aks_opens,
	    native_aks_calls, native_aks_errors);
	{
		static const uint32_t attributed[] = {10, 31};

		for (unsigned i = 0; i < sizeof(attributed) / sizeof(attributed[0]);
		    ++i) {
			const AksSelectorFail *fail = &aksSelectorFail[i];

			if (fail->valid) {
				at = aks_appendf(out, capacity, at,
				    " f%u=%u:%.8s/%u/%x", attributed[i],
				    fail->pid,
				    fail->name[0] ? fail->name : "?",
				    fail->count, (unsigned)fail->status);
			}
		}
	}
	if (aks_selector_calls[10] || aks_selector_calls[11]) {
		at = aks_appendf(out, capacity, at, " w=%u/%u/%u/%u",
		    aks_selector_calls[10], aks_selector_errors[10],
		    aks_selector_calls[11], aks_selector_errors[11]);
	}
	if (aks_untracked_opens || aks_untracked_calls ||
	    aks_untracked_errors) {
		at = aks_appendf(out, capacity, at, " u=%u/%u/%u",
		    aks_untracked_opens, aks_untracked_calls,
		    aks_untracked_errors);
	}
	return at;
}

static void
native_keyevents_probe_once(void)
{
	unsigned enabled = 1, state = 1, original = 0;
	unsigned fixture = 0;

	if (native_keyevents_stage != 0) {
		return;
	}
	if (PE_parse_boot_argn("offline-key-events", &enabled,
	    sizeof(enabled)) && enabled != 1) {
		return;
	}
	if (PE_parse_boot_argn("aks", &state, sizeof(state)) && state != 1) {
		return;
	}
	native_keyevents_stage = 1;
	native_keyevents_status = kIOReturnNotPermitted;
	PE_parse_boot_argn("offline-keystore", &original, sizeof(original));
	if (original != 0) {
		return;
	}

	// The stand-in answers for the ephemeral handoff or, on the persistent
	// Data fixture, only when gta4l-key-fixture=1 explicitly asks for it.
	// Reading /chosen directly keeps the check on the actual handoff.
	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (chosen == nullptr) {
		native_keyevents_status = kIOReturnNoDevice;
		return;
	}
	OSData *data = OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage"));
	uint32_t ephemeral = 0;
	bool fixture_mode = false;

	if (data != nullptr && data->getLength() == sizeof(ephemeral)) {
		memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
	}
	if (PE_parse_boot_argn("gta4l-key-fixture", &fixture, sizeof(fixture))) {
		fixture_mode = fixture == 1;
	}
	OSSafeReleaseNULL(chosen);
	if (ephemeral != 1 && !(ephemeral == 0 && fixture_mode)) {
		native_keyevents_status = kIOReturnNotPermitted;
		return;
	}

	const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
	bool absent = name != nullptr &&
	    OSMetaClass::getMetaClassWithName(name) == nullptr;

	OSSafeReleaseNULL(name);
	if (!absent) {
		native_keyevents_status = kIOReturnExclusiveAccess;
		return;
	}

	IOService *provider = IOService::getResourceService();
	if (provider == nullptr) {
		native_keyevents_status = kIOReturnNoDevice;
		return;
	}

	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (handle == nullptr) {
		native_keyevents_status = kIOReturnNoMemory;
		return;
	}
	native_keyevents_static_init();
	native_keyevents_status = OSMetaClass::postModLoad(handle);
	if (native_keyevents_status != 0) {
		return;
	}
	native_keyevents_stage = 2;

	IOService *service = native_keyevents_allocate();
	bool initialized = service != nullptr && service->init();
	bool attached = initialized && service->attach(provider);
	bool started = attached && service->start(provider);

	if (!started) {
		if (attached) {
			service->detach(provider);
		}
		OSSafeReleaseNULL(service);
		native_keyevents_status = kIOReturnError;
		return;
	}
	native_keyevents_service = (uintptr_t)service;
	native_keyevents_status = kIOReturnSuccess;
	native_keyevents_stage = 3;
}
}  // extern "C"

// Called from the board display probe before the display lifecycle.  It is a
// real definition so the archive is linked; the function itself is inert
// unless the complete gate above is satisfied.
extern "C" void
native_keyevents_probe(void)
{
	char summary[160];

	native_keyevents_probe_once();
	native_aks_summary(summary, sizeof(summary));
	IOLog("gta4l key store: probe %s\n", summary);
}
