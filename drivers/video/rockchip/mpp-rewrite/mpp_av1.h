/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_AV1_H__
#define __MPP_AV1_H__

#include "mpp.h"

/**
 * struct rk_mpp_av1_job - what an AV1 job needs besides its registers
 * @afbc_enabled: the picture goes through the AFBC compressor
 */
struct rk_mpp_av1_job {
	bool afbc_enabled;
};

extern const struct rk_mpp_hw_match rk_mpp_av1_core;
extern const struct rk_mpp_codec rk_mpp_av1_codec;
extern const struct rk_mpp_trans_table rk_mpp_av1_afbc_geometry;

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_av1_start_afbc(struct rk_mpp_hw *hw, u64 generation,
			  u32 start_value);
#endif

#endif /* __MPP_AV1_H__ */
