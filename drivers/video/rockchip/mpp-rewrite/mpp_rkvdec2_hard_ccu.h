/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVDEC2_HARD_CCU_H__
#define __MPP_RKVDEC2_HARD_CCU_H__

#include "mpp.h"
#include "mpp_activation.h"
#include "mpp_rkvdec2_link.h"

#define RK_MPP_CLUSTER_MAX_DMA_GROUPS	(RK_MPP_RKVDEC_MAX_CCU_CORES + 1)
#define RK_MPP_RKVDEC_LINK_ADD_CFG_NUM	1

/**
 * struct rk_mpp_hard_ccu_hw - what hard CCU needs for a core or a coordinator
 * @lock: guards @jobs and @nodes_used.  A core's slot lock may be taken inside.
 * @jobs: coordinator: the chain of jobs, in the order the hardware runs them
 * @nodes: core: memory for descriptors
 * @nodes_iova: where the hardware sees @nodes
 * @nodes_used: which of them belong to a job.  One always stays free: it ends
 *		the chain.
 * @node_size: size of one descriptor
 * @node_count: how many there are
 */
struct rk_mpp_hard_ccu_hw {
	spinlock_t lock; /* jobs, nodes_used */
	struct list_head jobs;
	void *nodes;
	dma_addr_t nodes_iova;
	unsigned long *nodes_used;
	u32 node_size;
	u32 node_count;
};

/**
 * struct rk_mpp_hard_ccu_job - what hard CCU keeps for a job
 * @node: in the chain of the coordinator; under the chain's lock like @listed
 * @listed: @node is in the chain
 * @has_desc: the job has a descriptor
 * @desc_valid: the descriptor is complete
 * @started: the hardware may be working on it
 * @desc_index: number of the descriptor in the core's pool
 * @desc: the descriptor
 * @desc_iova: where the hardware sees it
 * @core_work: the cores that may run the job.  This and the rest go to the
 *	       coordinator's registers when the job is started.
 * @cfg_addr: address of the first descriptor
 * @link_mode: how to add it to the chain
 * @ctrl: control register
 * @work: work register
 * @cfg_done: value that starts it
 */
struct rk_mpp_hard_ccu_job {
	struct list_head node;
	bool listed;
	bool has_desc;
	bool desc_valid;
	bool started;
	u32 desc_index;
	void *desc;
	dma_addr_t desc_iova;
	u32 core_work;
	u32 cfg_addr;
	u32 link_mode;
	u32 ctrl;
	u32 work;
	u32 cfg_done;
};

struct rk_mpp_rkvdec2_stop_core {
	struct rk_mpp_hw *hw;
	int bus_ret;
	int reset_assert_ret;
	int reset_deassert_ret;
	bool irq_disabled;
	bool reset_attempted;
	bool reset_asserted;
	bool reset_pulse_active;
};

struct rk_mpp_cluster_reset_request {
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_rkvdec2_stop_core *cores;
	u32 count;
};

struct rk_mpp_cluster_reset_result {
	u64 epoch;
	int ccu_assert_ret;
	int ccu_deassert_ret;
	bool ccu_reset_asserted;
};

struct rk_mpp_cluster_dma_set {
	struct rk_mpp_dma_group *groups[RK_MPP_CLUSTER_MAX_DMA_GROUPS];
	struct rk_mpp_hw *owners[RK_MPP_CLUSTER_MAX_DMA_GROUPS];
	u32 count;
};

/* Stack-local owning reference carried from retry publication to closure. */
struct rk_mpp_activation_retry_token {
	struct rk_mpp_activation_ref ref;
};

bool
rk_mpp_rkvdec2_ccu_job_error(const struct rk_mpp_job *job,
			     const struct rk_mpp_rkvdec2_link_info *info);
bool
rk_mpp_rkvdec2_ccu_job_done(const struct rk_mpp_job *job,
			    const struct rk_mpp_rkvdec2_link_info *info);
u32
rk_mpp_cluster_prepare_resend_chain(struct rk_mpp_cluster *cluster,
				    struct rk_mpp_hw *ccu);
int rk_mpp_rkvdec2_stage_link_table(struct rk_mpp_job *job);
int rk_mpp_cluster_start_ccu_job(struct rk_mpp_job *job);
int
rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(struct rk_mpp_hw *ccu,
					   const struct rk_mpp_cluster_recovery_result *group);
u32 rk_mpp_rkvdec2_drain_ccu_done_jobs(struct rk_mpp_hw *ccu);
int
rk_mpp_cluster_reset_valid_locked(struct rk_mpp_reset_domain *domain,
				  const struct rk_mpp_cluster_reset_request *request);
int
rk_mpp_rkvdec2_force_stop_ccu(struct rk_mpp_hw *ccu,
			      struct rk_mpp_cluster_recovery_result *result);
