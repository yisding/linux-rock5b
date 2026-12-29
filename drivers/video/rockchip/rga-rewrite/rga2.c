// SPDX-License-Identifier: GPL-2.0-only
/*
 * The registers of RGA2, and its engine table.
 *
 * RGA2 fetches its command words from memory; only starting, stopping, line
 * interrupts and the full colour conversion matrix go through registers.  It
 * has no IOMMU but an MMU of its own (rga2_mmu.c).
 *
 * rga_run.c calls the hooks and holds the locks that struct rk_rga_engine
 * names.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga2_regs.h"

VISIBLE_IF_KUNIT u32 rk_rga2_pre_intr_read_line(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable || !intr->read_intr_en)
		return 0;

	return FIELD_PREP(RK_RGA2_LINE_RD_THRESHOLD, intr->read_threshold);
}

VISIBLE_IF_KUNIT u32 rk_rga2_pre_intr_write_line(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable || !intr->write_intr_en)
		return 0;

	return FIELD_PREP(RK_RGA2_LINE_WR_START, intr->write_start) |
	       FIELD_PREP(RK_RGA2_LINE_WR_STEP, intr->write_step);
}

VISIBLE_IF_KUNIT u32 rk_rga2_pre_intr_int_enable(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable)
		return 0;

	return FIELD_PREP(RK_RGA2_INT_LINE_RD_EN, intr->read_intr_en) |
	       FIELD_PREP(RK_RGA2_INT_LINE_WR_EN, intr->write_intr_en);
}

VISIBLE_IF_KUNIT u32 rk_rga2_pre_intr_sys_ctrl(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable || !intr->read_hold_en)
		return 0;

	return RK_RGA2_SYS_CTRL_HOLD_MODE_EN;
}

static u32 rk_rga2_csc_coeff(__s16 coeff)
{
	return (u32)(__u16)coeff;
}

static void rk_rga2_write_full_csc(struct rk_rga_hw *hw,
				   const struct rga_full_csc *csc,
				   bool clip_enabled,
				   const struct rga_csc_clip *full_clip)
{
	struct rga_csc_clip clip = {
		.y = { .max = 0xff, .min = 0 },
		.uv = { .max = 0xff, .min = 0 },
	};

	if (clip_enabled)
		clip = *full_clip;

	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_y.r_v) |
		     ((u32)clip.y.max << 16) | ((u32)clip.y.min << 24),
		     RK_RGA2_DST_CSC_00_OFFSET);
	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_y.g_y) |
		     ((u32)clip.uv.max << 16) | ((u32)clip.uv.min << 24),
		     RK_RGA2_DST_CSC_01_OFFSET);
	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_y.b_u),
		     RK_RGA2_DST_CSC_02_OFFSET);
	rk_rga_write(hw, (__u32)csc->coe_y.off, RK_RGA2_DST_CSC_OFF0_OFFSET);

	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_u.r_v),
		     RK_RGA2_DST_CSC_10_OFFSET);
	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_u.g_y),
		     RK_RGA2_DST_CSC_11_OFFSET);
	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_u.b_u),
		     RK_RGA2_DST_CSC_12_OFFSET);
	rk_rga_write(hw, (__u32)csc->coe_u.off, RK_RGA2_DST_CSC_OFF1_OFFSET);

	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_v.r_v),
		     RK_RGA2_DST_CSC_20_OFFSET);
	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_v.g_y),
		     RK_RGA2_DST_CSC_21_OFFSET);
	rk_rga_write(hw, rk_rga2_csc_coeff(csc->coe_v.b_u),
		     RK_RGA2_DST_CSC_22_OFFSET);
	rk_rga_write(hw, (__u32)csc->coe_v.off, RK_RGA2_DST_CSC_OFF2_OFFSET);
}

static int rk_rga2_irq_error(u32 intr)
{
	if (!(intr & RK_RGA2_INT_ERROR_MASK))
		return 0;
	/* A refused command keeps its own errno, whatever else is latched. */
	if (intr & RK_RGA2_INT_CONFIG_ERR)
		return -EACCES;

	return intr & RK_RGA2_INT_ERROR_INT_FLAG ? -EFAULT : -EACCES;
}

static void rk_rga2_read_irq(struct rk_rga_hw *hw, struct rk_rga_irq *irq)
{
	irq->intr = rk_rga_read(hw, RK_RGA2_INT);
	irq->done = irq->intr & RK_RGA2_INT_DONE_MASK;
	irq->progress = irq->intr & RK_RGA2_INT_LINE_MASK;
	irq->error = rk_rga2_irq_error(irq->intr);
}

