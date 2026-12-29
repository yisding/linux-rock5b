// SPDX-License-Identifier: GPL-2.0-only
#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga3_regs.h"

void rk_rga3_read_irq_status(struct rk_rga_hw *hw,
			     struct rk_rga_task_exec *exec)
{
	exec->intr_status = rk_rga_read(hw, RK_RGA3_INT_RAW);
	exec->hw_status = rk_rga_read(hw, RK_RGA3_STATUS0);
	exec->parse_status = 0;
}

void rk_rga3_clear_irq(struct rk_rga_hw *hw)
{
	rk_rga_write(hw, RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK,
		     RK_RGA3_INT_CLR);
}

int rk_rga3_soft_reset(struct rk_rga_hw *hw)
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

VISIBLE_IF_KUNIT u32 rk_rga3_start_sys_ctrl(const struct rk_rga_hw_match *match)
{
	u32 sys_ctrl = RK_RGA3_SYS_CTRL_CMD_MODE;

	if (match->quirks & RK_RGA_QUIRK_RGA3_LOGIC_CLK_ON)
		sys_ctrl |= RK_RGA3_SYS_CTRL_RGA_LGC_CLK_ON;

	return sys_ctrl;
}

int rk_rga3_execution_publish_and_start(struct rk_rga_hw *hw,
					struct rk_rga_task_exec *exec)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (exec->hw != hw || !rk_rga_task_exec_plan(exec))
		return -EUCLEAN;
	exec->hw_start_ns = ktime_get_ns();
	ret = rk_rga_hw_schedule_timeout(hw, exec);
	if (ret) {
		exec->hw_start_ns = 0;
		return ret;
	}
	dma_wmb();

	rk_rga_task_exec_forget_irq(hw, exec);
	rk_rga_write(hw, RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK,
		     RK_RGA3_INT_EN);
	rk_rga_write(hw, lower_32_bits(exec->cmd_dma), RK_RGA3_CMD_ADDR);
	rk_rga_write(hw, rk_rga3_start_sys_ctrl(hw->match), RK_RGA3_SYS_CTRL);
	rk_rga_write(hw, RK_RGA3_CMD_CTRL_LINE_START, RK_RGA3_CMD_CTRL);
	atomic_inc(&hw->rga->started_job_count);
	rk_rga_count_core(hw->rga->started_core_count, hw);

	return 0;
}

int rk_rga3_irq_result(const struct rk_rga_task_exec *exec)
{
	if (exec->intr_status & RK_RGA3_INT_RGA_MMU_INTR)
		return -EACCES;
	if (exec->intr_status & (RK_RGA3_INT_RGA_MI_RD_BUS_ERR |
				RK_RGA3_INT_RGA_MI_WR_BUS_ERR |
				RK_RGA3_INT_WIN0_FBCD_DEC_ERR |
				RK_RGA3_INT_WIN1_FBCD_DEC_ERR))
		return -EFAULT;

	return -EFAULT;
}
