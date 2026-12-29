/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RESET_H__
#define __MPP_RESET_H__

#include "mpp.h"
#include "mpp_rkvdec2_hard_ccu.h"

int
rk_mpp_reset_domain_begin(struct rk_mpp_hw *hw,
			  enum rk_mpp_reset_domain_state operation,
			  const struct rk_mpp_cluster_reset_request *request);
void rk_mpp_reset_domain_finish(struct rk_mpp_hw *hw, int error);
int rk_mpp_reset_domain_assert(struct rk_mpp_hw *hw);
int rk_mpp_reset_domain_deassert(struct rk_mpp_hw *hw);
int rk_mpp_reset_domain_power_deassert(struct rk_mpp_hw *hw);
int rk_mpp_hw_init_reset_domain(struct rk_mpp_hw *hw);
void rk_mpp_reset_domains_destroy(struct rk_mpp_service *srv);
void
rk_mpp_recovery_result_init(struct rk_mpp_cluster_recovery_result *result);
void
rk_mpp_recovery_result_terminal(struct rk_mpp_cluster_recovery_result *result);
int
rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			   struct rk_mpp_cluster_recovery_result *result);
int
rk_mpp_hw_recover_iommu_fault(struct rk_mpp_hw *hw,
			      struct rk_mpp_cluster_recovery_result *result);

#if IS_ENABLED(CONFIG_KUNIT)
void
rk_mpp_reset_domain_init(struct rk_mpp_reset_domain *domain,
			 struct device_node *node);
struct rk_mpp_reset_domain *
rk_mpp_reset_domain_get_locked(struct rk_mpp_service *srv,
			       struct device_node *node, bool *added);
int
rk_mpp_reset_domain_register_member(struct rk_mpp_reset_domain *domain,
				    struct rk_mpp_hw *hw);
int rk_mpp_reset_domain_unregister_member(struct rk_mpp_hw *hw);
#endif

#endif /* __MPP_RESET_H__ */
