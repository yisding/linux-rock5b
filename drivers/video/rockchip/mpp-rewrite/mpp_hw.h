/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_HW_H__
#define __MPP_HW_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

/**
 * struct rk_mpp_hw_rcb - row buffers of a decoder that the driver provides
 * @iova: what the core sees
 * @size: bytes at @iova, 0 if the core has none
 * @min_width: smallest picture width that uses them
 * @descs: which address register gets how many bytes
 * @count: how many entries of @descs are valid
 *
 * Constant after probe.
 */
struct rk_mpp_hw_rcb {
	dma_addr_t iova;
	size_t size;
	u32 min_width;
	struct rk_mpp_rcb_desc descs[RK_MPP_MAX_RCB_ELEMS];
	u32 count;
};

extern const struct of_device_id rk_mpp_hw_of_match[];
extern struct platform_driver rk_mpp_hw_driver;

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_hw_state_init(struct rk_mpp_hw *hw, bool coordinator);
bool rk_mpp_hw_regs_large_enough(const struct rk_mpp_hw *hw);
bool rk_mpp_core_mask_valid(u32 core_mask);
int rk_mpp_hw_read_id(struct rk_mpp_hw *hw);
#endif

#endif /* __MPP_HW_H__ */
