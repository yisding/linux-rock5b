// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

/*
 * rk_rga2_validate_bitblt() runs exactly one validator, so a task that sets
 * two features reaches only the first one in the chain. Every such pair must
 * be rejected by the validator that does run -- otherwise the second feature's
 * registers are emitted from fields nothing checked. These are the two pairs
 * that were not covered: quantize precedes color-key, and alpha-bitmap
 * precedes OSD.
 */
static void rk_rga2_validator_chain_exclusions_kunit(struct kunit *test)
{
	struct rk_rga2_bitblt_profile profile = { };
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;

	/* Quantize alone is accepted, and leaves color_key clear. */
	task.alpha_rop_flag = BIT(8);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &profile), 0);
	KUNIT_EXPECT_NE(test, profile.feature, RK_RGA2_FEATURE_COLOR_KEY);

	/* Quantize carrying a color key must be rejected, not silently
	 * promoted to a color-key emission with an unvalidated
	 * src_trans_mode.
	 */
	task.color_key_min = 1;
	task.src_trans_mode = 0x07;	/* neither 0x1e nor 0x1f */
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);
	KUNIT_EXPECT_NE(test, profile.feature, RK_RGA2_FEATURE_COLOR_KEY);

	/* An alpha-bitmap task the validator accepts on its own, so the
	 * rejection below is attributable to the OSD exclusion rather than
	 * to an earlier field check such as the missing pat address.
	 */
	task.color_key_min = 0;
	task.src_trans_mode = 0;
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_ARGB_5551,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;
	task.alpha_rop_mode = 0x1;
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.rgba5551_alpha.flags = BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &profile), 0);

	/* Alpha-bitmap carrying OSD must be rejected: both consume task->pat
	 * and only the alpha-bitmap validator would run.
	 */
	task.osd_info.enable = 1;
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);
	KUNIT_EXPECT_NE(test, profile.feature, RK_RGA2_FEATURE_OSD);
}

static void rk_rga2_img_base_align_kunit(struct kunit *test)
{
	static const struct {
		u32 format;
		bool write;
		u64 yrgb;
		u64 uv;
		int ret;
	} cases[] = {
		{ RK_RGA_FORMAT_RGBA_8888, false, 0x400004, 0, 0 },
		{ RK_RGA_FORMAT_RGBA_8888, false, 0x400001, 0, -EINVAL },
		{ RK_RGA_FORMAT_RGBA_8888, true, 0x40003f, 0, -EINVAL },
		{ RK_RGA_FORMAT_RGB_888, true, 0x400003, 0, 0 },
		{ RK_RGA_FORMAT_RGB_565, false, 0x400001, 0, -EINVAL },
		{ RK_RGA_FORMAT_YCBCR_400, true, 0x400001, 0, 0 },
		{ RK_RGA_FORMAT_YCBCR_420_SP, true, 0x400002, 0x401402, 0 },
		{ RK_RGA_FORMAT_YCBCR_420_SP, true, 0x400001, 0x401401, -EINVAL },
		{ RK_RGA_FORMAT_YCBCR_420_P, true, 0x400001, 0x401401, 0 },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rga_img_info_t img = {
			.format = cases[i].format,
			.yrgb_addr = cases[i].yrgb,
			.uv_addr = cases[i].uv,
		};

		KUNIT_EXPECT_EQ_MSG(test,
				    rk_rga2_check_img_base_align(&img,
								 cases[i].write),
				    cases[i].ret, "case %u", i);
	}
}

