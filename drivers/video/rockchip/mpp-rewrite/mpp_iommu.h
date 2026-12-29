/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_IOMMU_H__
#define __MPP_IOMMU_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

enum rk_mpp_iommu_provider {
	RK_MPP_IOMMU_NONE,
	RK_MPP_IOMMU_ROCKCHIP,
	RK_MPP_IOMMU_VSI,
};

/**
 * struct rk_mpp_dma_group - the cores that share one IOMMU group
 * @link: in srv->dma_groups
 * @members: the cores, through iommu.group_link
 * @group: the IOMMU group; holds a reference
 * @dma_domain: the domain the DMA API uses
 * @isolate_domain: empty; attached for good if a core cannot be stopped
 * @id: names the group in an import; never reused, unlike this address
 * @member_count: how many cores are in @members
 * @isolated: @isolate_domain is attached
 *
 * Protected by srv->dma_group_lock.
 */
struct rk_mpp_dma_group {
	struct list_head link;
	struct list_head members;
	struct iommu_group *group;
	struct iommu_domain *dma_domain;
	struct iommu_domain *isolate_domain;
	u64 id;
	u32 member_count;
	bool isolated;
};

/**
 * struct rk_mpp_hw_iommu - how one core reaches memory
 * @node: the IOMMU's device tree node
 * @domain: the domain of the DMA API, or NULL without an IOMMU
 * @provider: which IOMMU driver reports the faults
 * @group: the DMA group the core is in, or NULL
 * @group_link: in @group->members
 * @fault_link: in srv->fault_hws, for the fault callback; srv->fault_lock
 * @handler_registered: the fault callback is registered for this core
 */
struct rk_mpp_hw_iommu {
	struct device_node *node;
	struct iommu_domain *domain;
	enum rk_mpp_iommu_provider provider;
	struct rk_mpp_dma_group *group;
	struct list_head group_link;
	struct list_head fault_link;
	bool handler_registered;
};

int rk_mpp_dma_group_register(struct rk_mpp_hw *hw);
void rk_mpp_dma_group_unregister(struct rk_mpp_hw *hw);
void rk_mpp_dma_groups_destroy(struct rk_mpp_service *srv);
int rk_mpp_hw_terminal_isolate(struct rk_mpp_hw *hw);
int
__rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw, struct rk_mpp_service *srv,
			  bool core_reset);
int rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw,
			    struct rk_mpp_job *job, bool core_reset);
void rk_mpp_iommu_flush(struct rk_mpp_hw *hw);
int rk_mpp_iommu_register_fault_handler(struct rk_mpp_hw *hw);
int
rk_mpp_iommu_unregister_fault_handler(struct rk_mpp_hw *hw,
				      bool dma_quiesced);
int rk_mpp_iommu_sync_registered_handler(struct rk_mpp_hw *hw);

#if IS_ENABLED(CONFIG_KUNIT)
struct rk_mpp_hw *
rk_mpp_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev);
#endif

#endif /* __MPP_IOMMU_H__ */
