// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_image.c. */

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_av1_regs.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_hw.h"
#include "mpp_image.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_run.h"
#include "mpp_session.h"

static void rk_mpp_av1_reg_layout_kunit(struct kunit *test)
{
	resource_size_t sizes[RK_MPP_MAX_HW_REGS] = {
		RK_MPP_AV1_VCD_MIN_REG_SIZE,
		RK_MPP_AV1_CACHE_MIN_REG_SIZE,
		RK_MPP_AV1_AFBC_MIN_REG_SIZE,
	};
	u32 region = U32_MAX;
	u32 offset = U32_MAX;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_layout(&rk_mpp_av1_codec.layout, 3,
						    sizes),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_layout(&rk_mpp_av1_codec.layout, 2,
						    sizes),
			-EINVAL);

	sizes[1]--;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_layout(&rk_mpp_av1_codec.layout, 3,
						    sizes),
			-EINVAL);
	sizes[1]++;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout, 0,
						   sizeof(u32), &region,
						   &offset),
			0);
	KUNIT_EXPECT_EQ(test, region, 0U);
	KUNIT_EXPECT_EQ(test, offset, 0U);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout,
						   RK_MPP_AV1_CACHE_ABI_OFFSET +
						   0x34, sizeof(u32),
						   &region, &offset),
			0);
	KUNIT_EXPECT_EQ(test, region, 1U);
	KUNIT_EXPECT_EQ(test, offset, 0x34U);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout,
						   RK_MPP_AV1_AFBC_ABI_OFFSET +
						   0x34c, sizeof(u32),
						   &region, &offset),
			0);
	KUNIT_EXPECT_EQ(test, region, 2U);
	KUNIT_EXPECT_EQ(test, offset, 0x34cU);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout,
						   1, sizeof(u32),
						   &region, &offset),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout,
						   0x7fc, 2 * sizeof(u32),
						   &region, &offset),
			-ERANGE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout,
						   RK_MPP_AV1_AFBC_ABI_OFFSET +
						   RK_MPP_AV1_AFBC_MIN_REG_SIZE,
						   sizeof(u32),
						   &region, &offset),
			-ERANGE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout,
						   U32_MAX - 3,
						   2 * sizeof(u32),
						   &region, &offset),
			-EOVERFLOW);
}

static void rk_mpp_av1_lazy_regions_kunit(struct kunit *test)
{
	u32 vcd[] = { 0x11223344, 0x55667788 };
	u32 cache = 0xa5a5a5a5;
	u32 afbc = 0x5a5a5a5a;
	const struct {
		struct rk_mpp_request req;
		const void *payload;
		u32 offset;
	} msgs[] = {
		{ { .cmd = MPP_CMD_SET_REG_WRITE,
		    .size = sizeof(vcd) }, vcd, 0 },
		{ { .cmd = MPP_CMD_SET_REG_WRITE,
		    .offset = RK_MPP_AV1_CACHE_ABI_OFFSET + 0x34,
		    .size = sizeof(cache) }, &cache, 0x34 },
		{ { .cmd = MPP_CMD_SET_REG_WRITE,
		    .offset = RK_MPP_AV1_AFBC_ABI_OFFSET + 0x100,
		    .size = sizeof(afbc) }, &afbc, 0x100 },
	};
	struct rk_mpp_job *job;
	u32 i;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	job->client_type = RK_MPP_DEVICE_AV1DEC;

	for (i = 0; i < ARRAY_SIZE(msgs); i++) {
		KUNIT_ASSERT_EQ(test,
				rk_mpp_job_materialize_request(job,
							       &msgs[i].req,
							       msgs[i].payload),
				0);
		KUNIT_ASSERT_EQ(test, job->reg_image.write_count, i + 1);
		KUNIT_EXPECT_PTR_EQ(test, job->reg_image.writes[i].req,
				    &msgs[i].req);
		KUNIT_EXPECT_EQ(test, job->reg_image.writes[i].region, i);
		KUNIT_EXPECT_EQ(test, job->reg_image.writes[i].offset,
				msgs[i].offset);
	}
	KUNIT_EXPECT_EQ(test, job->reg_image.read_count, 0U);

	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regions[0].regs);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regions[1].regs);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regions[2].regs);
	KUNIT_EXPECT_EQ(test, job->reg_image.regions[0].reg_bytes,
			(u32)sizeof(vcd));
	KUNIT_EXPECT_EQ(test, job->reg_image.regions[1].reg_bytes, 0x38U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regions[2].reg_bytes, 0x104U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regions[0].regs[0], vcd[0]);
	KUNIT_EXPECT_EQ(test, job->reg_image.regions[0].regs[1], vcd[1]);
	KUNIT_EXPECT_EQ(test, job->reg_image.regions[1].regs[0x34 / 4], cache);
	KUNIT_EXPECT_EQ(test, job->reg_image.regions[2].regs[0x100 / 4], afbc);

	for (i = 0; i < RK_MPP_MAX_REGIONS; i++)
		kfree(job->reg_image.regions[i].regs);
}

