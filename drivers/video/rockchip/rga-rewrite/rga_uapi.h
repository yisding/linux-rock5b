/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA_UAPI_H__
#define __RGA_UAPI_H__

#include <linux/bits.h>
#include <linux/ioctl.h>
#include <linux/stddef.h>
#include <linux/types.h>

#define RK_RGA_FULL_CSC_ENABLE		BIT(0)
#define RK_RGA2_INTERP_DEFAULT			0
#define RK_RGA2_INTERP_LINEAR			1
#define RK_RGA2_INTERP_BICUBIC			2
#define RK_RGA2_INTERP_AVERAGE			3
#define RK_RGA_RASTER_MODE			BIT(0)
#define RK_RGA_FBC_MODE			BIT(1)
#define RK_RGA_TILE_MODE			BIT(2)

/*
 * RKFBC64x4 and AFBC32x8 are RGA2-Pro compressed modes. RK3588 is
 * documented as one RGA2-Enhance core plus two RGA3 cores, so the rewrite
 * recognizes these userspace mode values but rejects submit profiles that
 * require them.
 */
#define RK_RGA_RKFBC_MODE			BIT(4)
#define RK_RGA_AFBC32X8_MODE			BIT(5)
#define RK_RGA_10BIT_INCOMPACT			1
#define RGA_IOC_MAGIC			'r'
#define RGA_IOW(nr, type)		_IOW(RGA_IOC_MAGIC, nr, type)
#define RGA_IOR(nr, type)		_IOR(RGA_IOC_MAGIC, nr, type)
#define RGA_IOWR(nr, type)		_IOWR(RGA_IOC_MAGIC, nr, type)
#define RGA_BLIT_SYNC			0x5017
#define RGA_BLIT_ASYNC			0x5018
#define RGA_FLUSH			0x5019
#define RGA_GET_RESULT			0x501a
#define RGA_GET_VERSION			0x501b
#define RGA_CACHE_FLUSH			0x501c
#define RGA2_FLUSH			0x6019
#define RGA2_GET_RESULT		0x601a
#define RGA2_GET_VERSION		0x601b
#define RGA_IMPORT_DMA			0x601d
#define RGA_RELEASE_DMA			0x601e
#define RGA_TASK_NUM_MAX		256
#define RGA_BUFFER_POOL_SIZE_MAX	40
#define RGA_VERSION_SIZE		16
#define RGA_HW_SIZE			5
#define RK_RGA_CORE_RGA3_MASK		(BIT(0) | BIT(1))
#define RK_RGA_CORE_RGA2_MASK		(BIT(2) | BIT(3))
#define RK_RGA_CORE_MASK		(RK_RGA_CORE_RGA3_MASK | \
					 RK_RGA_CORE_RGA2_MASK)
#define RK_RGA_CORE_COUNTER_COUNT	4

enum rk_rga_memory_type {
	RGA_DMA_BUFFER = 0,
	RGA_VIRTUAL_ADDRESS,
	RGA_PHYSICAL_ADDRESS,
	RGA_DMA_BUFFER_PTR,
};

enum rk_rga_import_type {
	RK_RGA_IMPORT_DMABUF,
	RK_RGA_IMPORT_USERPTR,
};

enum rk_rga_render_mode {
	RK_RGA_RENDER_BITBLT = 0x0,
	RK_RGA_RENDER_COLOR_PALETTE = 0x1,
	RK_RGA_RENDER_COLOR_FILL = 0x2,
	RK_RGA_RENDER_UPDATE_PALETTE = 0x6,
	RK_RGA_RENDER_UPDATE_PATTERN = 0x7,
};

