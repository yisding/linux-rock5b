/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_AV1_H__
#define __MPP_AV1_H__

#include "mpp.h"

extern const struct rk_mpp_hw_match rk_mpp_av1_core;

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_av1_publish_and_start(struct rk_mpp_hw *hw, u64 generation,
				 bool afbc_enabled, u32 start_value);
#endif

#endif /* __MPP_AV1_H__ */
