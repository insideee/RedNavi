// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Runtime loader for librn_m2v_runtime.dylib (opt-in via RN_M2V_RT=1).
#pragma once
#include "rn_m2v_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Returns 1 when RN_M2V_RT=1 is enabled in the process environment.
int rn_m2v_rt_enabled(void);

// Loads librn_m2v_runtime.dylib (and libvulkan.1.dylib / rn_icd.json) from the
// bundle's Contents/Resources/vk directory, populates the API table, and opens
// the shared metal2vulkan-runtime device. Returns 0 on success.
int rn_m2v_rt_init(const rn_m2v_rt_api **out_api, rn_m2v_rt_device **out_dev,
                   char *err, size_t errlen);

// Convenience accessors after rn_m2v_rt_init() has succeeded (returns NULL if not active).
const rn_m2v_rt_api *rn_m2v_rt_get_api(void);
rn_m2v_rt_device    *rn_m2v_rt_get_device(void);

#ifdef __cplusplus
}
#endif