static void rk_mpp_kunit_check_table(struct kunit *test,
				     const struct rk_mpp_codec *codec,
				     const struct rk_mpp_trans_table *table)
{
	u32 region_index;
	u32 region_offset;
	u32 i;

	for (i = 0; i < table->count; i++) {
		u32 index = table->base_words + table->regs[i];

		KUNIT_EXPECT_EQ(test,
				rk_mpp_reg_region_for_span(&codec->layout,
							   index * sizeof(u32),
							   sizeof(u32),
							   &region_index,
							   &region_offset), 0);
	}
}

/* Every register that a codec names lies in one of its blocks. */
static void rk_mpp_codec_tables_kunit(struct kunit *test)
{
	static const struct rk_mpp_codec * const codecs[] = {
		&rk_mpp_av1_codec, &rk_mpp_rkvdec2_codec, &rk_mpp_rkvenc2_codec,
	};
	u32 i, j;

	for (i = 0; i < ARRAY_SIZE(codecs); i++) {
		const struct rk_mpp_codec *codec = codecs[i];

		KUNIT_ASSERT_GT(test, codec->table_count, 0U);
		for (j = 0; j < codec->table_count; j++) {
			KUNIT_EXPECT_GT(test, codec->tables[j].count, 0U);
			rk_mpp_kunit_check_table(test, codec, &codec->tables[j]);
		}
		rk_mpp_kunit_check_table(test, codec, &codec->owned);
		KUNIT_EXPECT_LT(test, codec->format_word,
				codec->layout.regions[0].size / (u32)sizeof(u32));
		KUNIT_EXPECT_LE(test, codec->rcb_limit,
				(u32)RK_MPP_MAX_RCB_ELEMS);
	}

	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_codec_for_type(RK_MPP_DEVICE_AV1DEC),
			    &rk_mpp_av1_codec);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_codec_for_type(RK_MPP_DEVICE_RKVDEC),
			    &rk_mpp_rkvdec2_codec);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_codec_for_type(RK_MPP_DEVICE_RKVENC),
			    &rk_mpp_rkvenc2_codec);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_codec_for_type(0), NULL);
}

static void rk_mpp_av1_dynamic_metadata_kunit(struct kunit *test)
{
	const struct rk_mpp_codec *codec = &rk_mpp_av1_codec;
	struct rk_mpp_import *imports;
	struct rk_mpp_job *job;
	u32 av1_binding_count = 0;
	u32 binding_index = 0;
	u32 region_index;

	KUNIT_ASSERT_EQ(test, codec->table_count, codec->layout.region_count);
	for (region_index = 0; region_index < codec->table_count; region_index++)
		av1_binding_count += codec->tables[region_index].count;
	KUNIT_ASSERT_GT(test, av1_binding_count,
			(u32)RK_MPP_MAX_REG_TRANS_NUM);
	KUNIT_EXPECT_EQ(test, av1_binding_count, 103U);

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	imports = kunit_kcalloc(test, av1_binding_count, sizeof(*imports),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, imports);

	for (region_index = 0; region_index < codec->table_count; region_index++) {
		const struct rk_mpp_trans_table *table =
			&codec->tables[region_index];
		u32 i;

		for (i = 0; i < table->count; i++) {
			struct rk_mpp_reg_binding *binding;
			u32 mapped_region;
			u32 region_offset;
			u32 index = table->base_words + table->regs[i];
			int ret;

			ret = rk_mpp_reg_region_for_span(&rk_mpp_av1_codec.layout,
							 index * sizeof(u32),
							 sizeof(u32),
							 &mapped_region,
							 &region_offset);
			KUNIT_ASSERT_EQ(test, ret, 0);
			KUNIT_EXPECT_EQ(test, mapped_region, region_index);
			KUNIT_EXPECT_EQ(test, region_offset,
					(u32)table->regs[i] * sizeof(u32));
			ret = rk_mpp_job_bind_reg(job, index,
						  &imports[binding_index], 0,
						  0);
			KUNIT_ASSERT_EQ(test, ret, 0);
			binding = rk_mpp_job_find_reg_binding(job, index);
			KUNIT_ASSERT_NOT_NULL(test, binding);
			KUNIT_EXPECT_PTR_EQ(test, binding->import,
					    &imports[binding_index]);
			binding_index++;
		}
	}

	KUNIT_EXPECT_EQ(test, binding_index, av1_binding_count);
	KUNIT_EXPECT_EQ(test, job->reg_image.binding_count,
			av1_binding_count);
	KUNIT_EXPECT_GE(test, job->reg_image.binding_capacity,
			av1_binding_count);

	kfree(job->reg_image.bindings);
}