static void rk_rga2_compact_10bit_profile_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 src_info;

	rk_rga_kunit_img_10b_stride(&task.src);
	task.core = BIT(2);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT, 0xa);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_YUV10_EN);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_YUV10_ROUND_EN);

	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1920, 1080);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_HSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_HSCL_MODE,
				   RK_RGA2_SCALE_FORCE_TILE));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_VSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_VSCL_MODE,
				   RK_RGA2_SCALE_FORCE_TILE));

	/* Four pixels share five bytes: other starts have no byte address. */
	task.src.x_offset = 2;
	task.src.act_w = 1912;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EINVAL);
	task.src.x_offset = 4;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA2_MASK);
	task.src.x_offset = 0;
	task.src.act_w = 1920;

	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.src.vir_w = 3840; /* 1920 incompact pixels, byte stride */
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP_10B);
	rk_rga_kunit_img_10b_stride(&task.dst);
	task.core = BIT(2);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga2_565_dither_feature_flags_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_565,
					80, 64),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_565,
					80, 64),
		.alpha_rop_flag = BIT(0) | BIT(1) |
				  RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN,
		.alpha_rop_mode = 0x1,
		.rop_code = RK_RGA_ROP_AND,
	};

	/* librga's imrop word plus the dither bit it sets for 565 output. */
	KUNIT_EXPECT_TRUE(test, rk_rga2_task_uses_rop(&task));
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_rop(&task), 0);
	task.alpha_rop_flag |= BIT(7);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_rop(&task), -EOPNOTSUPP);

	/* The bit stays significant for a 32-bit destination. */
	task.alpha_rop_flag = BIT(0) | BIT(1) |
			      RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;
	task.src.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_rop(&task), -EOPNOTSUPP);

	/* Quantize on 565 with the bit: not mistaken for ROP, and accepted. */
	task.src.format = RK_RGA_FORMAT_RGB_565;
	task.dst.format = RK_RGA_FORMAT_RGB_565;
	task.alpha_rop_flag = BIT(8) | RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;
	task.alpha_rop_mode = 0;
	task.rop_code = 0;
	KUNIT_EXPECT_FALSE(test, rk_rga2_task_uses_rop(&task));
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_quantize(&task), 0);
	task.alpha_rop_flag |= BIT(7);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_quantize(&task), -EOPNOTSUPP);

	/* Alpha-bitmap and OSD compare the same masked word. */
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;
	KUNIT_EXPECT_EQ(test, rk_rga_feature_flags(&task),
			(u16)(RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE));
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	KUNIT_EXPECT_EQ(test, rk_rga_feature_flags(&task),
			task.alpha_rop_flag);

	/* RGA3 has no dither control and must not take the bit for a feature. */
	task.src.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.format = RK_RGA_FORMAT_RGB_565;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(9) |
			      RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_alpha_blend(&task), 0);
	task.alpha_rop_flag |= BIT(7);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_alpha_blend(&task),
			-EOPNOTSUPP);
}

static void rk_rga2_bilinear_downscale_gate_kunit(struct kunit *test)
{
	struct rga_req task = {
		.src = { .act_w = 1280, .act_h = 64 },
		.dst = { .act_w = 80, .act_h = 64 },
		.interp = { .horiz = RK_RGA2_INTERP_LINEAR },
	};
	bool filter;
	u32 active;
	u32 factor;
	u32 mode;

	/* 16x bilinear: the emitter cannot program it, so the gate refuses. */
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale_axis(1280, 80,
						       RK_RGA2_INTERP_LINEAR),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale(&task), -EOPNOTSUPP);

	/* Just under 16x, both accept it. */
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale_axis(1279, 80,
						       RK_RGA2_INTERP_LINEAR),
			0);

	/* The average filter keeps the BSP's exact-16x acceptance. */
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale_axis(1280, 80, 0), 0);
	task.interp.horiz = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale(&task), 0);

	/* The vertical axis uses its own filter. */
	task.src.act_w = 80;
	task.src.act_h = 1280;
	task.dst.act_h = 80;
	task.interp.verti = RK_RGA2_INTERP_LINEAR;
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale(&task), -EOPNOTSUPP);

	/* A bilinear upscale is not affected. */
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale_axis(80, 1280,
						       RK_RGA2_INTERP_LINEAR),
			0);

	/*
	 * At 2.5x the last point lands on a source pixel, so the step drops by
	 * one more; the vendor driver programs 10239 here too.
	 */
	rk_rga2_scale_factor(1280, 512, RK_RGA2_INTERP_LINEAR, &mode, &factor,
			     &filter, &active);
	KUNIT_EXPECT_EQ(test, factor & 0xffff, 10239U);
	KUNIT_EXPECT_EQ(test, active, 1279U);
}

struct rk_rga2_format_case {
	u32 format;
	int read;	/* the code, or -1 if RGA2 cannot */
	int write;
	const char *read_swaps;
	const char *write_swaps;
};

