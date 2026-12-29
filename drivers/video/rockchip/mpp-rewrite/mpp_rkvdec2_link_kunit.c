// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_rkvdec2_link.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"

static void rk_mpp_rkvdec2_link_info_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_link_node_size(info),
			(size_t)1024);
	KUNIT_EXPECT_EQ(test, info->table_words, (u16)218);
	KUNIT_EXPECT_EQ(test, info->next_word, (u16)0);
	KUNIT_EXPECT_EQ(test, info->readback_word, (u16)1);
	KUNIT_EXPECT_EQ(test, info->irq_status_word, (u16)180);
	KUNIT_EXPECT_EQ(test, info->write_part_count, (u8)6);
	KUNIT_EXPECT_EQ(test, info->read_part_count, (u8)2);

	KUNIT_EXPECT_EQ(test, info->write_parts[0].table_word, (u16)4);
	KUNIT_EXPECT_EQ(test, info->write_parts[0].reg_word, (u16)8);
	KUNIT_EXPECT_EQ(test, info->write_parts[0].word_count, (u16)28);
	KUNIT_EXPECT_EQ(test, info->write_parts[5].table_word, (u16)164);
	KUNIT_EXPECT_EQ(test, info->write_parts[5].reg_word, (u16)256);
	KUNIT_EXPECT_EQ(test, info->write_parts[5].word_count, (u16)16);
	KUNIT_EXPECT_EQ(test, info->read_parts[1].table_word, (u16)190);
	KUNIT_EXPECT_EQ(test, info->read_parts[1].reg_word, (u16)258);
	KUNIT_EXPECT_EQ(test, info->read_parts[1].word_count, (u16)28);

	KUNIT_EXPECT_EQ(test, info->irq_base, 0x00U);
	KUNIT_EXPECT_EQ(test, info->err_mask, 0xf0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_decoded_length(0x2000, 0x1000),
			0x00400000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_decoded_length(0, 1),
			0xfffffc00U);
}

static void rk_mpp_rkvdec2_link_irq_decode_kunit(struct kunit *test)
{
	u32 status = 0xdeadbeef;

	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_link_irq_decode(0, 0x3ff,
								&status));
	KUNIT_EXPECT_EQ(test, status, 0xdeadbeefU);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_rkvdec2_link_irq_decode(RK_MPP_RKVDEC_LINK_IRQ_RAW,
							 0x155, &status));
	KUNIT_EXPECT_EQ(test, status, 0x155U);
	status = rk_mpp_rkvdec2_link_irq_ack(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
		RK_MPP_RKVDEC_LINK_IRQ_RAW | GENMASK(11, 8) | 0x55);
	KUNIT_EXPECT_EQ(test, status,
			(u32)(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE | 0x55));
}

static void rk_mpp_rkvdec2_fill_link_table_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_reg_image *image;
	u32 *regs;
	u32 *readback;
	u32 *table;
	struct rk_mpp_job *job;
	dma_addr_t iova = 0x12345000;
	dma_addr_t next = 0x12345400;
	u32 i;

	image = kunit_kzalloc(test, sizeof(*image), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, image);
	image->reg_words = 360;
	regs = kunit_kcalloc(test, image->reg_words, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	readback = kunit_kcalloc(test, image->reg_words, sizeof(*readback),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, readback);
	table = kunit_kzalloc(test, rk_mpp_rkvdec2_link_node_size(info),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);
	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	image->regs = regs;
	job->reg_result.regions[0].regs = readback;
	job->reg_result.regions[0].reg_words = image->reg_words;

	for (i = 0; i < image->reg_words; i++)
		regs[i] = 0xa5000000 | i;
	memset(table, 0xff, info->table_words * sizeof(*table));

	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_fill_link_table(image, info, table,
						       iova, next),
			0);

	KUNIT_EXPECT_EQ(test, table[info->next_word], lower_32_bits(next));
	KUNIT_EXPECT_EQ(test, table[info->readback_word],
			lower_32_bits(iova + 180 * sizeof(u32)));

	KUNIT_EXPECT_EQ(test, table[4], regs[8]);
	KUNIT_EXPECT_EQ(test, table[31], regs[35]);
	KUNIT_EXPECT_EQ(test, table[32], regs[64]);
	KUNIT_EXPECT_EQ(test, table[83], regs[115]);
	KUNIT_EXPECT_EQ(test, table[84], regs[128]);
	KUNIT_EXPECT_EQ(test, table[99], regs[143]);
	KUNIT_EXPECT_EQ(test, table[100], regs[160]);
	KUNIT_EXPECT_EQ(test, table[147], regs[207]);
	KUNIT_EXPECT_EQ(test, table[148], regs[224]);
	KUNIT_EXPECT_EQ(test, table[163], regs[239]);
	KUNIT_EXPECT_EQ(test, table[164], regs[256]);
	KUNIT_EXPECT_EQ(test, table[179], regs[271]);

	KUNIT_EXPECT_EQ(test, table[180], 0U);
	KUNIT_EXPECT_EQ(test, table[190], 0U);
	KUNIT_EXPECT_EQ(test, table[217], 0U);

	table[180] = 0x11111111;
	for (i = 0; i < 28; i++)
		table[190 + i] = 0xbb000000 | i;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_read_link_table(job, info, table), 0);
	/* The word that says how the frame ended comes along. */
	KUNIT_EXPECT_EQ(test, info->irq_status_word, (u16)180);
	KUNIT_EXPECT_EQ(test, readback[RK_MPP_RKVDEC_INT_STA_BASE / sizeof(u32)],
			0x11111111U);
	KUNIT_EXPECT_EQ(test, readback[258], 0xbb000000U);
	KUNIT_EXPECT_EQ(test, readback[285], 0xbb00001bU);
	KUNIT_EXPECT_EQ(test, regs[RK_MPP_RKVDEC_INT_STA_BASE / sizeof(u32)],
			0xa5000000U | RK_MPP_RKVDEC_INT_STA_BASE / sizeof(u32));

	image->reg_words = 285;
	job->reg_result.regions[0].reg_words = 285;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_read_link_table(job, info, table),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_fill_link_table(image, info, table,
						       iova, next),
			-EINVAL);

	image->reg_words = 128;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_fill_link_table(image, info, table,
						       iova, next),
			-EINVAL);
}

static struct kunit_case rk_mpp_rkvdec2_link_test_cases[] = {
	KUNIT_CASE(rk_mpp_rkvdec2_link_info_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_irq_decode_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_fill_link_table_kunit),
	{}
};

static struct kunit_suite rk_mpp_rkvdec2_link_test_suite = {
	.name = "rk_mpp_rewrite_rkvdec2_link",
	.test_cases = rk_mpp_rkvdec2_link_test_cases,
};

kunit_test_suite(rk_mpp_rkvdec2_link_test_suite);