enum rk_rga_format {
	RK_RGA_FORMAT_RGBA_8888 = 0x0,
	RK_RGA_FORMAT_RGBX_8888 = 0x1,
	RK_RGA_FORMAT_RGB_888 = 0x2,
	RK_RGA_FORMAT_BGRA_8888 = 0x3,
	RK_RGA_FORMAT_RGB_565 = 0x4,
	RK_RGA_FORMAT_RGBA_5551 = 0x5,
	RK_RGA_FORMAT_RGBA_4444 = 0x6,
	RK_RGA_FORMAT_BGR_888 = 0x7,
	RK_RGA_FORMAT_YCBCR_422_SP = 0x8,
	RK_RGA_FORMAT_YCBCR_422_P = 0x9,
	RK_RGA_FORMAT_YCBCR_420_SP = 0xa,
	RK_RGA_FORMAT_YCBCR_420_P = 0xb,
	RK_RGA_FORMAT_YCRCB_422_SP = 0xc,
	RK_RGA_FORMAT_YCRCB_422_P = 0xd,
	RK_RGA_FORMAT_YCRCB_420_SP = 0xe,
	RK_RGA_FORMAT_YCRCB_420_P = 0xf,
	RK_RGA_FORMAT_BPP1 = 0x10,
	RK_RGA_FORMAT_BPP2 = 0x11,
	RK_RGA_FORMAT_BPP4 = 0x12,
	RK_RGA_FORMAT_BPP8 = 0x13,
	RK_RGA_FORMAT_Y4 = 0x14,
	RK_RGA_FORMAT_YCBCR_400 = 0x15,
	RK_RGA_FORMAT_BGRX_8888 = 0x16,
	RK_RGA_FORMAT_YVYU_422 = 0x18,
	RK_RGA_FORMAT_YVYU_420 = 0x19,
	RK_RGA_FORMAT_VYUY_422 = 0x1a,
	RK_RGA_FORMAT_VYUY_420 = 0x1b,
	RK_RGA_FORMAT_YUYV_422 = 0x1c,
	RK_RGA_FORMAT_YUYV_420 = 0x1d,
	RK_RGA_FORMAT_UYVY_422 = 0x1e,
	RK_RGA_FORMAT_UYVY_420 = 0x1f,
	RK_RGA_FORMAT_YCBCR_420_SP_10B = 0x20,
	RK_RGA_FORMAT_YCRCB_420_SP_10B = 0x21,
	RK_RGA_FORMAT_YCBCR_422_SP_10B = 0x22,
	RK_RGA_FORMAT_YCRCB_422_SP_10B = 0x23,
	RK_RGA_FORMAT_BGR_565 = 0x24,
	RK_RGA_FORMAT_BGRA_5551 = 0x25,
	RK_RGA_FORMAT_BGRA_4444 = 0x26,
	RK_RGA_FORMAT_ARGB_8888 = 0x28,
	RK_RGA_FORMAT_XRGB_8888 = 0x29,
	RK_RGA_FORMAT_ARGB_5551 = 0x2a,
	RK_RGA_FORMAT_ARGB_4444 = 0x2b,
	RK_RGA_FORMAT_ABGR_8888 = 0x2c,
	RK_RGA_FORMAT_XBGR_8888 = 0x2d,
	RK_RGA_FORMAT_ABGR_5551 = 0x2e,
	RK_RGA_FORMAT_ABGR_4444 = 0x2f,
	RK_RGA_FORMAT_RGBA_2BPP = 0x30,
	RK_RGA_FORMAT_A8 = 0x31,
	RK_RGA_FORMAT_YCBCR_444_SP = 0x32,
	RK_RGA_FORMAT_YCRCB_444_SP = 0x33,
	RK_RGA_FORMAT_Y8 = 0x34,
};

struct rga_version_t {
	__u32 major;
	__u32 minor;
	__u32 revision;
	__u8 str[RGA_VERSION_SIZE];
};

struct rga_hw_versions_t {
	struct rga_version_t version[RGA_HW_SIZE];
	__u32 size;
};

struct rga_memory_parm {
	__u32 width;
	__u32 height;
	__u32 format;
	__u32 size;
};

struct rga_external_buffer {
	__u64 memory;
	__u32 type;
	__u32 handle;
	struct rga_memory_parm memory_parm;
	__u8 reserve[252];
};

