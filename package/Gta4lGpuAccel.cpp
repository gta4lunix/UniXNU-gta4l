// SPDX-License-Identifier: BSD-2-Clause-Patent
// gta4l Adreno 610 G4a: the registry service "Gta4lGpu" and its user client.
//
// Published only by the default-off gta4l-gpu=5 rung after G3b passed on the
// same boot (Gta4lGpuBringup.c). Userspace opens it with
// GTA4L_GPU_UC_OPEN_TYPE and drives the resident GPU service
// (Gta4lGpuService.h) through the Gta4lGpuUserABI.h methods: query, BO
// allocation, write-combined CPU maps of its own BOs, indirect-buffer
// submission and fence waits. This is a plain IOService, not an
// IOAcceleratorES: Metal discovery does not match it, so the original
// software rendering path of the OS is unchanged. Each client reaches only
// the BOs it allocated; they are freed when it closes. Submitted PM4 runs in
// the one shared GPU address space (ring, memptrs and the GOP included), so
// only administrator (root) tasks may open a client.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <sys/proc.h>
#include "Gta4lGpuService.h"
#include "Gta4lGpuUserABI.h"

extern "C" int gta4l_gpu_accel_publish(void);
extern "C" void gta4l_log_flush_now(void);

#define GTA4L_GPU_UC_MAX_BOS 16u

class Gta4lGpu : public IOService {
	OSDeclareDefaultStructors(Gta4lGpu)
public:
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(Gta4lGpu, IOService)

class Gta4lGpuUserClient : public IOUserClient {
	OSDeclareDefaultStructors(Gta4lGpuUserClient)
	task_t fTask;
	uint32_t fOwner;
	uint32_t fHandles[GTA4L_GPU_UC_MAX_BOS];
	IOMemoryMap *fMaps[GTA4L_GPU_UC_MAX_BOS];
	IOLock *fLock;
	bool fClosed;

	int slotFor(uint32_t handle) const;
	void releaseAll();
	IOReturn query(IOExternalMethodArguments *a);
	IOReturn boAlloc(IOExternalMethodArguments *a);
	IOReturn boFree(IOExternalMethodArguments *a);
	IOReturn submit(IOExternalMethodArguments *a);
	IOReturn wait(IOExternalMethodArguments *a);
	IOReturn cpuMap(IOExternalMethodArguments *a);
	IOReturn report(IOExternalMethodArguments *a);
public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties) override;
	IOReturn clientClose() override;
	void free() override;
	IOReturn externalMethod(uint32_t selector,
	    IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) override;
};

OSDefineMetaClassAndStructors(Gta4lGpuUserClient, IOUserClient)

static Gta4lGpu *gService;
static uint32_t gNextOwner = 1u;

static IOReturn
status_to_io(int status)
{
	return status == 0 ? kIOReturnSuccess :
	    (status == -3 ? kIOReturnTimeout : kIOReturnBadArgument);
}

IOReturn
Gta4lGpu::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	Gta4lGpuUserClient *client;

	if (handler == nullptr || type != GTA4L_GPU_UC_OPEN_TYPE) {
		return kIOReturnUnsupported;
	}
	if (IOUserClient::clientHasPrivilege(securityID,
	    kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		return kIOReturnNotPrivileged;
	}
	client = new Gta4lGpuUserClient;
	if (client == nullptr) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type, properties) ||
	    !client->attach(this)) {
		client->release();
		return kIOReturnNoResources;
	}
	if (!client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnNoResources;
	}
	*handler = client;
	return kIOReturnSuccess;
}

bool
Gta4lGpuUserClient::initWithTask(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type,
	    properties)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	for (uint32_t i = 0; i < GTA4L_GPU_UC_MAX_BOS; i++) {
		fHandles[i] = 0;
		fMaps[i] = nullptr;
	}
	fClosed = false;
	fOwner = OSIncrementAtomic(reinterpret_cast<volatile SInt32 *>(&gNextOwner));
	return fLock != nullptr;
}

int
Gta4lGpuUserClient::slotFor(uint32_t handle) const
{
	for (uint32_t i = 0; i < GTA4L_GPU_UC_MAX_BOS; i++) {
		if (handle != 0 && fHandles[i] == handle) {
			return static_cast<int>(i);
		}
	}
	return -1;
}

void
Gta4lGpuUserClient::releaseAll()
{
	for (uint32_t i = 0; i < GTA4L_GPU_UC_MAX_BOS; i++) {
		if (fMaps[i] != nullptr) {
			fMaps[i]->release();
			fMaps[i] = nullptr;
		}
		if (fHandles[i] != 0) {
			(void)gta4l_gpu_bo_free(fHandles[i], fOwner);
			fHandles[i] = 0;
		}
	}
}

IOReturn
Gta4lGpuUserClient::clientClose()
{
	IOLockLock(fLock);
	fClosed = true;
	releaseAll();
	IOLockUnlock(fLock);
	terminate();
	return kIOReturnSuccess;
}