static void rk_mpp_av1_post_offset_provenance_kunit(struct kunit *test)
{
	struct rk_mpp_reg_binding binding = {
		.index = 65,
	};
	struct dma_buf dmabuf = {
		.size = 0x100,
	};
	struct rk_mpp_import import = {
		.dmabuf = &dmabuf,
		.iova = 0x80000000,
	};
	struct rk_mpp_session *session;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;
	struct device *dev;
	u32 *regs;

	session = rk_mpp_kunit_alloc_session(test, NULL);
	job = rk_mpp_kunit_alloc_job(test, session, NULL);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	regs = kunit_kcalloc(test, 512, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	hw->dev = dev;
	job->hw = hw;
	job->client_type = RK_MPP_DEVICE_AV1DEC;
	job->reg_image.regs = regs;
	job->reg_image.reg_words = 512;
	job->reg_image.reg_bytes = 512 * sizeof(*regs);
	job->reg_image.offsets[0].index = 65;
	job->reg_image.offsets[0].offset = 0x1000;
	job->reg_image.offset_count = 1;

	/* An optional zero fd cannot become an unretained DMA literal. */
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, regs[65], 0U);

	job->reg_image.translated = false;
	binding.import = &import;
	job->reg_image.bindings = &binding;
	job->reg_image.binding_count = 1;
	job->reg_image.offsets[0].offset = 0x40;
	regs[65] = lower_32_bits(import.iova);
	KUNIT_ASSERT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, binding.offset, 0x40U);
	KUNIT_EXPECT_EQ(test, regs[65], 0x80000040U);

	/* AV1 address registers are dereferenceable and reject exact-end. */
	job->reg_image.translated = false;
	binding.offset = 0;
	regs[65] = lower_32_bits(import.iova);
	job->reg_image.offsets[0].offset = (u32)dmabuf.size;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, binding.offset, 0U);

	/* One byte further is a genuine out-of-bounds address. */
	job->reg_image.translated = false;
	binding.offset = 0;
	regs[65] = lower_32_bits(import.iova);
	job->reg_image.offsets[0].offset = (u32)dmabuf.size + 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), -ERANGE);
}

static void rk_mpp_reg_offsets_kunit(struct kunit *test)
{
	struct rk_mpp_reg_offset offsets[] = {
		{ .index = 1, .offset = 4 },
		{ .index = 1, .offset = 8 },
		{ .index = 3, .offset = 0x20 },
	};
	struct rk_mpp_job *job;
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_SET_REG_ADDR_OFFSET,
		.size = 2 * sizeof(offsets[0]),
	};

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);

	/* The offsets of a second message come on top. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_materialize_request(job, &req, offsets), 0);
	req.size = sizeof(offsets[0]);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_materialize_request(job, &req, &offsets[2]),
			0);
	KUNIT_EXPECT_EQ(test, job->reg_image.offset_count,
			(u32)ARRAY_SIZE(offsets));
	KUNIT_EXPECT_EQ(test, job->reg_image.offsets[0].index, 1U);
	KUNIT_EXPECT_EQ(test, job->reg_image.offsets[0].offset, 4U);
	KUNIT_EXPECT_EQ(test, job->reg_image.offsets[2].index, 3U);
	KUNIT_EXPECT_EQ(test, job->reg_image.offsets[2].offset, 0x20U);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), 0);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regs);
	KUNIT_EXPECT_TRUE(test, job->reg_image.reg_words >= 4);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[1], 12U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[3], 0x20U);

	job->reg_image.regs[1] = U32_MAX;
	job->reg_image.offsets[0] = (struct rk_mpp_reg_offset) {
		.index = 1,
		.offset = 1,
	};
	job->reg_image.offset_count = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[1], U32_MAX);
	kfree(job->reg_image.regs);
	memset(job, 0, sizeof(*job));

	req.size = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_materialize_request(job, &req, NULL),
			0);
	KUNIT_EXPECT_EQ(test, job->reg_image.offset_count, 0U);

	req.size = sizeof(offsets) - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_materialize_request(job, &req, offsets),
			-EINVAL);

	req.size = sizeof(offsets[0]);
	job->reg_image.offset_count = RK_MPP_MAX_REG_TRANS_NUM;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_materialize_request(job, &req, offsets),
			-EINVAL);
}

static void rk_mpp_reg_offset_dma_bounds_kunit(struct kunit *test)
{
	struct rk_mpp_import import = {};
	struct rk_mpp_job *job;
	struct dma_buf *dmabuf;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->reg_image.regs =
		kunit_kcalloc(test, RK_MPP_RKVENC_BS_TOP_WORD + 2,
			      sizeof(*job->reg_image.regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regs);
	job->reg_image.reg_words = RK_MPP_RKVENC_BS_TOP_WORD + 2;
	job->reg_image.reg_bytes = job->reg_image.reg_words *
				    sizeof(*job->reg_image.regs);
	job->reg_image.bindings =
		kunit_kcalloc(test, RK_MPP_MAX_REG_TRANS_NUM,
			      sizeof(*job->reg_image.bindings), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.bindings);

	dmabuf = kunit_kzalloc(test, sizeof(*dmabuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);
	dmabuf->size = 0x1000;
	import.dmabuf = dmabuf;
	import.iova = 0xffffe000;
	job->reg_image.bindings[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_image.bindings[0].offset = 0x100;
	job->reg_image.bindings[0].import = &import;
	job->reg_image.binding_count = 1;
	job->reg_image.offsets[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_image.offsets[0].offset = 0xef0;
	job->reg_image.offset_count = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_image.bindings[0].offset, 0xff0U);
	KUNIT_EXPECT_EQ(test,
			job->reg_image.regs[RK_MPP_RKVENC_BS_TOP_WORD],
			0xffffeff0U);

	/*
	 * 0xff0 + 0x10 is exactly the end of the mapping: the end-exclusive
	 * limit pointer libmpp has programmed on register 172 since 2021.
	 */
	job->reg_image.offsets[0].offset = 0x10;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_image.bindings[0].offset, 0x1000U);
	KUNIT_EXPECT_EQ(test,
			job->reg_image.regs[RK_MPP_RKVENC_BS_TOP_WORD],
			0xfffff000U);

	/* The adjacent bitstream-bottom register is an ordinary address. */
	job->reg_image.fail_index = -1;
	job->reg_image.bindings[0].index = RK_MPP_RKVENC_BS_TOP_WORD + 1;
	job->reg_image.bindings[0].offset = 0xff0;
	job->reg_image.offsets[0].index = RK_MPP_RKVENC_BS_TOP_WORD + 1;
	job->reg_image.offsets[0].offset = 0x10;
	job->reg_image.regs[RK_MPP_RKVENC_BS_TOP_WORD + 1] = 0xffffeff0U;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, job->reg_image.fail_index,
			RK_MPP_RKVENC_BS_TOP_WORD + 1);

	/* One byte past it is rejected, and names the register. */
	job->reg_image.fail_index = -1;
	job->reg_image.bindings[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_image.bindings[0].offset = 0xff0;
	job->reg_image.offsets[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_image.regs[RK_MPP_RKVENC_BS_TOP_WORD] = 0xffffeff0U;
	job->reg_image.offsets[0].offset = 0x11;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, job->reg_image.bindings[0].offset, 0xff0U);
	KUNIT_EXPECT_EQ(test,
			job->reg_image.regs[RK_MPP_RKVENC_BS_TOP_WORD],
			0xffffeff0U);
	KUNIT_EXPECT_EQ(test, job->reg_image.fail_index,
			RK_MPP_RKVENC_BS_TOP_WORD);

	/* The first rejected index wins over any later one. */
	job->reg_image.fail_index = 7;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, job->reg_image.fail_index, 7);

	dmabuf->size = 2;
	import.iova = U32_MAX;
	job->reg_image.fail_index = -1;
	job->reg_image.bindings[0].offset = 0;
	job->reg_image.offsets[0].offset = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, job->reg_image.bindings[0].offset, 0U);
	KUNIT_EXPECT_EQ(test, job->reg_image.fail_index,
			RK_MPP_RKVENC_BS_TOP_WORD);
}

