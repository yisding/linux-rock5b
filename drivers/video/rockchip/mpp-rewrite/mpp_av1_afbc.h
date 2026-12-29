/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_AV1_AFBC_H__
#define __MPP_AV1_AFBC_H__

#include "mpp.h"

/**
 * struct rk_mpp_av1_hw - when the AFBC block of an AV1 core reported a frame
 * @armed_generation: the frame that is watched, or 0
 * @status_generation: the last frame whose status was seen
 * @start_ns: when the watched frame started
 * @vcd_irq_ns: when the decoder itself reported its end, or 0
 *
 * This only feeds counters; irq.aux_lock guards it.
 */
struct rk_mpp_av1_hw {
	u64 armed_generation;
	u64 status_generation;
	u64 start_ns;
	u64 vcd_irq_ns;
};

struct rk_mpp_av1_afbc_config {
	u32 format;
	u32 header_base;
	u32 payload_base;
	u32 input_size;
	u32 input_base;
	u32 input_stride;
	bool enabled;
};

int rk_mpp_av1_required_word(
	const struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	u32 index, u32 *value);
int
rk_mpp_av1_build_afbc_config(struct rk_mpp_job *job,
			     const struct rk_mpp_reg_image *image,
			     struct rk_mpp_av1_afbc_config *config);
bool
rk_mpp_av1_afbc_ack_locked(struct rk_mpp_hw *hw);
bool rk_mpp_av1_afbc_ack(struct rk_mpp_hw *hw);
void rk_mpp_av1_quiesce_aux_irqs(struct rk_mpp_hw *hw);
irqreturn_t rk_mpp_av1_afbc_irq(struct rk_mpp_hw *hw);
void
rk_mpp_av1_program_afbc(struct rk_mpp_hw *hw,
			const struct rk_mpp_av1_afbc_config *config);
void rk_mpp_av1_disarm_afbc(struct rk_mpp_hw *hw);
void rk_mpp_av1_observe_afbc_at_vcd(struct rk_mpp_hw *hw,
				    u64 generation);

#if IS_ENABLED(CONFIG_KUNIT)
int
rk_mpp_av1_afbc_required_span(u32 width, u32 height, u32 bits_per_pixel,
			      u64 header_size, u64 *required_span);
#endif

#endif /* __MPP_AV1_AFBC_H__ */
