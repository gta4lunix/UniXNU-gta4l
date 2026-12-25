/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * xnu-11417 (iPadOS 18.7.12, 22H390) compatibility for UniXNU/Adreno740,
 * which is written against xnu-12377 (iOS/macOS 27). Force-included into
 * the Adreno740 C++ sources by scripts/build-gta4l-native-adreno.py.
 *
 * xnu-12377 gives every task a GPU role (task_get_gpu_role, PRIO_DARWIN_GPU_*
 * background and utility). xnu-11417 only has RunningBoard's allow/deny bit
 * (task_is_gpu_denied). A denied task reports PRIO_DARWIN_GPU_DENY, which
 * NativeAdreno already treats as background; every other task reports
 * PRIO_DARWIN_GPU_ALLOW and keeps its foreground priority. The two role
 * values below are xnu-12377's and are never returned here.
 */
#ifndef GTA4L_NATIVE_ADRENO_XNU11417_H
#define GTA4L_NATIVE_ADRENO_XNU11417_H

#include <kern/task.h>
#include <sys/resource_private.h>

#ifndef PRIO_DARWIN_GPU_BACKGROUND
#define PRIO_DARWIN_GPU_BACKGROUND 3
#define PRIO_DARWIN_GPU_UTILITY 4

static inline int32_t
task_get_gpu_role(task_t task)
{
	return task_is_gpu_denied(task) ? PRIO_DARWIN_GPU_DENY :
	    PRIO_DARWIN_GPU_ALLOW;
}
#endif

#endif /* GTA4L_NATIVE_ADRENO_XNU11417_H */