/* A session that did not say what it is for has one block of unknown size. */
static void rk_mpp_request_check_reg_span_kunit(struct kunit *test)
{
	static const struct {
		u32 offset;
		u32 size;
		int ret;
	} spans[] = {
		{ 0, RK_MPP_MAX_REG_IMAGE_BYTES, 0 },
		{ RK_MPP_MAX_REG_IMAGE_BYTES - 4, 4, 0 },
		{ RK_MPP_MAX_REG_IMAGE_BYTES - 4, 5, -ENOMEM },
		{ RK_MPP_MAX_REG_IMAGE_BYTES, 1, -ENOMEM },
		{ RK_MPP_MAX_REG_IMAGE_BYTES + 1, 1, -ENOMEM },
	};
	struct rk_mpp_request req = { .cmd = MPP_CMD_SET_REG_READ };
	struct rk_mpp_job *job;
	u32 i;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	for (i = 0; i < ARRAY_SIZE(spans); i++) {
		u32 region = U32_MAX;
		u32 offset = U32_MAX;
		int ret;

		ret = rk_mpp_job_find_regs(job, spans[i].offset, spans[i].size,
					   &region, &offset);
		KUNIT_EXPECT_EQ(test, ret, spans[i].ret);
		if (!ret) {
			KUNIT_EXPECT_EQ(test, region, 0U);
			KUNIT_EXPECT_EQ(test, offset, spans[i].offset);
		}
	}

	/* A message without registers is good, wherever it points. */
	KUNIT_EXPECT_EQ(test, rk_mpp_job_materialize_request(job, &req, NULL),
			0);
	req.offset = RK_MPP_MAX_REG_IMAGE_BYTES + 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_materialize_request(job, &req, NULL),
			0);
	KUNIT_EXPECT_EQ(test, job->reg_image.read_count, 0U);
}

static void rk_mpp_request_check_rkvdec_perf_span_kunit(struct kunit *test)
{
	struct rk_mpp_request req = {};
	u32 max_size = RK_MPP_RKVDEC_PERF_SEL_NUM * sizeof(u32);

	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req), 0);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET - 4;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-EINVAL);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req), 0);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET + max_size - 4;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req), 0);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET + max_size;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-ENOMEM);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET + 1;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-EINVAL);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET;
	req.size = 5;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-EINVAL);
}

