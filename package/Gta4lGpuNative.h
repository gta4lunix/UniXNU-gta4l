/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l Adreno 610 rung 6 (gta4l-gpu=6): hand the powered GPU to NativeAdreno,
 * the kernel driver NativeMetal talks to (NativeAdrenoABI v2).
 *
 * Gta4lGpuBringup.c runs G1, the verified G2 power-up and reads the pinned
 * SQE, then calls gta4l_gpu_native_start() (Gta4lGpuNative.cpp, built into
 * libGta4lNativeAdreno.a by scripts/build-gta4l-native-adreno.py). A kernel
 * without that archive links the weak default in Gta4lGpuBringup.c, which
 * reports the rung as unavailable.
 */
#ifndef GTA4L_GPU_NATIVE_H
#define GTA4L_GPU_NATIVE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4L_GPU_NATIVE_ZAP_FAILED 0
#define GTA4L_GPU_NATIVE_ZAP_OK 1
#define GTA4L_GPU_NATIVE_ZAP_UNSUPPORTED 2

struct gta4l_gpu_native_io {
	volatile uint8_t *kgsl;		/* GPU registers, mapped Device-nGnRE */
	uint32_t kgsl_bytes;
	volatile uint8_t *smmu;		/* adreno_smmu, mapped Device-nGnRE */
	uint32_t smmu_bytes;
	/* gpucc and gcc, read only for the GDSC/PLL/branch state the
	 * diagnostics log (they stay readable with the GPU collapsed). */
	volatile uint8_t *gpucc;
	uint32_t gpucc_bytes;
	volatile uint8_t *gcc;
	uint32_t gcc_bytes;
	const uint8_t *sqe;		/* the whole pinned a630_sqe.fw */
	uint32_t sqe_bytes;
	/* The verified A610 hw_init step program; 1 when every step ran. */
	int (*hwinit)(void);
	/* ZAP load and TZ authentication: GTA4L_GPU_NATIVE_ZAP_*. */
	int (*zap)(void);
	/* After a GPU reset: TZ resumes the loaded ZAP (SET_REMOTE_STATE);
	 * GTA4L_GPU_NATIVE_ZAP_OK or _FAILED. */
	int (*zap_resume)(void);
	/* TZ qcom_scm_set_gpu_smmu_aperture(0) (MP CP_SMMU_APERTURE_ID 0x1b):
	 * lets the CP write adreno_smmu context bank 0, which the CP table
	 * switch (gta4l-gpu-ttbr-cp=1) needs. 1 when the call succeeded, 0 when
	 * it failed, -1 when TZ does not offer it; *x0 gets the call's status
	 * (0 on success). May be NULL. */
	int (*smmu_aperture)(uint32_t *x0);
};

/* Optional pre-copy-back verification hook for gta4l_gpu_flip_async (runs on
 * flipAsyncWorker after the previous copy-back retires and before this frame's
 * copy-back or done callback). src_pixels and dst_pixels are read-only
 * write-combined views of the flipped and copy-back surfaces (either may be
 * NULL). */
typedef void (*gta4l_gpu_flip_verify_fn)(void *ctx, const void *src_pixels,
    const void *dst_pixels);

/* 1 when NativeAdreno is published and its user-client self test passed,
 * 0 on any failure (logged), -1 when this kernel has no NativeAdreno. */
int gta4l_gpu_native_start(const struct gta4l_gpu_native_io *io);

#ifdef __cplusplus
}
#endif

#endif /* GTA4L_GPU_NATIVE_H */
