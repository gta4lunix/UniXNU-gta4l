/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l Adreno 610 resident GPU service (G4a, gta4l-gpu=5), implemented in
 * Gta4lGpuBringup.c and used by the accelerator user client
 * (Gta4lGpuAccel.cpp). Available after a successful G3b on the same boot.
 * owner is the user client's identity; a client reaches only its own BOs.
 */
#ifndef GTA4L_GPU_SERVICE_H
#define GTA4L_GPU_SERVICE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4L_GPU_SERVICE_BO_MAX 0x00200000u
#define GTA4L_GPU_SERVICE_BUDGET 0x00400000u

struct gta4l_gpu_service_info {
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

int gta4l_gpu_service_info(struct gta4l_gpu_service_info *info);
int gta4l_gpu_bo_alloc(uint32_t bytes, uint32_t owner, uint32_t *handle,
    uint64_t *iova, uint64_t *pa);
int gta4l_gpu_bo_free(uint32_t handle, uint32_t owner);
int gta4l_gpu_bo_phys(uint32_t handle, uint32_t owner, uint64_t *pa,
    uint32_t *bytes);
int gta4l_gpu_submit(uint32_t handle, uint32_t owner, uint32_t offset,
    uint32_t dwords, uint32_t *seqno);
int gta4l_gpu_wait(uint32_t seqno, uint32_t timeout_ms, uint32_t *completed);

#ifdef __cplusplus
}
#endif

#endif /* GTA4L_GPU_SERVICE_H */