static void rk_mpp_rkvdec2_vp9_translate_validate_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	struct rk_mpp_import *import;
	struct rk_mpp_kunit_vp9_cleanup *cleanup;
	struct dma_buf *dmabuf = NULL;
	struct device *dev;
	u32 raw_vp9_160;
	u32 raw_vp9_162;
	u32 raw_h264_only_173;
	int fd;
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	dev = rk_mpp_kunit_device(test, "kunit-dev");
	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, &session, hw);
	job->reg_image.regs = kunit_kcalloc(test, 200, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regs);
	fd = rk_mpp_kunit_dmabuf_fd(test, PAGE_SIZE, &dmabuf);
	KUNIT_ASSERT_GT(test, fd, 0);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	cleanup = kunit_kzalloc(test, sizeof(*cleanup), GFP_KERNEL);
	if (!cleanup) {
		kfree(import);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate VP9 cleanup");
	}
	raw_vp9_160 = fd | (4 << 10);
	raw_vp9_162 = fd | (8 << 10);
	raw_h264_only_173 = fd | (12 << 10);
	rk_mpp_session_init(&session, srv);
	session.client_type = RK_MPP_DEVICE_RKVDEC;
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	job->req_cnt = 2;
	hw->dev = dev;
	hw->irq.line = 42;
	hw->regs[0] = (void __iomem *)0x1;
	hw->reg_size[0] = RK_MPP_RKVDEC_INT_STA_BASE + sizeof(u32);

	import->fd = fd;
	import->srv = srv;
	import->dev = get_device(dev);
	import->dmabuf = dmabuf;
	import->iova = 0x80000000;
	refcount_set(&import->refs, 1);
	atomic_set(&srv->counters.import_count, 1);
	INIT_LIST_HEAD(&import->link);
	cleanup->job = job;
	cleanup->import = import;
	kunit_remove_action(test, rk_mpp_kunit_dma_buf_put, dmabuf);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_vp9_cleanup,
					cleanup);
	KUNIT_ASSERT_EQ(test, ret, 0);
	list_add_tail(&import->link, &session.imports);

	job->reg_image.reg_words = 200;
	job->reg_image.reg_bytes = 200 * sizeof(u32);
	job->reg_image.regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_VP9D;
	job->reg_image.regs[160] = raw_vp9_160;
	job->reg_image.regs[162] = raw_vp9_162;
	job->reg_image.regs[173] = raw_h264_only_173;
	job->reqs[0].req.cmd = MPP_CMD_SET_REG_WRITE;
	job->reqs[0].req.offset = RK_MPP_RKVDEC_START_BASE;
	job->reqs[0].req.size = sizeof(u32);
	job->reqs[1].req.cmd = MPP_CMD_SET_REG_READ;
	job->reqs[1].req.offset = RK_MPP_RKVDEC_INT_STA_BASE;
	job->reqs[1].req.size = sizeof(u32);
	job->reg_image.write_count = 1;
	job->reg_image.writes[0].req = &job->reqs[0].req;
	job->reg_image.writes[0].offset = RK_MPP_RKVDEC_START_BASE;
	job->reg_image.read_count = 1;
	job->reg_image.reads[0].req = &job->reqs[1].req;
	job->reg_image.reads[0].offset = RK_MPP_RKVDEC_INT_STA_BASE;

	KUNIT_ASSERT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_TRUE(test, job->reg_image.translated);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[160], 0x80000004U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[162], 0x80000008U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[173], raw_h264_only_173);
	/* Two registers use the buffer; each binding holds it. */
	KUNIT_ASSERT_EQ(test, job->reg_image.binding_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, job->reg_image.bindings[0].import, import);
	KUNIT_EXPECT_PTR_EQ(test, job->reg_image.bindings[1].import, import);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 3);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_validate(job), 0);

	job->reg_image.translated = false;
	job->reg_image.regs[RK_MPP_RKVDEC_REG_FMT] =
		rk_mpp_rkvdec2_codec.table_count;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), -EINVAL);

	kunit_release_action(test, rk_mpp_kunit_vp9_cleanup, cleanup);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.import_count), 0);
}

