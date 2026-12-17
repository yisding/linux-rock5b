/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright 2024-2025 Tomeu Vizoso <tomeu@tomeuvizoso.net> */

#ifndef __ROCKET_CORE_H__
#define __ROCKET_CORE_H__

#include <drm/gpu_scheduler.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/mutex_types.h>
#include <linux/reset.h>

#include "rocket_registers.h"

struct rocket_vm;

/**
 * struct rocket_soc_data - per-SoC configuration data
 * @hw_version: enum drm_rocket_hw_version value reported to userspace.
 * @num_cores: Number of NPU cores in this SoC.
 * @dma_bits: Physical address width reachable by the NPU's AXI master.
 * @pc_data_amount_scale: Number of 64-bit register commands per PC_DATA_AMOUNT
 *                       unit: 2 on RK3588/RK3576, 1 on RK3568.
 */
struct rocket_soc_data {
	u32 hw_version;
	unsigned int num_cores;
	unsigned int dma_bits;
	unsigned int pc_data_amount_scale;
};

#define rocket_pc_readl(core, reg) \
	readl((core)->pc_iomem + (REG_PC_##reg))
#define rocket_pc_writel(core, reg, value) \
	writel(value, (core)->pc_iomem + (REG_PC_##reg))

#define rocket_cna_readl(core, reg) \
	readl((core)->cna_iomem + (REG_CNA_##reg) - REG_CNA_S_STATUS)
#define rocket_cna_writel(core, reg, value) \
	writel(value, (core)->cna_iomem + (REG_CNA_##reg) - REG_CNA_S_STATUS)

#define rocket_core_readl(core, reg) \
	readl((core)->core_iomem + (REG_CORE_##reg) - REG_CORE_S_STATUS)
#define rocket_core_writel(core, reg, value) \
	writel(value, (core)->core_iomem + (REG_CORE_##reg) - REG_CORE_S_STATUS)

struct rocket_core {
	struct device *dev;
	struct rocket_device *rdev;
	/*
	 * Hardware number of the core: its position among the core nodes in
	 * the devicetree.
	 */
	unsigned int index;
	const struct rocket_soc_data *soc_data;

	int irq;
	void __iomem *pc_iomem;
	void __iomem *cna_iomem;
	void __iomem *core_iomem;
	struct clk_bulk_data *clks;
	int num_clks;
	/* The compute clock ("npu" in clock-names), shared by all cores. */
	struct clk *npu_clk;
	struct reset_control *resets;

	struct iommu_group *iommu_group;
	/*
	 * VM whose IOMMU domain is currently attached to this core.  A
	 * reference on the VM is held for as long as its domain is attached,
	 * so the domain cannot be freed under us when a client closes its fd.
	 */
	struct rocket_vm *attached_vm;

	struct mutex job_lock;
	struct rocket_job *in_flight_job;

	/* Serializes accesses to @attached_vm. */
	struct mutex vm_lock;

	spinlock_t fence_lock;

	struct {
		struct workqueue_struct *wq;
		struct work_struct work;
		atomic_t pending;
	} reset;

	struct drm_gpu_scheduler sched;
	u64 fence_context;
	u64 emit_seqno;

	/*
	 * Utilisation seen by devfreq, guarded by rdev->devfreq.busy_lock. A
	 * core runs one task at a time, so a flag is exact here and, unlike a
	 * counter, cannot be left skewed by a job the reset path tore down.
	 */
	bool busy;
	ktime_t busy_time;
	ktime_t idle_time;
	ktime_t time_last_update;
};

int rocket_core_init(struct rocket_core *core);
void rocket_core_fini(struct rocket_core *core);
void rocket_core_reset(struct rocket_core *core);
void rocket_core_detach_vm(struct rocket_core *core);

#endif
