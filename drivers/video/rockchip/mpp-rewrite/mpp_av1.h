/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_AV1_H__
#define __MPP_AV1_H__

#include "mpp.h"

/* What the AFBC compressor gets to know about a frame, if @enabled. */
struct rk_mpp_av1_afbc_config {
	u32 format;
	u32 header_base;
	u32 payload_base;
	u32 input_size;
	u32 input_base;
	u32 input_stride;
	bool enabled;
};

/**
 * struct rk_mpp_av1_job - what an AV1 job needs besides its registers
 * @afbc: how its picture goes through the compressor
 */
struct rk_mpp_av1_job {
	struct rk_mpp_av1_afbc_config afbc;
};

extern const struct rk_mpp_hw_match rk_mpp_av1_core;
extern const struct rk_mpp_codec rk_mpp_av1_codec;
extern const struct rk_mpp_trans_table rk_mpp_av1_afbc_geometry;

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_av1_start_afbc(struct rk_mpp_hw *hw, u32 start_value);
#endif

#endif /* __MPP_AV1_H__ */