static void rk_mpp_explicit_iova_validation_kunit(struct kunit *test)
{
	static const u32 initial_iovas[] = {
		0x1000,
		0xfffffff0,
		0x10f0,
	};
	static const int expected[] = {
		0,
		-EOVERFLOW,
		-ERANGE,
	};
	struct rk_mpp_session *session;
	struct rk_mpp_import *import;
	struct rk_mpp_job *job;
	struct rk_mpp_job *offset_jobs[ARRAY_SIZE(expected)];
	struct rk_mpp_hw *hw;
	struct dma_buf *dmabuf;
	struct device *dev;
	u32 *regs;
	u32 i;

	session = rk_mpp_kunit_alloc_session(test, NULL);
	import = kunit_kzalloc(test, sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	job = rk_mpp_kunit_alloc_job(test, session, NULL);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	dmabuf = kunit_kzalloc(test, sizeof(*dmabuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	regs = kunit_kcalloc(test, 200, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	session->client_type = RK_MPP_DEVICE_RKVDEC;
	session->explicit_map_dev = dev;
	dmabuf->size = 0x100;
	import->dev = dev;
	import->dmabuf = dmabuf;
	import->iova = 0x1000;
	refcount_set(&import->refs, 1);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session->imports);
	hw->dev = dev;
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	job->hw = hw;
	job->trans_count = 1;
	job->reg_image.regs = regs;
	job->reg_image.reg_words = 200;
	job->reg_image.reg_bytes = 200 * sizeof(*regs);

	job->trans_table[0] = 17;
	regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_H264D;
	regs[17] = 0x1000;
	regs[128] = 0x1080;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_validate_explicit_iovas(job), 0);
	KUNIT_ASSERT_EQ(test, job->reg_image.binding_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, job->reg_image.bindings[0].import, import);
	KUNIT_EXPECT_PTR_EQ(test, job->reg_image.bindings[1].import, import);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 3);

	/* A custom table cannot omit a known decoder DMA-address register. */
	regs[130] = 0x1100;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_validate_explicit_iovas(job),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 3);

	regs[130] = 0;
	regs[128] = 0x0fff;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_validate_explicit_iovas(job),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 3);

	/* NO_TRANS still applies SET_REG_ADDR_OFFSET before final validation. */
	regs[128] = 0x1080;
	regs[17] = 0x1000;
	job->flags = MPP_FLAGS_REG_FD_NO_TRANS;
	job->reg_image.offsets[0] = (struct rk_mpp_reg_offset) {
		.index = 17,
		.offset = 0x20,
	};
	job->reg_image.offset_count = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, regs[17], 0x1020U);
	KUNIT_EXPECT_TRUE(test, job->reg_image.translated);

	refcount_set(&import->refs, 1);
	kfree(job->reg_image.bindings);

	/* Repeat NO_TRANS offset validation with no preexisting bindings. */
	for (i = 0; i < ARRAY_SIZE(offset_jobs); i++) {
		u32 *regs;

		offset_jobs[i] = kunit_kzalloc(test, sizeof(*offset_jobs[i]),
					       GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, offset_jobs[i]);
		regs = kunit_kcalloc(test, 200, sizeof(*regs), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, regs);
		offset_jobs[i]->session = session;
		offset_jobs[i]->client_type = RK_MPP_DEVICE_RKVDEC;
		offset_jobs[i]->hw = hw;
		offset_jobs[i]->flags = MPP_FLAGS_REG_FD_NO_TRANS;
		offset_jobs[i]->reg_image.regs = regs;
		offset_jobs[i]->reg_image.reg_words = 200;
		offset_jobs[i]->reg_image.reg_bytes = 200 * sizeof(*regs);
		offset_jobs[i]->reg_image.offsets[0] = (struct rk_mpp_reg_offset) {
			.index = 128,
			.offset = 0x20,
		};
		offset_jobs[i]->reg_image.offset_count = 1;
		regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_H264D;
		regs[128] = initial_iovas[i];

		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_translate_reg_image(offset_jobs[i]),
				expected[i]);
	}

	/* An fd job's offset leaves an empty address register empty. */
	job->flags = 0;
	regs[17] = 0;
	regs[128] = 0;
	job->reg_image.translated = false;
	job->reg_image.bindings = NULL;
	job->reg_image.binding_count = 0;
	job->reg_image.binding_capacity = 0;
	job->reg_image.offsets[0].offset = 0x20;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, regs[17], 0U);
	KUNIT_EXPECT_EQ(test, job->reg_image.binding_count, 0U);

	/* The successful case began without a binding and retained the final IOVA. */
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_image.regs[128], 0x1020U);
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_image.binding_count, 1U);
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_image.bindings[0].index, 128U);
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_image.bindings[0].offset, 0x20U);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 2);
	KUNIT_EXPECT_EQ(test, offset_jobs[1]->reg_image.regs[128], 0xfffffff0U);
	KUNIT_EXPECT_EQ(test, offset_jobs[2]->reg_image.regs[128], 0x1110U);

	refcount_dec(&import->refs);
	list_del_init(&import->link);
	for (i = 0; i < ARRAY_SIZE(offset_jobs); i++)
		kfree(offset_jobs[i]->reg_image.bindings);
}