void
Gta4lGpuUserClient::free()
{
	if (fLock != nullptr) {
		IOLockLock(fLock);
		releaseAll();
		IOLockUnlock(fLock);
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOUserClient::free();
}

#define IN_STRUCT(type) \
	(a->structureInput != nullptr && \
	a->structureInputSize == sizeof(type) ? \
	static_cast<const type *>(a->structureInput) : nullptr)
#define OUT_STRUCT(type) \
	(a->structureOutput != nullptr && \
	a->structureOutputSize >= sizeof(type) ? \
	static_cast<type *>(a->structureOutput) : nullptr)

IOReturn
Gta4lGpuUserClient::query(IOExternalMethodArguments *a)
{
	struct gta4l_gpu_uc_query *out = OUT_STRUCT(struct gta4l_gpu_uc_query);
	struct gta4l_gpu_service_info info;

	if (out == nullptr || gta4l_gpu_service_info(&info) != 0) {
		return kIOReturnBadArgument;
	}
	memset(out, 0, sizeof(*out));
	out->abi = GTA4L_GPU_UC_ABI;
	out->version = GTA4L_GPU_UC_VERSION;
	out->chip_id = info.chip_id;
	out->gmem_bytes = info.gmem_bytes;
	out->gmem_iova = info.gmem_iova;
	out->sqe_version = info.sqe_version;
	out->va_base = info.va_base;
	out->va_limit = info.va_limit;
	out->gfx3d_hz = info.gfx3d_hz;
	out->completed = info.completed;
	out->submitted = info.submitted;
	out->allocated = info.allocated;
	a->structureOutputSize = sizeof(*out);
	return kIOReturnSuccess;
}

IOReturn
Gta4lGpuUserClient::boAlloc(IOExternalMethodArguments *a)
{
	const struct gta4l_gpu_uc_bo_alloc_in *in =
	    IN_STRUCT(struct gta4l_gpu_uc_bo_alloc_in);
	struct gta4l_gpu_uc_bo_alloc_out *out =
	    OUT_STRUCT(struct gta4l_gpu_uc_bo_alloc_out);
	uint32_t handle = 0;
	uint64_t iova = 0;
	uint64_t pa = 0;
	uint32_t bytes = 0;
	int slot;

	if (in == nullptr || out == nullptr || in->flags != 0) {
		return kIOReturnBadArgument;
	}
	slot = -1;
	for (uint32_t i = 0; i < GTA4L_GPU_UC_MAX_BOS; i++) {
		if (fHandles[i] == 0) {
			slot = static_cast<int>(i);
			break;
		}
	}
	if (slot < 0) {
		return kIOReturnNoResources;
	}
	if (gta4l_gpu_bo_alloc(in->bytes, fOwner, &handle, &iova, &pa) != 0 ||
	    gta4l_gpu_bo_phys(handle, fOwner, &pa, &bytes) != 0) {
		return kIOReturnNoMemory;
	}
	fHandles[slot] = handle;
	out->handle = handle;
	out->bytes = bytes;
	out->iova = iova;
	a->structureOutputSize = sizeof(*out);
	return kIOReturnSuccess;
}

IOReturn
Gta4lGpuUserClient::boFree(IOExternalMethodArguments *a)
{
	const struct gta4l_gpu_uc_handle *in = IN_STRUCT(struct gta4l_gpu_uc_handle);
	int slot = in != nullptr ? slotFor(in->handle) : -1;
	int status;

	if (slot < 0) {
		return kIOReturnBadArgument;
	}
	if (fMaps[slot] != nullptr) {
		fMaps[slot]->release();
		fMaps[slot] = nullptr;
	}
	status = gta4l_gpu_bo_free(fHandles[slot], fOwner);
	if (status == 0) {
		fHandles[slot] = 0;
	}
	return status_to_io(status);
}

IOReturn
Gta4lGpuUserClient::submit(IOExternalMethodArguments *a)
{
	const struct gta4l_gpu_uc_submit_in *in =
	    IN_STRUCT(struct gta4l_gpu_uc_submit_in);
	struct gta4l_gpu_uc_fence *out = OUT_STRUCT(struct gta4l_gpu_uc_fence);
	uint32_t seqno = 0;
	int status;

	if (in == nullptr || out == nullptr || in->flags != 0 ||
	    slotFor(in->handle) < 0) {
		return kIOReturnBadArgument;
	}
	status = gta4l_gpu_submit(in->handle, fOwner, in->offset, in->dwords,
	    &seqno);
	out->seqno = seqno;
	out->timeout_ms = 0;
	a->structureOutputSize = sizeof(*out);
	return status_to_io(status);
}

IOReturn
Gta4lGpuUserClient::wait(IOExternalMethodArguments *a)
{
	const struct gta4l_gpu_uc_fence *in = IN_STRUCT(struct gta4l_gpu_uc_fence);
	struct gta4l_gpu_uc_fence *out = OUT_STRUCT(struct gta4l_gpu_uc_fence);
	uint32_t completed = 0;
	int status;

	if (in == nullptr || out == nullptr) {
		return kIOReturnBadArgument;
	}
	status = gta4l_gpu_wait(in->seqno, in->timeout_ms, &completed);
	out->seqno = completed;
	out->timeout_ms = in->timeout_ms;
	a->structureOutputSize = sizeof(*out);
	return status_to_io(status);
}

IOReturn
Gta4lGpuUserClient::cpuMap(IOExternalMethodArguments *a)
{
	const struct gta4l_gpu_uc_handle *in = IN_STRUCT(struct gta4l_gpu_uc_handle);
	struct gta4l_gpu_uc_cpu_map_out *out =
	    OUT_STRUCT(struct gta4l_gpu_uc_cpu_map_out);
	int slot = in != nullptr ? slotFor(in->handle) : -1;
	IOMemoryDescriptor *md;
	uint64_t pa = 0;
	uint32_t bytes = 0;

	if (slot < 0 || out == nullptr ||
	    gta4l_gpu_bo_phys(fHandles[slot], fOwner, &pa, &bytes) != 0) {
		return kIOReturnBadArgument;
	}
	if (fMaps[slot] == nullptr) {
		md = IOMemoryDescriptor::withPhysicalAddress(
		    static_cast<IOPhysicalAddress>(pa), bytes, kIODirectionInOut);
		if (md == nullptr) {
			return kIOReturnNoMemory;
		}
		/* Write-combined like the GPU's normal non-cacheable view, so
		 * neither side needs cache maintenance. */
		fMaps[slot] = md->createMappingInTask(fTask, 0,
		    kIOMapAnywhere | kIOMapWriteCombineCache);
		md->release();
		if (fMaps[slot] == nullptr) {
			return kIOReturnNoMemory;
		}
	}
	out->address = fMaps[slot]->getAddress();
	out->bytes = fMaps[slot]->getLength();
	a->structureOutputSize = sizeof(*out);
	return kIOReturnSuccess;
}

IOReturn
Gta4lGpuUserClient::report(IOExternalMethodArguments *a)
{
	const struct gta4l_gpu_uc_report *in = IN_STRUCT(struct gta4l_gpu_uc_report);
	char text[GTA4L_GPU_UC_REPORT_BYTES + 1];
	char name[20];

	if (in == nullptr || in->length > GTA4L_GPU_UC_REPORT_BYTES) {
		return kIOReturnBadArgument;
	}
	for (uint32_t i = 0; i < in->length; i++) {
		char c = in->text[i];

		text[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
	}
	text[in->length] = '\0';
	proc_selfname(name, sizeof(name));
	IOLog("GTA4L-GPU g4 client %s code=%u %s\n", name, in->code, text);
	gta4l_log_flush_now();
	return kIOReturnSuccess;
}

IOReturn
Gta4lGpuUserClient::externalMethod(uint32_t selector,
    IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
    OSObject *target, void *reference)
{
	IOReturn status;

	(void)dispatch;
	(void)target;
	(void)reference;
	if (arguments == nullptr) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	if (fClosed) {
		IOLockUnlock(fLock);
		return kIOReturnNotOpen;
	}
	switch (selector) {
	case GTA4L_GPU_UC_QUERY:
		status = query(arguments);
		break;
	case GTA4L_GPU_UC_BO_ALLOC:
		status = boAlloc(arguments);
		break;
	case GTA4L_GPU_UC_BO_FREE:
		status = boFree(arguments);
		break;
	case GTA4L_GPU_UC_SUBMIT:
		status = submit(arguments);
		break;
	case GTA4L_GPU_UC_WAIT:
		status = wait(arguments);
		break;
	case GTA4L_GPU_UC_BO_CPU_MAP:
		status = cpuMap(arguments);
		break;
	case GTA4L_GPU_UC_REPORT:
		status = report(arguments);
		break;
	default:
		status = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(fLock);
	return status;
}

extern "C" int
gta4l_gpu_accel_publish(void)
{
	Gta4lGpu *service;

	if (gService != nullptr) {
		return 0;
	}
	service = new Gta4lGpu;
	if (service == nullptr || !service->init() ||
	    !service->attach(IOService::getPlatform())) {
		if (service != nullptr) {
			service->release();
		}
		return -1;
	}
	service->setName(GTA4L_GPU_UC_CLASS);
	service->setProperty("Gta4lGpuAbi",
	    static_cast<unsigned long long>(GTA4L_GPU_UC_ABI), 32);
	service->registerService();
	gService = service;
	IOLog("GTA4L-GPU g4 service %s registered\n", GTA4L_GPU_UC_CLASS);
	gta4l_log_flush_now();
	return 0;
}