static void rk_rga2_read_status(struct rk_rga_hw *hw, struct rk_rga_irq *irq)
{
	irq->hw_status = rk_rga_read(hw, RK_RGA2_STATUS2);
	irq->parse_status = rk_rga_read(hw, RK_RGA2_INTR_STATUS2);
}

static void rk_rga2_clear_irq(struct rk_rga_hw *hw)
{
	rk_rga_write(hw, rk_rga_read(hw, RK_RGA2_INT) | RK_RGA2_INT_CLEAR_MASK,
		     RK_RGA2_INT);
}

/*
 * Acknowledge value for a line-count interrupt that arrived without a
 * completion.  The engine keeps running, so a DONE or ERROR flag can latch
 * after the handler sampled RK_RGA2_INT.  Carry over the enables, drop every
 * status flag and every other clear strobe that was read back, and strobe
 * only the two line clears: a flag the handler has not evaluated then stays
 * latched and the level interrupt delivers it on the next pass.
 */
VISIBLE_IF_KUNIT u32 rk_rga2_line_irq_ack(u32 intr)
{
	intr &= ~(RK_RGA2_INT_DONE_MASK | RK_RGA2_INT_ERROR_MASK |
		  RK_RGA2_INT_LINE_MASK | RK_RGA2_INT_CLEAR_MASK);

	return intr | RK_RGA2_INT_LINE_RD_CLEAR | RK_RGA2_INT_LINE_WR_CLEAR;
}

static void rk_rga2_ack_progress(struct rk_rga_hw *hw)
{
	rk_rga_write(hw, rk_rga2_line_irq_ack(rk_rga_read(hw, RK_RGA2_INT)),
		     RK_RGA2_INT);
}

static int rk_rga2_soft_reset(struct rk_rga_hw *hw)
{
	u32 i;

	rk_rga_write(hw, RK_RGA2_SYS_CTRL_ACLK_SRESET |
		     RK_RGA2_SYS_CTRL_CCLK_SRESET |
		     RK_RGA2_SYS_CTRL_RST_PROTECT, RK_RGA2_SYS_CTRL);

	for (i = 0; i < RK_RGA_RESET_TIMEOUT_US; i++) {
		if (!(rk_rga_read(hw, RK_RGA2_SYS_CTRL) &
		      RK_RGA2_SYS_CTRL_CMD_OP_ST))
			return 0;

		udelay(1);
	}

	return -ETIMEDOUT;
}

/* The run's deadline is armed and the engine is freshly reset. */
static void rk_rga2_start(struct rk_rga_hw *hw, const struct rk_rga_run *run)
{
	const struct rga_req *req = &run->plan->req;
	const struct rga_pre_intr_info *intr = &req->pre_intr_info;
	/*
	 * Not AUTO_RST, the reset the engine does by itself after a job: at low
	 * voltage it makes later jobs time out.  Every start does a reset of
	 * its own instead (pre_start).
	 */
	u32 sys_ctrl = RK_RGA2_SYS_CTRL_AUTO_CKG | RK_RGA2_SYS_CTRL_CMD_MODE;

	if (req->full_csc.flag & RK_RGA_FULL_CSC_ENABLE)
		rk_rga2_write_full_csc(hw, &req->full_csc,
				       req->feature.full_csc_clip_en,
				       &req->full_csc_clip);
	if (intr->enable) {
		if (intr->read_intr_en)
			rk_rga_write(hw, rk_rga2_pre_intr_read_line(intr),
				     RK_RGA2_READ_LINE_CNT);
		if (intr->write_intr_en)
			rk_rga_write(hw, rk_rga2_pre_intr_write_line(intr),
				     RK_RGA2_WRITE_LINE_CNT);
		sys_ctrl |= rk_rga2_pre_intr_sys_ctrl(intr);
	}
	rk_rga_write(hw, rk_rga_read(hw, RK_RGA2_INT) |
		     RK_RGA2_INT_ENABLE_MASK |
		     rk_rga2_pre_intr_int_enable(intr), RK_RGA2_INT);
	rk_rga_write(hw, lower_32_bits(run->cmd_dma), RK_RGA2_CMD_BASE);
	rk_rga_write(hw, sys_ctrl, RK_RGA2_SYS_CTRL);
	rk_rga_write(hw, rk_rga_read(hw, RK_RGA2_CMD_CTRL) |
		     RK_RGA2_CMD_CTRL_CMD_LINE_ST, RK_RGA2_CMD_CTRL);
}

