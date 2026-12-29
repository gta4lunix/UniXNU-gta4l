/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l Adreno 610 G4a user-client ABI (service class "Gta4lGpu").
 *
 * Shared by the kernel user client (Gta4lGpuAccel.cpp) and userspace
 * clients. Selectors use the NativeAdrenoABI v2 numbers for the methods
 * this subset implements; the structures are this board's own and are not
 * wire-compatible with NativeAdrenoABI v2 (UniXNU Adreno740). Every method
 * passes one structure in and/or one structure out (IOConnectCallStructMethod).
 */
#ifndef GTA4L_GPU_USER_ABI_H
#define GTA4L_GPU_USER_ABI_H

#include <stdint.h>

#define GTA4L_GPU_UC_CLASS "Gta4lGpu"
#define GTA4L_GPU_UC_OPEN_TYPE 0x47343130u	/* "G410" */
#define GTA4L_GPU_UC_ABI 0x47413130u		/* "GA10" */
#define GTA4L_GPU_UC_VERSION 1u

enum {
	GTA4L_GPU_UC_QUERY = 1,
	GTA4L_GPU_UC_BO_ALLOC = 2,
	GTA4L_GPU_UC_BO_FREE = 4,
	GTA4L_GPU_UC_SUBMIT = 5,
	GTA4L_GPU_UC_WAIT = 6,
	GTA4L_GPU_UC_BO_CPU_MAP = 13,
	GTA4L_GPU_UC_REPORT = 100,
	GTA4L_GPU_UC_METHODS = 101
};

struct gta4l_gpu_uc_query {
	uint32_t abi;
	uint32_t version;
	uint32_t chip_id;
	uint32_t gmem_bytes;
	uint32_t gmem_iova;
	uint32_t sqe_version;
	uint64_t va_base;
	uint64_t va_limit;
	uint32_t gfx3d_hz;
	uint32_t completed;
	uint32_t submitted;
	uint32_t allocated;
};

struct gta4l_gpu_uc_bo_alloc_in {
	uint32_t bytes;
	uint32_t flags;		/* 0 */
};

struct gta4l_gpu_uc_bo_alloc_out {
	uint32_t handle;
	uint32_t bytes;		/* rounded to 4 KiB */
	uint64_t iova;
};

struct gta4l_gpu_uc_handle {
	uint32_t handle;
	uint32_t reserved;
};

struct gta4l_gpu_uc_submit_in {
	uint32_t handle;	/* BO holding the PM4 */
	uint32_t offset;	/* bytes, 4-aligned */
	uint32_t dwords;
	uint32_t flags;		/* 0 */
};

struct gta4l_gpu_uc_fence {
	uint32_t seqno;
	uint32_t timeout_ms;	/* wait input; ignored on submit output */
};

struct gta4l_gpu_uc_cpu_map_out {
	uint64_t address;	/* write-combined, in the caller's task */
	uint64_t bytes;
};

#define GTA4L_GPU_UC_REPORT_BYTES 120u
struct gta4l_gpu_uc_report {
	uint32_t code;
	uint32_t length;
	char text[GTA4L_GPU_UC_REPORT_BYTES];
};

#endif /* GTA4L_GPU_USER_ABI_H */
