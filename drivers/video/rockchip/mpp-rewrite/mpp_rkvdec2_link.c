// SPDX-License-Identifier: GPL-2.0-only
/*
 * The layout of an RKVDEC2 link descriptor and its interrupt register.
 *
 * Locking: none; pure functions on memory.
 * Does not: own or schedule descriptors.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_image.h"
#include "mpp_job.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"

#define RK_MPP_RKVDEC_LINK_NODE_ALIGN	256

/* RK3588 VDPU381 link hardware, matching vendor rkvdec_link_v2_hw_info. */
const struct rk_mpp_rkvdec2_link_info rk_mpp_rkvdec2_vdpu381_link_info = {
	.table_words = 218,
	.next_word = 0,
	.readback_word = 1,
	.irq_status_word = 180,
	.write_part_count = 6,
	.read_part_count = 2,
	.write_parts = {
		{ .table_word = 4, .reg_word = 8, .word_count = 28 },
		{ .table_word = 32, .reg_word = 64, .word_count = 52 },
		{ .table_word = 84, .reg_word = 128, .word_count = 16 },
		{ .table_word = 100, .reg_word = 160, .word_count = 48 },
		{ .table_word = 148, .reg_word = 224, .word_count = 16 },
		{ .table_word = 164, .reg_word = 256, .word_count = 16 },
	},
	.read_parts = {
		{ .table_word = 180, .reg_word = 224, .word_count = 10 },
		{ .table_word = 190, .reg_word = 258, .word_count = 28 },
	},
	.irq_base = 0x00,
	.err_mask = 0xf0,
};

size_t
rk_mpp_rkvdec2_link_node_size(const struct rk_mpp_rkvdec2_link_info *info)
{
	return ALIGN(info->table_words * sizeof(u32),
		     RK_MPP_RKVDEC_LINK_NODE_ALIGN);
}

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

static int
rk_mpp_rkvdec2_link_part_check(const struct rk_mpp_rkvdec2_link_part *part,
			       u32 table_words)
{
	if (part->table_word > table_words ||
	    part->word_count > table_words - part->table_word)
		return -EOVERFLOW;

	return 0;
}

static int
rk_mpp_rkvdec2_link_reg_part_check(const struct rk_mpp_rkvdec2_link_part *part,
				   u32 table_words, u32 reg_words)
{
	int ret;

	ret = rk_mpp_rkvdec2_link_part_check(part, table_words);
	if (ret)
		return ret;
	if (part->reg_word > reg_words ||
	    part->word_count > reg_words - part->reg_word)
		return -EINVAL;

	return 0;
}

int
rk_mpp_rkvdec2_fill_link_table(const struct rk_mpp_reg_image *image,
			       const struct rk_mpp_rkvdec2_link_info *info,
			       u32 *table, dma_addr_t table_iova,
			       dma_addr_t next_iova)
{
	u32 i;
	int ret;

	if (!table)
		return -EINVAL;

	memset(table, 0, rk_mpp_rkvdec2_link_node_size(info));

	for (i = 0; i < info->write_part_count; i++) {
		const struct rk_mpp_rkvdec2_link_part *part =
			&info->write_parts[i];

		ret = rk_mpp_rkvdec2_link_reg_part_check(part,
							 info->table_words,
							 image->reg_words);
		if (ret)
			return ret;
		memcpy(&table[part->table_word], &image->regs[part->reg_word],
		       part->word_count * sizeof(u32));
	}

	for (i = 0; i < info->read_part_count; i++) {
		const struct rk_mpp_rkvdec2_link_part *part =
			&info->read_parts[i];

		ret = rk_mpp_rkvdec2_link_reg_part_check(part,
							 info->table_words,
							 image->reg_words);
		if (ret)
			return ret;
		memset(&table[part->table_word], 0,
		       part->word_count * sizeof(u32));
	}

	table[info->next_word] = lower_32_bits(next_iova);
	table[info->readback_word] = lower_32_bits(table_iova +
		info->read_parts[0].table_word * sizeof(u32));

	return 0;
}

VISIBLE_IF_KUNIT int __maybe_unused
rk_mpp_rkvdec2_read_link_table(struct rk_mpp_reg_result *result,
			       const struct rk_mpp_reg_image *image,
			       const struct rk_mpp_rkvdec2_link_info *info,
			       const u32 *table, u32 irq_status)
{
	struct rk_mpp_reg_region *region = &result->regions[0];
	u32 i;
	int ret;

	if (!table || !region->regs || region->reg_words < image->reg_words)
		return -EINVAL;

	for (i = 0; i < info->read_part_count; i++) {
		const struct rk_mpp_rkvdec2_link_part *part =
			&info->read_parts[i];

		ret = rk_mpp_rkvdec2_link_reg_part_check(part,
							 info->table_words,
							 image->reg_words);
		if (ret)
			return ret;
		memcpy(&region->regs[part->reg_word], &table[part->table_word],
		       part->word_count * sizeof(u32));
	}

	if (image->reg_words <= RK_MPP_RKVDEC_LINK_STATUS_WORD)
		return -EINVAL;

	region->regs[RK_MPP_RKVDEC_LINK_STATUS_WORD] = irq_status;

	return 0;
}

u32
rk_mpp_rkvdec2_link_table_irq_status(const struct rk_mpp_rkvdec2_link_info *info,
				     const u32 *table, u32 fallback)
{
	if (!table || info->irq_status_word >= info->table_words)
		return fallback;

	return table[info->irq_status_word] ?: fallback;
}

int rk_mpp_rkvdec2_read_ccu_link_table(struct rk_mpp_job *job,
				       const struct rk_mpp_rkvdec2_link_info *info,
				       u32 fallback_irq_status)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	const u32 *table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;
	u32 irq_status;

	irq_status =
		rk_mpp_rkvdec2_link_table_irq_status(info, table,
						     fallback_irq_status);

	return rk_mpp_rkvdec2_read_link_table(&job->reg_result, image, info, table,
					      irq_status);
}
