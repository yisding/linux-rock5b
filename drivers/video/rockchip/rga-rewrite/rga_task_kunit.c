// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga2_transform_expect(struct kunit *test, u8 rotate_mode,
				     s32 sina, s32 cosa, u8 rot, u8 mir,
				     bool x_mirror, bool y_mirror,
				     u16 dst_w, u16 dst_h)
{
	struct rga_req task = {
		.rotate_mode = rotate_mode,
		.sina = sina,
		.cosa = cosa,
		.dst = {
			.act_w = 640,
			.act_h = 480,
		},
	};
	struct rga_img_info_t dst = rk_rga_canvas_dst(&task);
	struct rk_rga_transform transform;

	KUNIT_EXPECT_EQ(test, rk_rga_decode_transform(&task, RK_RGA_MIRROR_ONCE,
						      &transform), 0);
	KUNIT_EXPECT_EQ(test, transform.turns, rot);
	KUNIT_EXPECT_EQ(test, transform.mirror, mir);
	KUNIT_EXPECT_EQ(test, transform.rot_90, !!(rot & 1));
	KUNIT_EXPECT_EQ(test, transform.x_mirror, x_mirror);
	KUNIT_EXPECT_EQ(test, transform.y_mirror, y_mirror);
	KUNIT_EXPECT_EQ(test, dst.act_w, dst_w);
	KUNIT_EXPECT_EQ(test, dst.act_h, dst_h);
}

static void rk_rga2_decode_transform_kunit(struct kunit *test)
{
	struct rk_rga_transform transform;
	struct rga_req bad = {
		.rotate_mode = 1,
		.sina = 1,
		.cosa = 1,
		.dst = {
			.act_w = 640,
			.act_h = 480,
		},
	};

	rk_rga2_transform_expect(test, 0, 0, 65536, 0, 0, false, false,
				 640, 480);
	rk_rga2_transform_expect(test, 1, 0, 65536, 0, 0, false, false,
				 640, 480);
	rk_rga2_transform_expect(test, 1, 65536, 0, 1, 0, false, false,
				 480, 640);
	rk_rga2_transform_expect(test, 1, 0, -65536, 2, 0, true, true,
				 640, 480);
	rk_rga2_transform_expect(test, 1, -65536, 0, 3, 0, true, true,
				 480, 640);
	rk_rga2_transform_expect(test, 2, 0, 0, 0, 1, true, false,
				 640, 480);
	rk_rga2_transform_expect(test, 3, 0, 0, 0, 2, false, true,
				 640, 480);
	rk_rga2_transform_expect(test, 4, 0, 0, 0, 3, true, true,
				 640, 480);
	rk_rga2_transform_expect(test, 1 | (2 << 4), -65536, 0, 3, 1,
				 false, true, 480, 640);

	KUNIT_EXPECT_EQ(test, rk_rga_decode_transform(&bad, RK_RGA_MIRROR_ONCE,
						      &transform), 0);
	KUNIT_EXPECT_EQ(test, transform.turns, 0);
	KUNIT_EXPECT_EQ(test, transform.mirror, 0);
	KUNIT_EXPECT_FALSE(test, transform.rot_90);
	bad.sina = 0;
	bad.cosa = 65536;
	bad.src.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_decode_transform(&bad, RK_RGA_MIRROR_ONCE,
						      &transform), -EOPNOTSUPP);
}

static void rk_rga3_transform_expect(struct kunit *test, u8 rotate_mode,
				     s32 sina, s32 cosa, bool rot_90,
				     bool x_mirror, bool y_mirror)
{
	struct rga_req task = {
		.rotate_mode = rotate_mode,
		.sina = sina,
		.cosa = cosa,
	};
	struct rk_rga_transform transform;

	KUNIT_EXPECT_EQ(test, rk_rga_decode_transform(&task, RK_RGA_MIRROR_CANCEL,
						      &transform), 0);
	KUNIT_EXPECT_EQ(test, transform.rot_90, rot_90);
	KUNIT_EXPECT_EQ(test, transform.x_mirror, x_mirror);
	KUNIT_EXPECT_EQ(test, transform.y_mirror, y_mirror);
}

