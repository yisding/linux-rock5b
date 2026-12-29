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
 * @vaddr: kernel address, or NULL if the core has none
 * @iova: what the core sees
 * @size: bytes at @iova
 * @min_width: smallest picture width that uses them
 * @descs: which address register gets how many bytes
 * @count: how many entries of @descs are valid
 *
 * Constant after probe.
 */
struct rk_mpp_hw_rcb {
	void *vaddr;
	dma_addr_t iova;
	size_t size;
	u32 min_width;
	struct rk_mpp_rcb_desc descs[RK_MPP_MAX_RCB_ELEMS];
	u32 count;
};

/* What suspend took away, so that resume gives back exactly that. */
struct rk_mpp_hw_sleep {
	bool was_online;
	bool irq_disabled;
};

struct rk_mpp_end;

extern const struct of_device_id rk_mpp_hw_of_match[];
extern struct platform_driver rk_mpp_hw_driver;

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_hw_state_init(struct rk_mpp_hw *hw, bool coordinator);
int rk_mpp_hw_end_members(struct rk_mpp_hw *ccu, const struct rk_mpp_end *end);
int rk_mpp_validate_clock_count(bool required, int count);
int rk_mpp_validate_mmio_size(resource_size_t minimum, int count,
			      resource_size_t size);
int
rk_mpp_validate_mmio_layout(const struct rk_mpp_reg_layout *layout, int count,
			    const resource_size_t sizes[RK_MPP_MAX_HW_REGS]);
int rk_mpp_validate_hw_id(u32 expected, u32 actual);
int rk_mpp_validate_core_topology(bool ccu_required, bool ccu_present,
				  bool core_mask_required, u32 core_mask);
#endif

#endif /* __MPP_HW_H__ */
