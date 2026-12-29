/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_REGIO_H__
#define __MPP_REGIO_H__

#include "mpp.h"

int rk_mpp_job_copy_readback(struct rk_mpp_job *job);
bool rk_mpp_hw_reg_range_valid(struct rk_mpp_hw *hw, u32 region,
			       u32 offset, u32 size);
int rk_mpp_job_validate_regs(struct rk_mpp_job *job, u32 start_offset);
int rk_mpp_job_write_regs(struct rk_mpp_job *job, u32 start_offset,
			  u32 *start_value);
int rk_mpp_job_read_regs(struct rk_mpp_job *job, u32 status_offset, u32 status);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_job_store_result_word(struct rk_mpp_job *job, u32 offset, u32 value);
#endif

#endif /* __MPP_REGIO_H__ */