static void rk_rga3_decode_transform_kunit(struct kunit *test)
{
	rk_rga3_transform_expect(test, 1, 65536, 0, true, false, false);
	rk_rga3_transform_expect(test, 1, 0, -65536, false, true, true);
	rk_rga3_transform_expect(test, 1, -65536, 0, true, true, true);
	rk_rga3_transform_expect(test, 1 | (2 << 4), -65536, 0, true, false,
				 true);
	rk_rga3_transform_expect(test, 0x5, 0, 0, false, false, false);
	rk_rga3_transform_expect(test, 0xf0, 0, 0, false, false, false);
	/* RGA3 cancels a mirror given in both nibbles; RGA2 does not. */
	rk_rga3_transform_expect(test, 0x22, 0, 0, false, false, false);
	rk_rga2_transform_expect(test, 0x22, 0, 0, 0, 1, true, false, 640, 480);
}

/*
 * librga's legacy paths always send a clip. RgaBlit sends the dst canvas in
 * canvas orientation, also for a 90 degree rotate whose act_w/act_h it
 * pre-swaps; RgaCollorFill sends [0, act - 1] with no offset. Both must pass
 * the ignored-semantics gate, and any narrower clip must still be refused.
 */
static void rk_rga_librga_clip_forms_kunit(struct kunit *test)
{
	struct rga_req rot =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_req fill = rk_rga_fill_task(0);
	struct rk_rga3_bitblt_profile profile;

	rot.rotate_mode = 1;
	rot.sina = 65536;
	rot.dst.vir_w = 720;
	rot.dst.vir_h = 1280;
	rot.dst.act_w = 1280;
	rot.dst.act_h = 720;
	rot.clip.xmax = 719;
	rot.clip.ymax = 1279;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&rot), 0);
	rot.clip.xmax = 718;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&rot),
			-EOPNOTSUPP);

	fill.dst.vir_w = 128;
	fill.dst.vir_h = 64;
	fill.dst.x_offset = 16;
	fill.dst.y_offset = 8;
	fill.clip.xmax = fill.dst.act_w - 1;
	fill.clip.ymax = fill.dst.act_h - 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&fill), 0);
	fill.clip.xmax = fill.dst.act_w - 2;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&fill),
			-EOPNOTSUPP);
	fill.render_mode = RK_RGA_RENDER_BITBLT;
	fill.clip.xmax = fill.dst.act_w - 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&fill),
			-EOPNOTSUPP);

	/* A LUT load has no dst, and librga leaves its clip uninitialized. */
	memset(&fill.dst, 0, sizeof(fill.dst));
	memset(&fill.clip, 0x5a, sizeof(fill.clip));
	fill.render_mode = RK_RGA_RENDER_UPDATE_PALETTE;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&fill), 0);

	/* im2d's clip stays in pixels while a P010 dst.vir_w is in bytes. */
	rot.yuv2rgb_mode = 0;
	rot.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				   1280, 720);
	rot.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	rk_rga_kunit_img_10b_stride(&rot.src);
	rot.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				   720, 1280);
	rot.dst.compact_mode = RK_RGA_10BIT_INCOMPACT;
	rk_rga_kunit_img_10b_stride(&rot.dst);
	swap(rot.dst.act_w, rot.dst.act_h);
	rot.clip.xmax = 719;
	rot.clip.ymax = 1279;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&rot, &profile), 0);
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&rot), 0);
	rot.sina = -65536;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&rot), 0);
	rot.clip.xmax = 718;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&rot),
			-EOPNOTSUPP);
}

static struct kunit_case rk_rga_task_test_cases[] = {
	KUNIT_CASE(rk_rga2_decode_transform_kunit),
	KUNIT_CASE(rk_rga3_decode_transform_kunit),
	KUNIT_CASE(rk_rga_librga_clip_forms_kunit),
	{ }
};

static struct kunit_suite rk_rga_task_test_suite = {
	.name = "rk_rga_rewrite_task",
	.test_cases = rk_rga_task_test_cases,
};

kunit_test_suite(rk_rga_task_test_suite);