/* The rows of the format table whose two directions differ. */
static void rk_rga2_format_table_kunit(struct kunit *test)
{
	static const struct rk_rga2_format_case cases[] = {
		{ RK_RGA_FORMAT_ABGR_8888, 0x0, 0x0, "ra", "ra" },
		{ RK_RGA_FORMAT_RGBA_5551, -1, 0x5, "", "" },
		{ RK_RGA_FORMAT_BGRA_4444, -1, 0x6, "", "r" },
		{ RK_RGA_FORMAT_ARGB_5551, 0x5, 0x5, "", "a" },
		{ RK_RGA_FORMAT_ABGR_4444, 0x6, 0x6, "r", "ra" },
		{ RK_RGA_FORMAT_YVYU_422, 0x7, 0xe, "ru", "" },
		{ RK_RGA_FORMAT_YUYV_422, 0x7, 0xe, "r", "u" },
		{ RK_RGA_FORMAT_VYUY_422, 0x7, 0xc, "u", "" },
		{ RK_RGA_FORMAT_UYVY_422, 0x7, 0xc, "", "u" },
		{ RK_RGA_FORMAT_YUYV_420, -1, 0xf, "", "u" },
		{ RK_RGA_FORMAT_VYUY_420, -1, 0xd, "", "" },
		{ RK_RGA_FORMAT_YCBCR_420_P, 0xb, 0xb, "", "u" },
		{ RK_RGA_FORMAT_YCRCB_420_P, 0xb, 0xb, "u", "" },
		{ RK_RGA_FORMAT_YCRCB_422_P, 0x9, 0x9, "u", "u" },
		{ RK_RGA_FORMAT_YCRCB_420_SP_10B, 0xa, -1, "u", "" },
		{ RK_RGA_FORMAT_YCBCR_400, 0x8, 0x8, "", "" },
		{ RK_RGA_FORMAT_Y4, -1, 0x8, "", "" },
		{ RK_RGA_FORMAT_A8, -1, -1, "", "" },
		{ RK_RGA_FORMAT_BPP8, -1, -1, "", "" },
		{ 0x17, -1, -1, "", "" },
		{ 0x35, -1, -1, "", "" },
		{ U32_MAX, -1, -1, "", "" },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases) * 2; i++) {
		const struct rk_rga2_format_case *c = &cases[i / 2];
		bool write = i & 1;
		const char *swaps = write ? c->write_swaps : c->read_swaps;
		int code = write ? c->write : c->read;
		struct rk_rga2_format fmt;

		KUNIT_ASSERT_EQ_MSG(test,
				    rk_rga2_find_format(c->format, write, &fmt),
				    code < 0 ? -EOPNOTSUPP : 0,
				    "format %#x write %d", c->format, write);
		if (code < 0)
			continue;
		KUNIT_EXPECT_EQ_MSG(test, fmt.code, code,
				    "format %#x write %d", c->format, write);
		KUNIT_EXPECT_EQ_MSG(test, fmt.rb_swap, !!strchr(swaps, 'r'),
				    "format %#x write %d", c->format, write);
		KUNIT_EXPECT_EQ_MSG(test, fmt.alpha_swap, !!strchr(swaps, 'a'),
				    "format %#x write %d", c->format, write);
		KUNIT_EXPECT_EQ_MSG(test, fmt.uv_swap, !!strchr(swaps, 'u'),
				    "format %#x write %d", c->format, write);
	}

	/* A format that RGA2 knows has a layout. */
	for (u32 i = 0; i < 512; i++) {
		struct rk_rga2_format fmt = { .info = NULL };

		if (!rk_rga2_find_format(i / 2, i & 1, &fmt))
			KUNIT_EXPECT_NOT_NULL_MSG(test, fmt.info,
						  "format %#x", i / 2);
	}
}

static struct kunit_case rk_rga_rga2_validate_test_cases[] = {
	KUNIT_CASE(rk_rga2_format_table_kunit),
	KUNIT_CASE(rk_rga2_validator_chain_exclusions_kunit),
	KUNIT_CASE(rk_rga2_img_base_align_kunit),
	KUNIT_CASE(rk_rga2_compact_10bit_profile_kunit),
	KUNIT_CASE(rk_rga2_565_dither_feature_flags_kunit),
	KUNIT_CASE(rk_rga2_bilinear_downscale_gate_kunit),
	{ }
};

static struct kunit_suite rk_rga_rga2_validate_test_suite = {
	.name = "rk_rga_rewrite_rga2_validate",
	.test_cases = rk_rga_rga2_validate_test_cases,
};

kunit_test_suite(rk_rga_rga2_validate_test_suite);