struct rga_buffer_pool {
	__u64 buffers_ptr;
	__u32 size;
};

struct rga_user_request {
	__u64 task_ptr;
	__u32 task_num;
	__u32 id;
	__u32 sync_mode;
	__u32 release_fence_fd;
	__u32 mpi_config_flags;
	__u32 acquire_fence_fd;
	__u8 reservr[120];
};

struct rga_color_fill_t {
	__s16 gr_x_a;
	__s16 gr_y_a;
	__s16 gr_x_b;
	__s16 gr_y_b;
	__s16 gr_x_g;
	__s16 gr_y_g;
	__s16 gr_x_r;
	__s16 gr_y_r;
};

struct rga_fading_t {
	__u8 b;
	__u8 g;
	__u8 r;
	__u8 res;
};

struct rga_mmu_t {
	__u8 mmu_en;
	__u64 base_addr;
	__u32 mmu_flag;
};

struct rga_rect_t {
	__u16 xmin;
	__u16 xmax;
	__u16 ymin;
	__u16 ymax;
};

struct rga_point_t {
	__u16 x;
	__u16 y;
};

struct rga_line_draw_t {
	struct rga_point_t start_point;
	struct rga_point_t end_point;
	__u32 color;
	__u32 flag;
	__u32 line_width;
};

struct rga_csc_coe {
	__s16 r_v;
	__s16 g_y;
	__s16 b_u;
	__s32 off;
};

struct rga_full_csc {
	__u8 flag;
	struct rga_csc_coe coe_y;
	struct rga_csc_coe coe_u;
	struct rga_csc_coe coe_v;
};

struct rga_csc_range {
	__u16 max;
	__u16 min;
};

struct rga_csc_clip {
	struct rga_csc_range y;
	struct rga_csc_range uv;
};

struct rga_mosaic_info {
	__u8 enable;
	__u8 mode;
};

struct rga_gauss_config {
	__u32 size;
	__u64 coe_ptr;
};

struct rga_osd_invert_factor {
	__u8 alpha_max;
	__u8 alpha_min;
	__u8 yg_max;
	__u8 yg_min;
	__u8 crb_max;
	__u8 crb_min;
};

struct rga_color {
	union {
		struct {
			__u8 red;
			__u8 green;
			__u8 blue;
			__u8 alpha;
		};
		__u32 value;
	};
};

struct rga_osd_bpp2 {
	__u8 ac_swap;
	__u8 endian_swap;
	struct rga_color color0;
	struct rga_color color1;
};

struct rga_osd_mode_ctrl {
	__u8 mode;
	__u8 direction_mode;
	__u8 width_mode;
	__u16 block_fix_width;
	__u8 block_num;
	__u16 flags_index;
	__u8 color_mode;
	__u8 invert_flags_mode;
	__u8 default_color_sel;
	__u8 invert_enable;
	__u8 invert_mode;
	__u8 invert_thresh;
	__u8 unfix_index;
};

struct rga_osd_info {
	__u8 enable;
	struct rga_osd_mode_ctrl mode_ctrl;
	struct rga_osd_invert_factor cal_factor;
	struct rga_osd_bpp2 bpp2_info;
	union {
		struct {
			__u32 last_flags0;
			__u32 last_flags1;
		};
		__u64 last_flags;
	};
	union {
		struct {
			__u32 cur_flags0;
			__u32 cur_flags1;
		};
		__u64 cur_flags;
	};
};

struct rga_pre_intr_info {
	__u8 enable;
	__u8 read_intr_en;
	__u8 write_intr_en;
	__u8 read_hold_en;
	__u32 read_threshold;
	__u32 write_start;
	__u32 write_step;
};

struct rga_img_info_t {
	__u64 yrgb_addr;
	__u64 uv_addr;
	__u64 v_addr;
	__u32 format;
	__u16 act_w;
	__u16 act_h;
	__u16 x_offset;
	__u16 y_offset;
	__u16 vir_w;
	__u16 vir_h;
	__u16 endian_mode;
	__u16 alpha_swap;
	__u16 rotate_mode;
	__u16 rd_mode;
	__u16 compact_mode;
	__u16 is_10b_endian;
	__u16 enable;
};