/* The row buffers of a job are those of the session's later jobs as well. */
static void rk_mpp_rcb_info_kunit(struct kunit *test)
{
	static const struct {
		u32 client_type;
		u32 limit;
	} types[] = {
		{ RK_MPP_DEVICE_AV1DEC, RK_MPP_MAX_RCB_ELEMS },
		{ RK_MPP_DEVICE_RKVDEC, RK_MPP_MAX_RCB_ELEMS },
		{ RK_MPP_DEVICE_RKVENC, 4 },
		{ RK_MPP_DEVICE_BUTT, RK_MPP_MAX_RCB_ELEMS },
	};
	struct rk_mpp_rcb_desc descs[RK_MPP_MAX_RCB_ELEMS + 1];
	struct rk_mpp_request req = { .cmd = MPP_CMD_SET_RCB_INFO };
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, NULL);
	u32 i;

	for (i = 0; i < ARRAY_SIZE(descs); i++)
		descs[i] = (struct rk_mpp_rcb_desc) { .index = i, .size = 64 };

	for (i = 0; i < ARRAY_SIZE(types); i++) {
		struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session,
								NULL);
		u32 limit = types[i].limit;

		job->client_type = types[i].client_type;
		session->rcb_count = 0;
		req.size = (limit + 1) * sizeof(descs[0]);
		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_materialize_request(job, &req, descs),
				-EINVAL);
		req.size = sizeof(descs[0]) + 1;
		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_materialize_request(job, &req, descs),
				-EINVAL);
		KUNIT_EXPECT_EQ(test, job->reg_image.rcb_count, 0U);
		KUNIT_EXPECT_EQ(test, session->rcb_count, 0U);

		req.size = limit * sizeof(descs[0]);
		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_materialize_request(job, &req, descs),
				0);
		KUNIT_EXPECT_EQ(test, job->reg_image.rcb_count, limit);
		KUNIT_EXPECT_MEMEQ(test, job->reg_image.rcb_descs, descs,
				   req.size);
		KUNIT_EXPECT_EQ(test, session->rcb_count, limit);
		KUNIT_EXPECT_MEMEQ(test, session->rcb_descs, descs, req.size);
	}
}

static void rk_mpp_rcb_invalid_index_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *hw;
	u32 max_words = RK_MPP_MAX_REG_IMAGE_BYTES / sizeof(u32);
	struct rk_mpp_job *job;

	rk_mpp_session_init(&session, NULL);
	session.client_type = RK_MPP_DEVICE_RKVENC;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->rcb.iova = 0x80000000;
	hw->rcb.size = 0x300;
	hw->rcb.count = 2;
	job = rk_mpp_kunit_alloc_job(test, &session, hw);

	job->client_type = RK_MPP_DEVICE_RKVENC;
	hw->rcb.descs[0].index = 2;
	hw->rcb.descs[0].size = 0x100;
	hw->rcb.descs[1].index = 4;
	hw->rcb.descs[1].size = 0x100;
	job->reg_image.rcb_count = 3;
	job->reg_image.rcb_descs[0].index = 2;
	job->reg_image.rcb_descs[0].size = 0x100;
	job->reg_image.rcb_descs[1].index = max_words;
	job->reg_image.rcb_descs[1].size = 0x100;
	job->reg_image.rcb_descs[2].index = 4;
	job->reg_image.rcb_descs[2].size = 0x100;

	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regs);
	KUNIT_ASSERT_GT(test, job->reg_image.reg_words, 4U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[2], 0x80000000U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[4], 0x80000100U);
	KUNIT_EXPECT_EQ(test, job->reg_image.binding_count, 2U);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_hold_explicit_iova(job, 4, NULL), 0);
	job->reg_image.regs[4]++;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_hold_explicit_iova(job, 4, NULL), -ERANGE);
	job->reg_image.regs[4] = 0x80000100U;

	hw->rcb.iova = 0;
	job->reg_image.rcb_count = 1;
	job->reg_image.rcb_descs[0].index = 4;
	job->reg_image.rcb_descs[0].size = 0x100;
	job->reg_image.regs[4] = 0xdeadbeef;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[4], 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_hold_explicit_iova(job, 4, NULL), 0);

	/*
	 * An index past the client's own register region must be skipped like
	 * any other out-of-range descriptor, not fail the job: session-level
	 * rcb_descs are sticky, so returning an error here killed every later
	 * job on the session rather than just ignoring one bad entry.
	 */
	hw->rcb.iova = 0x80000000;
	job->reg_image.rcb_count = 2;
	job->reg_image.rcb_descs[0].index =
		RK_MPP_RKVENC2_MIN_REG_SIZE / sizeof(u32);
	job->reg_image.rcb_descs[0].size = 0x100;
	job->reg_image.rcb_descs[1].index = 4;
	job->reg_image.rcb_descs[1].size = 0x100;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[4], 0x80000000U);

	/* A valid register number that is absent from trusted DT RCB data is not patched. */
	job->reg_image.rcb_count = 2;
	job->reg_image.rcb_descs[0].index = 3;
	job->reg_image.rcb_descs[0].size = 0x80;
	job->reg_image.rcb_descs[1].index = 4;
	job->reg_image.rcb_descs[1].size = 0x100;
	job->reg_image.regs[3] = 0xdeadbeef;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[3], 0xdeadbeefU);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[4], 0x80000000U);

	/* A request cannot reserve more than the trusted descriptor permits. */
	job->reg_image.rcb_count = 1;
	job->reg_image.rcb_descs[0].index = 4;
	job->reg_image.rcb_descs[0].size = 0x101;
	job->reg_image.regs[4] = 0xa5a5a5a5;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[4], 0xa5a5a5a5U);

	kfree(job->reg_image.bindings);
	kfree(job->reg_image.regs);
}

