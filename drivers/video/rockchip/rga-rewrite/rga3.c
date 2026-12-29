// SPDX-License-Identifier: GPL-2.0-only
/*
 * The registers of RGA3, and its engine table.
 *
 * RGA3 fetches its command words from memory.  It sits behind an IOMMU and
 * shares the interrupt line with it.
 *
 * rga_run.c calls the hooks and holds the locks that struct rk_rga_engine
 * names.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga3_regs.h"

static void rk_rga3_read_irq(struct rk_rga_hw *hw, struct rk_rga_irq *irq)
{
	irq->intr = rk_rga_read(hw, RK_RGA3_INT_RAW);
	irq->done = irq->intr & RK_RGA3_INT_DONE_MASK;
	if (irq->intr & RK_RGA3_INT_ERROR_MASK)
		irq->error = irq->intr & RK_RGA3_INT_RGA_MMU_INTR ? -EACCES :
								    -EFAULT;
}

static void rk_rga3_read_status(struct rk_rga_hw *hw, struct rk_rga_irq *irq)
{
	irq->hw_status = rk_rga_read(hw, RK_RGA3_STATUS0);
}

static void rk_rga3_clear_irq(struct rk_rga_hw *hw)
{
	rk_rga_write(hw, RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK,
		     RK_RGA3_INT_CLR);
}

static int rk_rga3_soft_reset(struct rk_rga_hw *hw)
{
	u32 i;

	rk_rga_write(hw, RK_RGA3_SYS_CTRL_CCLK_SRESET |
		     RK_RGA3_SYS_CTRL_ACLK_SRESET, RK_RGA3_SYS_CTRL);

	for (i = 0; i < RK_RGA_RESET_TIMEOUT_US; i++) {
		if (rk_rga_read(hw, RK_RGA3_RO_SRST) &
		    RK_RGA3_RO_SRST_RST_DONE)
			break;

		udelay(1);
	}

	rk_rga_write(hw, 0, RK_RGA3_SYS_CTRL);

	return i == RK_RGA_RESET_TIMEOUT_US ? -ETIMEDOUT : 0;
}

static void rk_rga3_start(struct rk_rga_hw *hw, const struct rk_rga_run *run)
{
	rk_rga_write(hw, RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK,
		     RK_RGA3_INT_EN);
	rk_rga_write(hw, lower_32_bits(run->cmd_dma), RK_RGA3_CMD_ADDR);
	/* Without its logic clock forced on, the engine fails at low voltage. */
	rk_rga_write(hw, RK_RGA3_SYS_CTRL_CMD_MODE |
		     RK_RGA3_SYS_CTRL_RGA_LGC_CLK_ON, RK_RGA3_SYS_CTRL);
	rk_rga_write(hw, RK_RGA3_CMD_CTRL_LINE_START, RK_RGA3_CMD_CTRL);
}

static u32 rk_rga3_read_version(struct rk_rga_hw *hw,
				struct rga_version_t *version)
{
	u32 raw = rk_rga_read(hw, RK_RGA3_VERSION_NUM);

	version->major = FIELD_GET(RK_RGA3_VERSION_MAJOR, raw);
	version->minor = FIELD_GET(RK_RGA3_VERSION_MINOR, raw);
	version->revision = FIELD_GET(RK_RGA3_VERSION_REVISION, raw);

	return raw;
}

static int rk_rga3_init(struct rk_rga_hw *hw)
{
	struct device *dev = hw->dev;

	if (!dev->bus_dma_limit || dev->bus_dma_limit > RK_RGA_IOMMU_DMA_LIMIT)
		dev->bus_dma_limit = RK_RGA_IOMMU_DMA_LIMIT;

	return 0;
}

const struct rk_rga_engine rk_rga3_engine = {
	.name = "rga3",
	.core_slots = RK_RGA_CORE_RGA3_MASK,
	.version_major = 3,
	.version_minor = 0,
	.version_revision = 0x76831,
	.min_reg_size = RK_RGA3_MIN_REG_SIZE,
	.cmd_size = RK_RGA3_CMD_REG_COUNT * sizeof(u32),
	.dma_mask = DMA_BIT_MASK(40),
	.base_align = RK_RGA3_BASE_ALIGN,
	/*
	 * The core shares its level IRQ with its IOMMU.  The hard handler
	 * clears the RGA status before it wakes the thread, so masking the
	 * shared line until the thread is done is not needed, and it would
	 * conflict with how rockchip-iommu requests the line.
	 */
	.irq_flags = IRQF_SHARED,
	.init = rk_rga3_init,
	.read_version = rk_rga3_read_version,
	.validate = rk_rga3_validate,
	.finish_plan = rk_rga3_finish_plan,
	.emit = rk_rga3_emit,
	.start = rk_rga3_start,
	.soft_reset = rk_rga3_soft_reset,
	.read_irq = rk_rga3_read_irq,
	.read_status = rk_rga3_read_status,
	.clear_irq = rk_rga3_clear_irq,
};