struct rga_feature {
	__u32 global_alpha_en:1;
	__u32 full_csc_clip_en:1;
	__u32 user_close_fence:1;
};

struct rga_interp {
	__u8 horiz:4;
	__u8 verti:4;
};

struct rga_rgba5551_alpha {
	__u16 flags;
	__u8 alpha0;
	__u8 alpha1;
};

struct rga_req {
	__u8 render_mode;
	struct rga_img_info_t src;
	struct rga_img_info_t dst;
	struct rga_img_info_t pat;
	__u64 rop_mask_addr;
	__u64 LUT_addr;
	struct rga_rect_t clip;
	__s32 sina;
	__s32 cosa;
	__u16 alpha_rop_flag;
	union {
		struct rga_interp interp;
		__u8 scale_mode;
	};
	__u32 color_key_max;
	__u32 color_key_min;
	__u32 fg_color;
	__u32 bg_color;
	struct rga_color_fill_t gr_color;
	struct rga_line_draw_t line_draw_info;
	struct rga_fading_t fading;
	__u8 PD_mode;
	__u8 alpha_global_value;
	__u16 rop_code;
	__u8 bsfilter_flag;
	__u8 palette_mode;
	__u8 yuv2rgb_mode;
	__u8 endian_mode;
	__u8 rotate_mode;
	__u8 color_fill_mode;
	struct rga_mmu_t mmu_info;
	__u8 alpha_rop_mode;
	__u8 src_trans_mode;
	__u8 dither_mode;
	struct rga_full_csc full_csc;
	__s32 in_fence_fd;
	__u8 core;
	__u8 priority;
	__s32 out_fence_fd;
	__u8 handle_flag;
	struct rga_mosaic_info mosaic_info;
	__u8 uvhds_mode;
	__u8 uvvds_mode;
	struct rga_osd_info osd_info;
	struct rga_pre_intr_info pre_intr_info;
	__u8 fg_global_alpha;
	__u8 bg_global_alpha;
	struct rga_feature feature;
	struct rga_csc_clip full_csc_clip;
	struct rga_rgba5551_alpha rgba5551_alpha;
	struct rga_gauss_config gauss_config;
	__u8 reservr[24];
};
#define RGA_IOC_GET_DRVIER_VERSION	RGA_IOR(0x1, struct rga_version_t)
#define RGA_IOC_GET_HW_VERSION		RGA_IOR(0x2, struct rga_hw_versions_t)
#define RGA_IOC_IMPORT_BUFFER		RGA_IOWR(0x3, struct rga_buffer_pool)
#define RGA_IOC_RELEASE_BUFFER		RGA_IOW(0x4, struct rga_buffer_pool)
#define RGA_IOC_REQUEST_CREATE		RGA_IOR(0x5, __u32)
#define RGA_IOC_REQUEST_SUBMIT		RGA_IOWR(0x6, struct rga_user_request)
#define RGA_IOC_REQUEST_CONFIG		RGA_IOWR(0x7, struct rga_user_request)
#define RGA_IOC_REQUEST_CANCEL		RGA_IOWR(0x8, __u32)
#define RGA_IMG_INFO_ABI_SIZE			56
#define RGA_EXTERNAL_BUFFER_ABI_SIZE		288
#define RGA_BUFFER_POOL_ABI_SIZE		16
#define RGA_USER_REQUEST_ABI_SIZE		152
#define RGA_REQ_ABI_SIZE			504
#define RGA_VERSION_ABI_SIZE			28
#define RGA_HW_VERSIONS_ABI_SIZE		144

static_assert(sizeof(struct rga_version_t) == RGA_VERSION_ABI_SIZE);

static_assert(sizeof(struct rga_hw_versions_t) ==
	      RGA_HW_VERSIONS_ABI_SIZE);