static void rk_mpp_rcb_trusted_extent_kunit(struct kunit *test)
{
	struct rk_mpp_reg_binding *binding;
	struct rk_mpp_import import = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *regs;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	regs = kunit_kcalloc(test, 8, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	hw->rcb.iova = 0x80000000;
	hw->rcb.size = 0x200;
	hw->rcb.count = 2;
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->reg_image.regs = regs;
	job->reg_image.reg_words = 8;
	job->reg_image.reg_bytes = 8 * sizeof(*regs);
	job->reg_image.rcb_count = 3;

	hw->rcb.descs[0] = (struct rk_mpp_rcb_desc) {
		.index = 2,
		.size = 0x180,
	};
	hw->rcb.descs[1] = (struct rk_mpp_rcb_desc) {
		.index = 4,
		.size = 0x100,
	};
	job->reg_image.rcb_descs[0] = (struct rk_mpp_rcb_desc) {
		.index = 2,
		.size = 1,
	};
	job->reg_image.rcb_descs[1] = job->reg_image.rcb_descs[0];
	job->reg_image.rcb_descs[2] = (struct rk_mpp_rcb_desc) {
		.index = 4,
		.size = 1,
	};
	regs[4] = 0xa5a5a5a5;

	/* A short request still reserves the complete trusted hardware extent. */
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, regs[2], 0x80000000U);
	KUNIT_EXPECT_EQ(test, regs[4], 0xa5a5a5a5U);
	KUNIT_EXPECT_EQ(test, job->reg_image.binding_count, 1U);

	/* With enough room, the duplicate is ignored and consumes no extent. */
	hw->rcb.size = 0x300;
	job->reg_image.binding_count = 0;
	regs[2] = 0;
	regs[4] = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, regs[2], 0x80000000U);
	KUNIT_EXPECT_EQ(test, regs[4], 0x80000180U);
	KUNIT_EXPECT_EQ(test, job->reg_image.binding_count, 2U);

	/* RCB memory replaces a client's address, but the buffer stays held. */
	job->reg_image.binding_count = 0;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_bind_reg(job, 4, &import, 0x10, 0x90000010),
			0);
	regs[4] = 0x90000010;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, regs[4], 0x80000180U);
	KUNIT_EXPECT_EQ(test, job->reg_image.binding_count, 2U);
	binding = rk_mpp_job_find_reg_binding(job, 4);
	KUNIT_ASSERT_NOT_NULL(test, binding);
	KUNIT_EXPECT_PTR_EQ(test, binding->import, &import);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_hold_explicit_iova(job, 4, NULL), 0);

	kfree(job->reg_image.bindings);
}

static void rk_mpp_rkvdec_rcb_width_gate_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;

	rk_mpp_session_init(&session, NULL);
	session.client_type = RK_MPP_DEVICE_RKVDEC;
	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->rcb.min_width = 1920;
	job = rk_mpp_kunit_alloc_job(test, &session, hw);
	job->client_type = RK_MPP_DEVICE_RKVDEC;

	job->codec_info[RK_MPP_DEC_INFO_WIDTH] = 1919;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvdec_rcb_enabled(job));

	job->codec_info[RK_MPP_DEC_INFO_WIDTH] = 1920;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvdec_rcb_enabled(job));

	job->codec_info[RK_MPP_DEC_INFO_WIDTH] = 0;
	hw->rcb.min_width = 0;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvdec_rcb_enabled(job));

	hw->rcb.min_width = 1920;
	job->client_type = RK_MPP_DEVICE_RKVENC;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvdec_rcb_enabled(job));
}

static struct kunit_case rk_mpp_image_test_cases[] = {
	KUNIT_CASE(rk_mpp_av1_reg_layout_kunit),
	KUNIT_CASE(rk_mpp_codec_tables_kunit),
	KUNIT_CASE(rk_mpp_av1_lazy_regions_kunit),
	KUNIT_CASE(rk_mpp_av1_dynamic_metadata_kunit),
	KUNIT_CASE(rk_mpp_av1_post_offset_provenance_kunit),
	KUNIT_CASE(rk_mpp_reg_offsets_kunit),
	KUNIT_CASE(rk_mpp_reg_offset_dma_bounds_kunit),
	KUNIT_CASE(rk_mpp_request_check_reg_span_kunit),
	KUNIT_CASE(rk_mpp_request_check_rkvdec_perf_span_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_vp9_translate_validate_kunit),
	KUNIT_CASE(rk_mpp_explicit_iova_validation_kunit),
	KUNIT_CASE(rk_mpp_rcb_info_kunit),
	KUNIT_CASE(rk_mpp_rcb_invalid_index_kunit),
	KUNIT_CASE(rk_mpp_rcb_trusted_extent_kunit),
	KUNIT_CASE(rk_mpp_rkvdec_rcb_width_gate_kunit),
	{}
};

static struct kunit_suite rk_mpp_image_test_suite = {
	.name = "rk_mpp_rewrite_image",
	.test_cases = rk_mpp_image_test_cases,
};

kunit_test_suite(rk_mpp_image_test_suite);