int
rk_mpp_hw_abort_ccu_dependents(struct rk_mpp_hw *ccu,
			       const struct rk_mpp_cluster_recovery_result *group,
			       int result,
			       enum rk_mpp_end_reason reason);
void
rk_mpp_hw_abort_ccu_active_dependents(struct rk_mpp_hw *ccu,
				      struct rk_mpp_hw *skip, int result,
				      const struct rk_mpp_cluster_recovery_result *group);
int rk_mpp_rkvdec2_hard_ccu_init(struct rk_mpp_hw *hw);
int rk_mpp_rkvdec2_hard_ccu_init_chain(struct rk_mpp_hw *ccu);
bool rk_mpp_hw_has_ccu_chain(struct rk_mpp_hw *ccu);
int rk_mpp_hw_shutdown_hard_ccu(struct rk_mpp_hw *hw);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_hard_ccu_hw_init(struct rk_mpp_hard_ccu_hw *hard);
extern const struct rk_mpp_backend_ops rk_mpp_rkvdec2_hard_ccu_ops;
extern const struct rk_mpp_group_ops rk_mpp_rkvdec2_hard_ccu_group_ops;
void rk_mpp_rkvdec2_hard_ccu_release(struct rk_mpp_job *job);
struct rk_mpp_activation *
rk_mpp_activation_alloc_successor(struct rk_mpp_job *job);
void
rk_mpp_activation_free_unpublished(struct rk_mpp_activation *activation);
void rk_mpp_rkvdec2_prepare_core_for_ccu(struct rk_mpp_hw *hw);
u32
rk_mpp_cluster_relink_unfinished_locked(struct rk_mpp_cluster *cluster,
					struct rk_mpp_hw *ccu);
int
rk_mpp_cluster_collect_unfinished_jobs(struct rk_mpp_cluster *cluster,
				       struct rk_mpp_hw *ccu,
				       struct rk_mpp_job ***jobs_out,
				       u32 *count_out);
int rk_mpp_cluster_add_ccu_job(struct rk_mpp_cluster *cluster,
			       struct rk_mpp_job *job);
bool
rk_mpp_cluster_remove_ccu_job(struct rk_mpp_cluster *cluster,
			      struct rk_mpp_job *job,
			      struct rk_mpp_hw *ccu);
void
rk_mpp_cluster_transfer_power_lease(struct rk_mpp_cluster *cluster,
				    struct rk_mpp_job *from,
				    struct rk_mpp_hw *ccu);
struct rk_mpp_job *
rk_mpp_cluster_first_done_job(struct rk_mpp_cluster *cluster,
			      struct rk_mpp_hw *ccu);
u32 rk_mpp_rkvdec2_ccu_link_mode(struct rk_mpp_job *job, bool add_mode);
int rk_mpp_rkvdec2_fill_ccu_descriptor(struct rk_mpp_job *job,
				       u32 core_work);
void
rk_mpp_rkvdec2_write_ccu_doorbell(struct rk_mpp_job *job,
				  void __iomem *regs);
int rk_mpp_rkvdec2_prepare_ccu_descriptor(struct rk_mpp_job *job);
bool rk_mpp_hw_active_retry_ready(struct rk_mpp_hw *hw,
				  struct rk_mpp_job *job,
				  struct rk_mpp_activation *old);
bool
rk_mpp_hw_commit_active_retry(struct rk_mpp_hw *hw,
			      struct rk_mpp_job *job,
			      struct rk_mpp_activation *old,
			      struct rk_mpp_activation *successor,
			      const struct rk_mpp_cluster_recovery_result *group,
			      struct rk_mpp_activation_retry_token *token);
bool
rk_mpp_activation_finish_retry_locked(struct rk_mpp_hw *hw,
				      struct rk_mpp_activation_retry_token *token,
				      int status,
				      const struct rk_mpp_cluster_recovery_result *core);
bool
rk_mpp_activation_finish_retry(struct rk_mpp_hw *hw,
			       struct rk_mpp_activation_retry_token *token,
			       int status,
			       const struct rk_mpp_cluster_recovery_result *core);
int
rk_mpp_cluster_collect_dma(const struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_dma_set *set);
int
rk_mpp_cluster_refresh_dma(const struct rk_mpp_cluster_reset_request *request,
			   const struct rk_mpp_cluster_dma_set *set,
			   struct rk_mpp_cluster_recovery_result *result,
			   struct rk_mpp_hw **failed_hw);
u32
rk_mpp_cluster_isolated_dma_count(const struct rk_mpp_cluster_dma_set *set);
u32 rk_mpp_rkvdec2_stop_command(u32 core_work);
int
rk_mpp_cluster_reset_group(struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_reset_result *result);
#endif

#endif /* __MPP_RKVDEC2_HARD_CCU_H__ */