static_assert(offsetof(struct rga_hw_versions_t, size) == 140);

static_assert(sizeof(struct rga_img_info_t) == RGA_IMG_INFO_ABI_SIZE);

static_assert(offsetof(struct rga_img_info_t, compact_mode) == 48);

static_assert(sizeof(struct rga_external_buffer) ==
	      RGA_EXTERNAL_BUFFER_ABI_SIZE);

static_assert(offsetof(struct rga_external_buffer, memory_parm) == 16);

static_assert(sizeof(struct rga_buffer_pool) == RGA_BUFFER_POOL_ABI_SIZE);

static_assert(sizeof(struct rga_user_request) == RGA_USER_REQUEST_ABI_SIZE);

static_assert(offsetof(struct rga_user_request, release_fence_fd) == 20);

static_assert(offsetof(struct rga_user_request, acquire_fence_fd) == 28);

static_assert(sizeof(struct rga_req) == RGA_REQ_ABI_SIZE);

static_assert(offsetof(struct rga_req, src) == 8);

static_assert(offsetof(struct rga_req, mmu_info) == 280);

static_assert(offsetof(struct rga_req, in_fence_fd) == 348);

static_assert(offsetof(struct rga_req, out_fence_fd) == 356);

static_assert(offsetof(struct rga_req, handle_flag) == 360);

static_assert(_IOC_NR(RGA_IOC_GET_DRVIER_VERSION) == 0x1);

static_assert(_IOC_SIZE(RGA_IOC_GET_DRVIER_VERSION) ==
	      sizeof(struct rga_version_t));

static_assert(_IOC_NR(RGA_IOC_GET_HW_VERSION) == 0x2);

static_assert(_IOC_SIZE(RGA_IOC_GET_HW_VERSION) ==
	      sizeof(struct rga_hw_versions_t));

static_assert(_IOC_NR(RGA_IOC_IMPORT_BUFFER) == 0x3);

static_assert(_IOC_SIZE(RGA_IOC_IMPORT_BUFFER) ==
	      sizeof(struct rga_buffer_pool));

static_assert(_IOC_NR(RGA_IOC_RELEASE_BUFFER) == 0x4);

static_assert(_IOC_SIZE(RGA_IOC_RELEASE_BUFFER) ==
	      sizeof(struct rga_buffer_pool));

static_assert(_IOC_NR(RGA_IOC_REQUEST_CREATE) == 0x5);

static_assert(_IOC_SIZE(RGA_IOC_REQUEST_CREATE) == sizeof(__u32));

static_assert(_IOC_NR(RGA_IOC_REQUEST_SUBMIT) == 0x6);

static_assert(_IOC_SIZE(RGA_IOC_REQUEST_SUBMIT) ==
	      sizeof(struct rga_user_request));

static_assert(_IOC_NR(RGA_IOC_REQUEST_CONFIG) == 0x7);

static_assert(_IOC_SIZE(RGA_IOC_REQUEST_CONFIG) ==
	      sizeof(struct rga_user_request));

static_assert(_IOC_NR(RGA_IOC_REQUEST_CANCEL) == 0x8);

static_assert(_IOC_SIZE(RGA_IOC_REQUEST_CANCEL) == sizeof(__u32));

static_assert(RGA_BLIT_SYNC == 0x5017);

static_assert(RGA_BLIT_ASYNC == 0x5018);

static_assert(RGA_FLUSH == 0x5019);

static_assert(RGA_GET_RESULT == 0x501a);

static_assert(RGA_GET_VERSION == 0x501b);

static_assert(RGA_CACHE_FLUSH == 0x501c);

static_assert(RGA2_FLUSH == 0x6019);

static_assert(RGA2_GET_RESULT == 0x601a);

static_assert(RGA2_GET_VERSION == 0x601b);

static_assert(RGA_IMPORT_DMA == 0x601d);

static_assert(RGA_RELEASE_DMA == 0x601e);

#endif /* __RGA_UAPI_H__ */