/* Say what the command parser did not like. */
static void rk_rga2_report_error(struct rk_rga_hw *hw,
				 const struct rk_rga_irq *irq)
{
	u32 status = irq->parse_status;

	if (!(irq->intr & RK_RGA2_INT_CONFIG_ERR))
		return;

	atomic_inc(&hw->rga->stats.rga2_config_error_count);
	atomic_set(&hw->rga->stats.rga2_last_config_intr, irq->intr);
	atomic_set(&hw->rga->stats.rga2_last_parse_status, status);
	dev_err_ratelimited(hw->dev,
			    "RGA2 config error: intr=%#x parse_status=%#x\n",
			    irq->intr, status);
	if (status & RK_RGA2_PARSE_SRC_DST_RECT_NOT_EQUAL)
		dev_err_ratelimited(hw->dev,
				    "RGA2 parser: source and destination rectangles differ\n");
	if (status & RK_RGA2_PARSE_SRC1_HORI_BND_ERR)
		dev_err_ratelimited(hw->dev,
				    "RGA2 parser: source-1 horizontal overlay bounds violation\n");
	if (status & RK_RGA2_PARSE_SRC1_VERT_BND_ERR)
		dev_err_ratelimited(hw->dev,
				    "RGA2 parser: source-1 vertical overlay bounds violation\n");
	if (status & RK_RGA2_PARSE_SRC1_ODD_VIOLATION)
		dev_err_ratelimited(hw->dev,
				    "RGA2 parser: source-1 odd-alignment violation\n");
	if (status & ~RK_RGA2_PARSE_KNOWN_MASK)
		dev_err_ratelimited(hw->dev,
				    "RGA2 parser: unknown status bits %#x\n",
				    (u32)(status & ~RK_RGA2_PARSE_KNOWN_MASK));
}

static u32 rk_rga2_read_version(struct rk_rga_hw *hw,
				struct rga_version_t *version)
{
	u32 raw = rk_rga_read(hw, RK_RGA2_VERSION_NUM);

	version->major = FIELD_GET(RK_RGA2_VERSION_MAJOR, raw);
	version->minor = FIELD_GET(RK_RGA2_VERSION_MINOR, raw);
	version->revision = FIELD_GET(RK_RGA2_VERSION_REVISION, raw);

	return raw;
}

static int rk_rga2_init(struct rk_rga_hw *hw)
{
	size_t sink_size = RK_RGA2_MMU_SINK_PAGES * PAGE_SIZE;
	struct device *dev = hw->dev;

	/*
	 * The internal MMU consumes page-granular entries.  Preserve a USERPTR
	 * segment's page offset when SWIOTLB bounces it, so adjacent source
	 * pages still end and begin on page-table boundaries.
	 */
	dma_set_min_align_mask(dev, PAGE_SIZE - 1);

	hw->rga2_mmu_sink = dmam_alloc_coherent(dev, sink_size,
						&hw->rga2_mmu_sink_dma,
						GFP_KERNEL);
	if (!hw->rga2_mmu_sink)
		return -ENOMEM;
	if (upper_32_bits(hw->rga2_mmu_sink_dma + sink_size - 1))
		return dev_err_probe(dev, -EOVERFLOW,
				     "RGA2 MMU sink above 4 GiB\n");
	memset(hw->rga2_mmu_sink, RK_RGA2_MMU_SINK_POISON, sink_size);

	return 0;
}

const struct rk_rga_engine rk_rga2_engine = {
	.name = "rga2",
	.core_slots = RK_RGA_CORE_RGA2_MASK,
	.version_major = 3,
	.version_minor = 2,
	.version_revision = 0x63318,
	.min_reg_size = RK_RGA2_MIN_REG_SIZE,
	.cmd_size = RK_RGA2_CMD_REG_COUNT * sizeof(u32),
	.dma_mask = DMA_BIT_MASK(32),
	.base_align = 1,
	.irq_flags = IRQF_ONESHOT,
	.scattered = true,
	.init = rk_rga2_init,
	.read_version = rk_rga2_read_version,
	.validate = rk_rga2_validate,
	.check_bases = rk_rga2_check_img_base_align,
	.emit = rk_rga2_emit,
	.map_image = rk_rga2_map_image,
	.unmap = rk_rga2_unmap,
	.pre_start = rk_rga2_soft_reset,
	.start = rk_rga2_start,
	.soft_reset = rk_rga2_soft_reset,
	.report_error = rk_rga2_report_error,
	.read_irq = rk_rga2_read_irq,
	.read_status = rk_rga2_read_status,
	.clear_irq = rk_rga2_clear_irq,
	.ack_progress = rk_rga2_ack_progress,
};
