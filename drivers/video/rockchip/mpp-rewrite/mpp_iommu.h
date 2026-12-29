/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_IOMMU_H__
#define __MPP_IOMMU_H__

#include "mpp.h"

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
