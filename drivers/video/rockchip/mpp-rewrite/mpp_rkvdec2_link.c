// SPDX-License-Identifier: GPL-2.0-only
/*
 * The layout of an RKVDEC2 link descriptor and its interrupt register.
 *
 * Locking: none; pure functions on memory.
 * Does not: own or schedule descriptors.
 */

#include "mpp.h"
#include "mpp_image.h"
#include "mpp_job.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"

/* The registers up to here are in a descriptor. */
#define RK_MPP_RKVDEC_LINK_REG_WORDS	286

struct rk_mpp_rkvdec2_link_part {
	u16 table_word;
	u16 reg_word;
	u16 word_count;
};

/* What the hardware loads before a frame, as in the vendor's rkvdec_link_v2_hw_info. */
static const struct rk_mpp_rkvdec2_link_part rk_mpp_rkvdec2_link_writes[] = {
	{ .table_word = 4, .reg_word = 8, .word_count = 28 },
	{ .table_word = 32, .reg_word = 64, .word_count = 52 },
	{ .table_word = 84, .reg_word = 128, .word_count = 16 },
	{ .table_word = 100, .reg_word = 160, .word_count = 48 },
	{ .table_word = 148, .reg_word = 224, .word_count = 16 },
	{ .table_word = 164, .reg_word = 256, .word_count = 16 },
};

/* What it stores after one, from RK_MPP_RKVDEC_LINK_STATUS_WORD on. */
static const struct rk_mpp_rkvdec2_link_part rk_mpp_rkvdec2_link_reads[] = {
	{ .table_word = 180, .reg_word = 224, .word_count = 10 },
	{ .table_word = 190, .reg_word = 258, .word_count = 28 },
};

bool rk_mpp_rkvdec2_link_irq_decode(u32 irq_val, u32 core_status,
				    u32 *irq_status)
{
	if (!(irq_val & RK_MPP_RKVDEC_LINK_IRQ_RAW))
		return false;

	*irq_status = core_status;

	return true;
}

u32 rk_mpp_rkvdec2_link_irq_ack(u32 irq_val)
{
	return irq_val & ~RK_MPP_RKVDEC_LINK_IRQ_CLEAR_MASK;
}

int rk_mpp_rkvdec2_fill_link_table(const struct rk_mpp_reg_image *image,
				   u32 *table, dma_addr_t table_iova,
				   dma_addr_t next_iova)
{
	const struct rk_mpp_rkvdec2_link_part *part;
	u32 i;

	if (image->reg_words < RK_MPP_RKVDEC_LINK_REG_WORDS)
		return -EINVAL;

	memset(table, 0, RK_MPP_RKVDEC_LINK_NODE_SIZE);
	for (i = 0; i < ARRAY_SIZE(rk_mpp_rkvdec2_link_writes); i++) {
		part = &rk_mpp_rkvdec2_link_writes[i];
		memcpy(&table[part->table_word], &image->regs[part->reg_word],
		       part->word_count * sizeof(u32));
	}
	table[RK_MPP_RKVDEC_LINK_NEXT_WORD] = lower_32_bits(next_iova);
	table[RK_MPP_RKVDEC_LINK_READBACK_WORD] =
		lower_32_bits(table_iova +
			      RK_MPP_RKVDEC_LINK_STATUS_WORD * sizeof(u32));

	return 0;
}

/* Copy what the hardware wrote into the descriptor @table to the results of @job. */
int rk_mpp_rkvdec2_read_link_table(struct rk_mpp_job *job, const u32 *table)
{
	const struct rk_mpp_reg_region *region = &job->reg_result.regions[0];
	const struct rk_mpp_rkvdec2_link_part *part;
	u32 i;

	if (region->reg_words < RK_MPP_RKVDEC_LINK_REG_WORDS)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(rk_mpp_rkvdec2_link_reads); i++) {
		part = &rk_mpp_rkvdec2_link_reads[i];
		memcpy(&region->regs[part->reg_word], &table[part->table_word],
		       part->word_count * sizeof(u32));
	}

	return 0;
}
