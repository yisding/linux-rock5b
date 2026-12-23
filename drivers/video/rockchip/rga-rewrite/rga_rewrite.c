// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal Rockchip RGA compatibility rewrite.
 *
 * The driver owns /dev/rga and preserves the userspace ioctl surface used by
 * librga.  Buffer import/release, request lifetime, prepared job resource
 * ownership, and the first RK3588 RGA2/RGA3 execution paths are implemented.
 *
 * Provenance: an independent implementation written against the Rockchip BSP
 * driver as a behavioural reference. No BSP source is compiled, adapted, or
 * copied here; register offsets, bit positions and table contents are
 * functional facts about the silicon, and the comments that depend on a BSP
 * contract name the file and function they were derived from. This is not a
 * Chinese-wall reimplementation and does not claim to be.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cache.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-buf.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/idr.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/interrupt.h>
#include <linux/iova.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
#include <linux/mman.h>
#include <kunit/test.h>
#include <kunit/test-bug.h>
#endif
#include <linux/list.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/refcount.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/stddef.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <soc/rockchip/rockchip_iommu.h>

#ifndef kzalloc_obj
#define kzalloc_obj(obj, flags)	kzalloc(sizeof(obj), flags)
#endif

#define RK_RGA_REWRITE_VERSION		"rk3588-rga-rewrite-0.1"
#define RK_RGA2_CMD_REG_COUNT		32
#define RK_RGA3_CMD_REG_COUNT		48
#define RK_RGA_JOB_TIMEOUT_MS		1000
#define RK_RGA_RESET_TIMEOUT_US		1000
#define RK_RGA_IOMMU_DMA_LIMIT		(DMA_BIT_MASK(32) - SZ_512M)
#define RK_RGA_FULL_CSC_ENABLE		BIT(0)

#define RK_RGA_QUIRK_RGA3_LOGIC_CLK_ON	BIT(0)
#define RK_RGA_QUIRK_RGA2_DISABLE_AUTO_RST	BIT(1)
#define RK_RGA_QUIRK_SHARED_IOMMU_IRQ	BIT(2)

#define RK_RGA2_SYS_CTRL	0x000
#define RK_RGA2_CMD_CTRL	0x004
#define RK_RGA2_CMD_BASE	0x008
#define RK_RGA2_STATUS1		0x00c
#define RK_RGA2_INT		0x010
#define RK_RGA2_STATUS2		0x01c
#define RK_RGA2_WORK_CNT	0x020
#define RK_RGA2_INTR_STATUS2	0x024
#define RK_RGA2_VERSION_NUM	0x028
#define RK_RGA2_MIN_REG_SIZE	0x090

#define RK_RGA2_VERSION_MAJOR	GENMASK(31, 24)
#define RK_RGA2_VERSION_MINOR	GENMASK(23, 20)

#define RK_RGA2_SYS_CTRL_AUTO_RST		BIT(5)
#define RK_RGA2_SYS_CTRL_CCLK_SRESET		BIT(4)
#define RK_RGA2_SYS_CTRL_ACLK_SRESET		BIT(3)
#define RK_RGA2_SYS_CTRL_RST_PROTECT		BIT(6)
#define RK_RGA2_SYS_CTRL_AUTO_CKG		BIT(2)
#define RK_RGA2_SYS_CTRL_CMD_MODE		BIT(1)
#define RK_RGA2_SYS_CTRL_CMD_OP_ST		BIT(0)
#define RK_RGA2_CMD_CTRL_CMD_LINE_ST		BIT(0)
#define RK_RGA2_INT_CONFIG_ERR_CLEAR		BIT(27)
#define RK_RGA2_INT_CONFIG_ERR_EN		BIT(26)
#define RK_RGA2_INT_CONFIG_ERR			BIT(25)
#define RK_RGA2_INT_FBCIN_DEC_ERROR_CLEAR	BIT(24)
#define RK_RGA2_INT_FBCIN_DEC_ERROR_EN		BIT(23)
#define RK_RGA2_INT_FBCIN_DEC_ERROR		BIT(22)
#define RK_RGA2_INT_SCL_ERROR_CLEAR		BIT(19)
#define RK_RGA2_INT_SCL_ERROR_EN		BIT(18)
#define RK_RGA2_INT_SCL_ERROR_INTR		BIT(17)
#define RK_RGA2_INT_LINE_WR_CLEAR		BIT(16)
#define RK_RGA2_INT_LINE_RD_CLEAR		BIT(15)
#define RK_RGA2_INT_LINE_WR_EN			BIT(14)
#define RK_RGA2_INT_LINE_RD_EN			BIT(13)
#define RK_RGA2_INT_WRITE_CNT_FLAG		BIT(12)
#define RK_RGA2_INT_READ_CNT_FLAG		BIT(11)
#define RK_RGA2_INT_ALL_CMD_DONE_INT_EN		BIT(10)
#define RK_RGA2_INT_MMU_INT_EN			BIT(9)
#define RK_RGA2_INT_ERROR_INT_EN		BIT(8)
#define RK_RGA2_INT_NOW_CMD_DONE_INT_CLEAR	BIT(7)
#define RK_RGA2_INT_ALL_CMD_DONE_INT_CLEAR	BIT(6)
#define RK_RGA2_INT_MMU_INT_CLEAR		BIT(5)
#define RK_RGA2_INT_ERROR_INT_CLEAR		BIT(4)
#define RK_RGA2_INT_CUR_CMD_DONE_INT_FLAG	BIT(3)
#define RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG	BIT(2)
#define RK_RGA2_INT_MMU_INT_FLAG		BIT(1)
#define RK_RGA2_INT_ERROR_INT_FLAG		BIT(0)
#define RK_RGA2_INT_DONE_MASK \
	(RK_RGA2_INT_CUR_CMD_DONE_INT_FLAG | RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG)
#define RK_RGA2_INT_ERROR_MASK \
	(RK_RGA2_INT_MMU_INT_FLAG | RK_RGA2_INT_ERROR_INT_FLAG | \
	 RK_RGA2_INT_SCL_ERROR_INTR | RK_RGA2_INT_FBCIN_DEC_ERROR | \
	 RK_RGA2_INT_CONFIG_ERR)
#define RK_RGA2_INT_LINE_MASK \
	(RK_RGA2_INT_READ_CNT_FLAG | RK_RGA2_INT_WRITE_CNT_FLAG)
#define RK_RGA2_INT_CLEAR_MASK \
	(RK_RGA2_INT_MMU_INT_CLEAR | RK_RGA2_INT_ERROR_INT_CLEAR | \
	 RK_RGA2_INT_SCL_ERROR_CLEAR | RK_RGA2_INT_FBCIN_DEC_ERROR_CLEAR | \
	 RK_RGA2_INT_CONFIG_ERR_CLEAR | \
	 RK_RGA2_INT_ALL_CMD_DONE_INT_CLEAR | \
	 RK_RGA2_INT_NOW_CMD_DONE_INT_CLEAR | RK_RGA2_INT_LINE_RD_CLEAR | \
	 RK_RGA2_INT_LINE_WR_CLEAR)
#define RK_RGA2_INT_ENABLE_MASK \
	(RK_RGA2_INT_MMU_INT_EN | RK_RGA2_INT_ERROR_INT_EN | \
	 RK_RGA2_INT_SCL_ERROR_EN | RK_RGA2_INT_FBCIN_DEC_ERROR_EN | \
	 RK_RGA2_INT_CONFIG_ERR_EN | \
	 RK_RGA2_INT_ALL_CMD_DONE_INT_EN)
#define RK_RGA2_STATUS2_RPP_ERROR		BIT(0)
#define RK_RGA2_STATUS2_BUS_ERROR		BIT(1)
#define RK_RGA2_PARSE_SRC_DST_RECT_NOT_EQUAL	BIT(0)
#define RK_RGA2_PARSE_SRC1_HORI_BND_ERR		BIT(1)
#define RK_RGA2_PARSE_SRC1_VERT_BND_ERR		BIT(2)
#define RK_RGA2_PARSE_SRC1_ODD_VIOLATION	BIT(3)
#define RK_RGA2_PARSE_KNOWN_MASK \
	(RK_RGA2_PARSE_SRC_DST_RECT_NOT_EQUAL | \
	 RK_RGA2_PARSE_SRC1_HORI_BND_ERR | \
	 RK_RGA2_PARSE_SRC1_VERT_BND_ERR | \
	 RK_RGA2_PARSE_SRC1_ODD_VIOLATION)
#define RK_RGA2_READ_LINE_CNT			0x030
#define RK_RGA2_WRITE_LINE_CNT			0x034
#define RK_RGA2_SYS_CTRL_HOLD_MODE_EN		BIT(9)
#define RK_RGA2_LINE_RD_THRESHOLD		GENMASK(12, 0)
#define RK_RGA2_LINE_WR_START			GENMASK(12, 0)
#define RK_RGA2_LINE_WR_STEP			GENMASK(28, 16)

#define RK_RGA2_MODE_CTRL_OFFSET		0x000
#define RK_RGA2_SRC_INFO_OFFSET		0x004
#define RK_RGA2_SRC_BASE0_OFFSET		0x008
#define RK_RGA2_SRC_BASE1_OFFSET		0x00c
#define RK_RGA2_SRC_BASE2_OFFSET		0x010
#define RK_RGA2_SRC_BASE3_OFFSET		0x014
#define RK_RGA2_SRC_VIR_INFO_OFFSET		0x018
#define RK_RGA2_SRC_ACT_INFO_OFFSET		0x01c
#define RK_RGA2_SRC_X_FACTOR_OFFSET		0x020
#define RK_RGA2_SRC_Y_FACTOR_OFFSET		0x024
#define RK_RGA2_SRC_BG_COLOR_OFFSET		0x028
#define RK_RGA2_GAUSS_COE_OFFSET		0x028
#define RK_RGA2_SRC_FG_COLOR_OFFSET		0x02c
#define RK_RGA2_SRC_TR_COLOR0_OFFSET		0x030
#define RK_RGA2_CF_GR_A_OFFSET			0x030
#define RK_RGA2_SRC_TR_COLOR1_OFFSET		0x034
#define RK_RGA2_CF_GR_B_OFFSET			0x034
#define RK_RGA2_DST_INFO_OFFSET		0x038
#define RK_RGA2_DST_BASE0_OFFSET		0x03c
#define RK_RGA2_DST_BASE1_OFFSET		0x040
#define RK_RGA2_DST_BASE2_OFFSET		0x044
#define RK_RGA2_DST_VIR_INFO_OFFSET		0x048
#define RK_RGA2_DST_ACT_INFO_OFFSET		0x04c
#define RK_RGA2_ALPHA_CTRL0_OFFSET		0x050
#define RK_RGA2_ALPHA_CTRL1_OFFSET		0x054
#define RK_RGA2_FADING_CTRL_OFFSET		0x058
#define RK_RGA2_PAT_CON_OFFSET			0x05c
#define RK_RGA2_ROP_CTRL0_OFFSET		0x060
#define RK_RGA2_ROP_CTRL1_OFFSET		0x064
#define RK_RGA2_CF_GR_G_OFFSET			0x060
#define RK_RGA2_CF_GR_R_OFFSET			0x064
#define RK_RGA2_DST_Y4MAP_LUT0_OFFSET		0x060
#define RK_RGA2_DST_Y4MAP_LUT1_OFFSET		0x064
#define RK_RGA2_DST_QUANTIZE_SCALE_OFFSET	0x060
#define RK_RGA2_DST_QUANTIZE_OFFSET_OFFSET	0x064
#define RK_RGA2_MASK_BASE_OFFSET		0x068
#define RK_RGA2_MMU_CTRL1_OFFSET		0x06c
#define RK_RGA2_MMU_SRC_BASE_OFFSET		0x070
#define RK_RGA2_MMU_SRC1_BASE_OFFSET		0x074
#define RK_RGA2_MMU_DST_BASE_OFFSET		0x078
#define RK_RGA2_MMU_ELS_BASE_OFFSET		0x07c
#define RK_RGA2_DST_CSC_00_OFFSET		0x060
#define RK_RGA2_DST_CSC_01_OFFSET		0x064
#define RK_RGA2_DST_CSC_02_OFFSET		0x068
#define RK_RGA2_DST_CSC_OFF0_OFFSET		0x06c
#define RK_RGA2_DST_CSC_10_OFFSET		0x070
#define RK_RGA2_DST_CSC_11_OFFSET		0x074
#define RK_RGA2_DST_CSC_12_OFFSET		0x078
#define RK_RGA2_DST_CSC_OFF1_OFFSET		0x07c
#define RK_RGA2_DST_CSC_20_OFFSET		0x080
#define RK_RGA2_DST_CSC_21_OFFSET		0x084
#define RK_RGA2_DST_CSC_22_OFFSET		0x088
#define RK_RGA2_DST_CSC_OFF2_OFFSET		0x08c

#define RK_RGA2_MODE_RENDER_MODE		GENMASK(2, 0)
#define RK_RGA2_MODE_BITBLT_MODE		BIT(3)
#define RK_RGA2_MODE_COLOR_FILL_MODE		BIT(4)
#define RK_RGA2_MODE_ALPHA_ZERO_KEY		BIT(5)
#define RK_RGA2_MODE_INTR_CF_E			BIT(7)
#define RK_RGA2_MODE_OSD_EN			BIT(8)
#define RK_RGA2_MODE_MOSAIC_EN			BIT(9)
#define RK_RGA2_MODE_SRC_GAUSS_EN		BIT(17)
#define RK_RGA2_MOSAIC_MODE_OFFSET		0x030
#define RK_RGA2_HW_RENDER_UPDATE_PALETTE	3

#define RK_RGA2_OSD_CTRL0_OFFSET		0x020
#define RK_RGA2_OSD_CTRL1_OFFSET		0x024
#define RK_RGA2_OSD_COLOR0_OFFSET		0x028
#define RK_RGA2_OSD_COLOR1_OFFSET		0x02c
#define RK_RGA2_OSD_LAST_FLAGS0_OFFSET		0x030
#define RK_RGA2_OSD_LAST_FLAGS1_OFFSET		0x034
#define RK_RGA2_OSD_INVERSION_CAL0_OFFSET	0x060
#define RK_RGA2_OSD_INVERSION_CAL1_OFFSET	0x064

#define RK_RGA2_OSD_CTRL0_MODE			GENMASK(1, 0)
#define RK_RGA2_OSD_CTRL0_DIRECTION		BIT(2)
#define RK_RGA2_OSD_CTRL0_WIDTH_MODE		BIT(3)
#define RK_RGA2_OSD_CTRL0_BLOCK_COUNT		GENMASK(8, 4)
#define RK_RGA2_OSD_CTRL0_FLAGS_INDEX		GENMASK(19, 10)
#define RK_RGA2_OSD_CTRL0_FIX_WIDTH		GENMASK(29, 20)

#define RK_RGA2_OSD_CTRL1_COLOR_MODE		BIT(0)
#define RK_RGA2_OSD_CTRL1_FLAGS_MODE		BIT(1)
#define RK_RGA2_OSD_CTRL1_DEFAULT_COLOR		BIT(2)
#define RK_RGA2_OSD_CTRL1_INVERT_MODE		BIT(3)
#define RK_RGA2_OSD_CTRL1_THRESH		GENMASK(11, 4)
#define RK_RGA2_OSD_CTRL1_INVERT_A		BIT(12)
#define RK_RGA2_OSD_CTRL1_INVERT_Y		BIT(13)
#define RK_RGA2_OSD_CTRL1_INVERT_C		BIT(14)
#define RK_RGA2_OSD_CTRL1_UNFIX_INDEX		GENMASK(19, 16)

#define RK_RGA2_SRC_FORMAT			GENMASK(3, 0)
#define RK_RGA2_SRC_RB_SWAP			BIT(4)
#define RK_RGA2_SRC_ALPHA_SWAP			BIT(5)
#define RK_RGA2_SRC_UV_SWAP			BIT(6)
#define RK_RGA2_SRC_CP_ENDIAN			BIT(7)
#define RK_RGA2_SRC_CSC_MODE			GENMASK(9, 8)
#define RK_RGA2_SRC_ROT_MODE			GENMASK(11, 10)
#define RK_RGA2_SRC_MIR_MODE			GENMASK(13, 12)
#define RK_RGA2_SRC_HSCL_MODE			GENMASK(15, 14)
#define RK_RGA2_SRC_VSCL_MODE			GENMASK(17, 16)
#define RK_RGA2_SRC_TRANS_MODE			BIT(18)
#define RK_RGA2_SRC_TRANS_ENABLE		GENMASK(22, 19)
#define RK_RGA2_SRC_SCL_FILTER			GENMASK(25, 24)
#define RK_RGA2_SRC_VSP_MODE_SEL		BIT(26)
#define RK_RGA2_SRC_YUV10_EN			BIT(27)
#define RK_RGA2_SRC_YUV10_ROUND_EN		BIT(28)
#define RK_RGA2_SRC_VSD_MODE_SEL		BIT(29)
#define RK_RGA2_SRC_HSP_MODE_SEL		BIT(30)
#define RK_RGA2_SRC_HSD_MODE_SEL		BIT(31)

#define RK_RGA2_DST_FORMAT			GENMASK(3, 0)
#define RK_RGA2_DST_RB_SWAP			BIT(4)
#define RK_RGA2_DST_ALPHA_SWAP			BIT(5)
#define RK_RGA2_DST_UV_SWAP			BIT(6)
#define RK_RGA2_DST_SRC1_FORMAT		GENMASK(9, 7)
#define RK_RGA2_DST_SRC1_RB_SWAP		BIT(10)
#define RK_RGA2_DST_SRC1_ALPHA_SWAP		BIT(11)
#define RK_RGA2_DST_DITHER_UP_EN		BIT(12)
#define RK_RGA2_DST_DITHER_DOWN_EN		BIT(13)
#define RK_RGA2_DST_DITHER_MODE		GENMASK(15, 14)
#define RK_RGA2_DST_CSC_MODE			GENMASK(17, 16)
#define RK_RGA2_DST_CSC_CLIP			BIT(18)
#define RK_RGA2_DST_FULL_CSC_EN		BIT(19)
#define RK_RGA2_DST_YUV400_EN			BIT(24)
#define RK_RGA2_DST_Y4_EN			BIT(25)
#define RK_RGA2_DST_NN_QUANTIZE_EN		BIT(26)
#define RK_RGA2_DST_SRC1_A1555_ALPHA_EN	BIT(28)

#define RK_RGA2_ALPHA_ROP_0			BIT(0)
#define RK_RGA2_ALPHA_ROP_SEL			BIT(1)
#define RK_RGA2_ALPHA_ROP_MODE			GENMASK(3, 2)
#define RK_RGA2_ALPHA_SRC_GLOBAL		GENMASK(11, 4)
#define RK_RGA2_ALPHA_DST_GLOBAL		GENMASK(19, 12)
#define RK_RGA2_ALPHA_ROP_ENDIAN		BIT(20)

#define RK_RGA2_ALPHA_CTRL1_DST_COLOR_M0	BIT(0)
#define RK_RGA2_ALPHA_CTRL1_SRC_COLOR_M0	BIT(1)
#define RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M0	GENMASK(4, 2)
#define RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M0	GENMASK(7, 5)
#define RK_RGA2_ALPHA_CTRL1_DST_ALPHA_CAL_M0	BIT(8)
#define RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_CAL_M0	BIT(9)
#define RK_RGA2_ALPHA_CTRL1_DST_BLEND_M0	GENMASK(11, 10)
#define RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M0	GENMASK(13, 12)
#define RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M0	BIT(14)
#define RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M0	BIT(15)
#define RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M1	GENMASK(18, 16)
#define RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M1	GENMASK(21, 19)
#define RK_RGA2_ALPHA_CTRL1_DST_ALPHA_CAL_M1	BIT(22)
#define RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_CAL_M1	BIT(23)
#define RK_RGA2_ALPHA_CTRL1_DST_BLEND_M1	GENMASK(25, 24)
#define RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M1	GENMASK(27, 26)
#define RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M1	BIT(28)
#define RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M1	BIT(29)

#define RK_RGA2_GAUSS_COE0			GENMASK(5, 0)
#define RK_RGA2_GAUSS_COE1			GENMASK(13, 8)
#define RK_RGA2_GAUSS_COE2			GENMASK(23, 16)

#define RK_RGA2_NN_QUANTIZE_MASK		GENMASK(9, 0)

#define RK_RGA2_ALPHA_FLAG_ENABLE		BIT(0)
#define RK_RGA2_ALPHA_FLAG_PD_ENABLE		BIT(3)
#define RK_RGA2_ALPHA_FLAG_CAL_MODE		BIT(4)
#define RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN	BIT(5)
#define RK_RGA2_ALPHA_FLAG_REAL_COLOR		BIT(9)

#define RK_RGA2_ALPHA_STRAIGHT			0
#define RK_RGA2_ALPHA_GLOBAL			0
#define RK_RGA2_ALPHA_PER_PIXEL		1
#define RK_RGA2_ALPHA_ZERO			0
#define RK_RGA2_ALPHA_ONE			1
#define RK_RGA2_ALPHA_OPPOSITE_INVERSE		3
#define RK_RGA2_ALPHA_PRE_MULTIPLIED		0
#define RK_RGA2_ALPHA_NO_PRE_MULTIPLIED	1

#define RK_RGA_ROP_AND				0x88
#define RK_RGA_ROP_OR				0xee
#define RK_RGA_ROP_NOT_DST			0x55
#define RK_RGA_ROP_NOT_SRC			0x33
#define RK_RGA_ROP_XOR				0xf6
#define RK_RGA_ROP_NOT_XOR			0xf9

#define RK_RGA2_SCALE_BYPASS			0
#define RK_RGA2_SCALE_DOWN			1
#define RK_RGA2_SCALE_UP			2
#define RK_RGA2_SCALE_FORCE_TILE		3
/* BSP RGA2_VSP_BICUBIC_LIMIT: vertical scale-up bicubic line-buffer width. */
#define RK_RGA2_VSP_BICUBIC_LIMIT		1996
#define RK_RGA2_BILINEAR_PREC			12
#define RK_RGA2_INTERP_DEFAULT			0
#define RK_RGA2_INTERP_LINEAR			1
#define RK_RGA2_INTERP_BICUBIC			2
#define RK_RGA2_INTERP_AVERAGE			3
/*
 * RK3588 RGA2E envelope (BSP rga_hw_config.c rga2e_data): 2x2 minimum active
 * window on every channel, 4096x4096 maximum written window, and a per-axis
 * scale range of 1/16x..16x (max_upscale_factor = max_downscale_factor = 4).
 */
#define RK_RGA2_MIN_ACT_SIZE			2
#define RK_RGA2_OUTPUT_MAX_SIZE			4096
#define RK_RGA2_SCALE_SHIFT			4

#define RK_RGA3_SYS_CTRL	0x000
#define RK_RGA3_CMD_CTRL	0x004
#define RK_RGA3_CMD_ADDR	0x008
#define RK_RGA3_VERSION_NUM	0x018
#define RK_RGA3_INT_EN		0x020
#define RK_RGA3_INT_RAW		0x024
#define RK_RGA3_INT_CLR		0x02c
#define RK_RGA3_RO_SRST		0x030
#define RK_RGA3_STATUS0		0x034
#define RK_RGA3_CMD_STATE	0x040
#define RK_RGA3_MIN_REG_SIZE	0x044

#define RK_RGA3_VERSION_MAJOR	GENMASK(31, 28)
#define RK_RGA3_VERSION_MINOR	GENMASK(27, 20)
#define RK_RGA_VERSION_REVISION	GENMASK(19, 0)

#define RK_RGA3_SYS_CTRL_CCLK_SRESET	BIT(4)
#define RK_RGA3_SYS_CTRL_ACLK_SRESET	BIT(3)
#define RK_RGA3_SYS_CTRL_RGA_LGC_CLK_ON	BIT(2)
#define RK_RGA3_SYS_CTRL_CMD_MODE	BIT(1)
#define RK_RGA3_RO_SRST_RST_DONE	GENMASK(5, 0)
#define RK_RGA3_CMD_CTRL_LINE_START	BIT(0)
#define RK_RGA3_INT_WIN1_VOR_FIFO_REN_ERR	BIT(29)
#define RK_RGA3_INT_WIN1_VOR_FIFO_WEN_ERR	BIT(28)
#define RK_RGA3_INT_WIN1_HOR_FIFO_REN_ERR	BIT(27)
#define RK_RGA3_INT_WIN1_HOR_FIFO_WEN_ERR	BIT(26)
#define RK_RGA3_INT_WIN1_IN_FIFO_REB_ERR	BIT(25)
#define RK_RGA3_INT_WIN1_IN_FIFO_WEN_ERR	BIT(24)
#define RK_RGA3_INT_WIN0_VOR_FIFO_REN_ERR	BIT(21)
#define RK_RGA3_INT_WIN0_VOR_FIFO_WEN_ERR	BIT(20)
#define RK_RGA3_INT_WIN0_HOR_FIFO_REN_ERR	BIT(19)
#define RK_RGA3_INT_WIN0_HOR_FIFO_WEN_ERR	BIT(18)
#define RK_RGA3_INT_WIN0_IN_FIFO_REB_ERR	BIT(17)
#define RK_RGA3_INT_WIN0_IN_FIFO_WEN_ERR	BIT(16)
#define RK_RGA3_INT_RGA_MI_WR_BUS_ERR		BIT(15)
#define RK_RGA3_INT_RGA_MI_WR_IN_HERR		BIT(14)
#define RK_RGA3_INT_WIN1_V_ERR			BIT(11)
#define RK_RGA3_INT_WIN1_H_ERR			BIT(10)
#define RK_RGA3_INT_WIN1_FBCD_DEC_ERR		BIT(9)
#define RK_RGA3_INT_WIN1_RD_FRM_END		BIT(8)
#define RK_RGA3_INT_WIN0_V_ERR			BIT(7)
#define RK_RGA3_INT_WIN0_H_ERR			BIT(6)
#define RK_RGA3_INT_WIN0_FBCD_DEC_ERR		BIT(5)
#define RK_RGA3_INT_WIN0_RD_FRM_END		BIT(4)
#define RK_RGA3_INT_CMD_LINE_FINISH		BIT(3)
#define RK_RGA3_INT_RGA_MI_RD_BUS_ERR		BIT(2)
#define RK_RGA3_INT_RGA_MMU_INTR		BIT(1)
#define RK_RGA3_INT_FRM_DONE			BIT(0)
#define RK_RGA3_INT_DONE_MASK \
	(RK_RGA3_INT_FRM_DONE | RK_RGA3_INT_CMD_LINE_FINISH)
#define RK_RGA3_INT_ERROR_MASK \
	(RK_RGA3_INT_RGA_MMU_INTR | RK_RGA3_INT_RGA_MI_RD_BUS_ERR | \
	 RK_RGA3_INT_WIN0_FBCD_DEC_ERR | RK_RGA3_INT_WIN0_H_ERR | \
	 RK_RGA3_INT_WIN0_V_ERR | RK_RGA3_INT_WIN1_FBCD_DEC_ERR | \
	 RK_RGA3_INT_WIN1_H_ERR | RK_RGA3_INT_WIN1_V_ERR | \
	 RK_RGA3_INT_RGA_MI_WR_IN_HERR | RK_RGA3_INT_RGA_MI_WR_BUS_ERR | \
	 RK_RGA3_INT_WIN0_IN_FIFO_WEN_ERR | \
	 RK_RGA3_INT_WIN0_IN_FIFO_REB_ERR | \
	 RK_RGA3_INT_WIN0_HOR_FIFO_WEN_ERR | \
	 RK_RGA3_INT_WIN0_HOR_FIFO_REN_ERR | \
	 RK_RGA3_INT_WIN0_VOR_FIFO_WEN_ERR | \
	 RK_RGA3_INT_WIN0_VOR_FIFO_REN_ERR | \
	 RK_RGA3_INT_WIN1_IN_FIFO_WEN_ERR | \
	 RK_RGA3_INT_WIN1_IN_FIFO_REB_ERR | \
	 RK_RGA3_INT_WIN1_HOR_FIFO_WEN_ERR | \
	 RK_RGA3_INT_WIN1_HOR_FIFO_REN_ERR | \
	 RK_RGA3_INT_WIN1_VOR_FIFO_WEN_ERR | \
	 RK_RGA3_INT_WIN1_VOR_FIFO_REN_ERR)

#define RK_RGA3_WIN0_RD_CTRL_OFFSET		0x000
#define RK_RGA3_WIN0_Y_BASE_OFFSET		0x010
#define RK_RGA3_WIN0_U_BASE_OFFSET		0x014
#define RK_RGA3_WIN0_V_BASE_OFFSET		0x018
#define RK_RGA3_WIN0_VIR_STRIDE_OFFSET		0x01c
#define RK_RGA3_WIN0_SRC_SIZE_OFFSET		0x024
#define RK_RGA3_WIN0_ACT_OFF_OFFSET		0x028
#define RK_RGA3_WIN0_ACT_SIZE_OFFSET		0x02c
#define RK_RGA3_WIN0_DST_SIZE_OFFSET		0x030
#define RK_RGA3_WIN0_SCL_FAC_OFFSET		0x034
#define RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET	0x038
#define RK_RGA3_WIN1_RD_CTRL_OFFSET		0x040
#define RK_RGA3_WIN1_Y_BASE_OFFSET		0x050
#define RK_RGA3_WIN1_U_BASE_OFFSET		0x054
#define RK_RGA3_WIN1_V_BASE_OFFSET		0x058
#define RK_RGA3_WIN1_VIR_STRIDE_OFFSET		0x05c
#define RK_RGA3_WIN1_SRC_SIZE_OFFSET		0x064
#define RK_RGA3_WIN1_ACT_OFF_OFFSET		0x068
#define RK_RGA3_WIN1_ACT_SIZE_OFFSET		0x06c
#define RK_RGA3_WIN1_DST_SIZE_OFFSET		0x070
#define RK_RGA3_WIN1_SCL_FAC_OFFSET		0x074
#define RK_RGA3_WIN1_UV_VIR_STRIDE_OFFSET	0x078
#define RK_RGA3_OVLP_CTRL_OFFSET		0x080
#define RK_RGA3_OVLP_OFF_OFFSET			0x084
#define RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET		0x088
#define RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET		0x08c
#define RK_RGA3_OVLP_TOP_CTRL_OFFSET		0x090
#define RK_RGA3_OVLP_BOT_CTRL_OFFSET		0x094
#define RK_RGA3_OVLP_TOP_ALPHA_OFFSET		0x098
#define RK_RGA3_OVLP_BOT_ALPHA_OFFSET		0x09c
#define RK_RGA3_WR_CTRL_OFFSET			0x0a0
#define RK_RGA3_WR_FBCE_CTRL_OFFSET		0x0a4
#define RK_RGA3_WR_VIR_STRIDE_OFFSET		0x0a8
#define RK_RGA3_WR_PL_VIR_STRIDE_OFFSET		0x0ac
#define RK_RGA3_WR_Y_BASE_OFFSET		0x0b0
#define RK_RGA3_WR_U_BASE_OFFSET		0x0b4
#define RK_RGA3_WR_V_BASE_OFFSET		0x0b8

#define RK_RGA3_WIN0_ENABLE			BIT(0)
#define RK_RGA3_WIN0_RD_MODE			GENMASK(2, 1)
#define RK_RGA3_WIN0_PIC_FORMAT			GENMASK(7, 4)
#define RK_RGA3_WIN0_RD_FORMAT			GENMASK(9, 8)
#define RK_RGA3_WIN0_YUV10_COMPACT		BIT(10)
#define RK_RGA3_WIN0_ENDIAN_MODE		BIT(11)
#define RK_RGA3_WIN0_PIX_SWAP			BIT(12)
#define RK_RGA3_WIN0_YC_SWAP			BIT(13)
#define RK_RGA3_WIN0_ROT			BIT(16)
#define RK_RGA3_WIN0_XMIRROR			BIT(17)
#define RK_RGA3_WIN0_YMIRROR			BIT(18)
#define RK_RGA3_WIN0_HOR_BY			BIT(20)
#define RK_RGA3_WIN0_HOR_UP			BIT(21)
#define RK_RGA3_WIN0_VER_BY			BIT(22)
#define RK_RGA3_WIN0_VER_UP			BIT(23)
#define RK_RGA3_WIN0_Y2R_EN			BIT(24)
#define RK_RGA3_WIN0_R2Y_EN			BIT(25)
#define RK_RGA3_WIN0_CSC_MODE			GENMASK(27, 26)

#define RK_RGA3_OVLP_MODE			GENMASK(1, 0)
#define RK_RGA3_OVLP_FIELD			BIT(2)
#define RK_RGA3_OVLP_TOP_ALPHA_EN		BIT(4)
#define RK_RGA3_OVLP_TOP_KEY_EN		GENMASK(19, 5)

#define RK_RGA3_ALPHA_COLOR_MODE		BIT(0)
#define RK_RGA3_ALPHA_MODE			BIT(1)
#define RK_RGA3_ALPHA_BLEND_MODE		GENMASK(3, 2)
#define RK_RGA3_ALPHA_CAL_MODE			BIT(4)
#define RK_RGA3_ALPHA_FACTOR			GENMASK(7, 5)
#define RK_RGA3_ALPHA_GLOBAL			GENMASK(23, 16)

#define RK_RGA3_ALPHA_GLOBAL_BLEND		0
#define RK_RGA3_ALPHA_PER_PIXEL			1
#define RK_RGA3_ALPHA_PER_PIXEL_GLOBAL		2
#define RK_RGA3_ALPHA_SATURATION		0
#define RK_RGA3_ALPHA_NO_SATURATION		1
#define RK_RGA3_ALPHA_PRE_MULTIPLIED		0
#define RK_RGA3_ALPHA_NO_PRE_MULTIPLIED		1
#define RK_RGA3_ALPHA_STRAIGHT			0
#define RK_RGA3_ALPHA_ZERO			0
#define RK_RGA3_ALPHA_ONE			1
#define RK_RGA3_ALPHA_OPPOSITE			2
#define RK_RGA3_ALPHA_OPPOSITE_INVERSE		3
#define RK_RGA3_ALPHA_SUPPORTED_FLAGS \
	(BIT(0) | BIT(3) | BIT(4) | BIT(9))

#define RK_RGA3_ROT_BIT_ROT_90			BIT(0)
#define RK_RGA3_ROT_BIT_X_MIRROR		BIT(1)
#define RK_RGA3_ROT_BIT_Y_MIRROR		BIT(2)

#define RK_RGA3_WR_MODE				GENMASK(1, 0)
#define RK_RGA3_WR_FBCE_SPARSE_EN		BIT(2)
#define RK_RGA3_WR_PIC_FORMAT			GENMASK(7, 4)
#define RK_RGA3_WR_FORMAT			GENMASK(9, 8)
#define RK_RGA3_WR_YUV10_COMPACT		BIT(10)
#define RK_RGA3_WR_ENDIAN_MODE			BIT(11)
#define RK_RGA3_WR_PIX_SWAP			BIT(12)
#define RK_RGA3_WR_OUTSTANDING_MAX		GENMASK(18, 13)
#define RK_RGA3_WR_YC_SWAP			BIT(20)

#define RK_RGA3_FACTOR_MAX			(2 << 15)
#define RK_RGA3_SIZE_MASK			0x1fff
#define RK_RGA3_INPUT_MAX_SIZE			8176
#define RK_RGA3_OUTPUT_MAX_SIZE			8128
/* BSP rga3_data input_range/output_range minima: {68, 2}. */
#define RK_RGA3_MIN_WIDTH			68
#define RK_RGA3_MIN_HEIGHT			2
#define RK_RGA_MAX_BYTE_STRIDE			32768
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
#define RK_RGA_SCHED_PRIORITY_MAX	6

#define RK_RGA_BACKEND_QUEUED		1
#define RK_RGA_MMU_SRC0		BIT(8)
#define RK_RGA_MMU_SRC1		BIT(9)
#define RK_RGA_MMU_DST		BIT(10)
#define RK_RGA_MMU_ELSE		BIT(11)
#define RK_RGA_RELEASE_FENCE_ABORT_ERR	(-EFAULT)

#define DRIVER_MAJOR_VERISON		1
#define DRIVER_MINOR_VERSION		3
#define DRIVER_REVISION_VERSION		11
#define DRIVER_VERSION			"1.3.11"

enum rk_rga_hw_type {
	RK_RGA_HW_RGA2 = 2,
	RK_RGA_HW_RGA3 = 3,
};

#define RK_RGA_HW_TYPE_MASK_RGA2	BIT(RK_RGA_HW_RGA2)
#define RK_RGA_HW_TYPE_MASK_RGA3	BIT(RK_RGA_HW_RGA3)
#define RK_RGA_HW_TYPE_MASK_ALL		(RK_RGA_HW_TYPE_MASK_RGA2 | \
					 RK_RGA_HW_TYPE_MASK_RGA3)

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

static u32 rk_rga2_pre_intr_read_line(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable || !intr->read_intr_en)
		return 0;

	return FIELD_PREP(RK_RGA2_LINE_RD_THRESHOLD, intr->read_threshold);
}

static u32 rk_rga2_pre_intr_write_line(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable || !intr->write_intr_en)
		return 0;

	return FIELD_PREP(RK_RGA2_LINE_WR_START, intr->write_start) |
	       FIELD_PREP(RK_RGA2_LINE_WR_STEP, intr->write_step);
}

static u32 rk_rga2_pre_intr_int_enable(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable)
		return 0;

	return FIELD_PREP(RK_RGA2_INT_LINE_RD_EN, intr->read_intr_en) |
	       FIELD_PREP(RK_RGA2_INT_LINE_WR_EN, intr->write_intr_en);
}

static u32 rk_rga2_pre_intr_sys_ctrl(const struct rga_pre_intr_info *intr)
{
	if (!intr->enable || !intr->read_hold_en)
		return 0;

	return RK_RGA2_SYS_CTRL_HOLD_MODE_EN;
}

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

static int rk_rga_task_validate_ignored_semantics(const struct rga_req *task);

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

struct rk_rga_userptr_shadow_page {
	struct page *original;
	struct page *shadow;
	/* The shadow's content when the engine got it; writable views only. */
	struct page *before;
	u32 page_index;
	size_t offset;
	size_t length;
};

struct rk_rga_userptr_shadow_layout {
	u32 head_index;
	u32 tail_index;
	size_t head_offset;
	size_t head_length;
	size_t tail_offset;
	size_t tail_length;
	bool head;
	bool tail;
	bool collapsed;
};

struct rk_rga_userptr_view {
	struct rk_rga_service *rga;
	struct page **pages;
	struct rk_rga_userptr_shadow_page shadows[2];
	enum dma_data_direction dma_dir;
	u32 page_count;
	u8 shadow_count;
	bool shadow_head;
	bool shadow_tail;
	bool cpu_owned;
};

struct rk_rga_userptr_extent {
	struct page *page;
	u32 offset;
	u32 length;
};

struct rk_rga_dmabuf_extent {
	phys_addr_t start;
	u32 logical_offset;
	u32 length;
};

struct rk_rga_service;

struct rk_rga_import {
	struct list_head service_node;
	struct mutex map_lock;
	refcount_t refs;
	struct rk_rga_service *rga;
	enum rk_rga_import_type type;
	int fd;
	struct dma_buf *dmabuf;
	struct page **pages;
	struct rk_rga_userptr_extent *userptr_extents;
	dma_addr_t iova;
	size_t size;
	unsigned int page_count;
	unsigned int pinned_pages;
	unsigned int userptr_extent_count;
	unsigned int page_offset;
	bool counted;
	bool service_linked;
	bool userptr_pages_charged;
	bool userptr_anon_backed;
};

struct rk_rga_job_mapping {
	struct rk_rga_import *import;
	struct rk_rga_hw *hw;
	struct device *dev;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct rk_rga_userptr_view *userptr_view;
	struct rk_rga_dmabuf_extent *dmabuf_extents;
	struct iommu_domain *domain;
	dma_addr_t iova;
	size_t iova_size;
	unsigned int dmabuf_extent_count;
	unsigned int page_offset;
	enum dma_data_direction dma_dir;
	bool userptr;
	bool iommu_mapped;
	bool rga2_mmu_required;
};

enum rk_rga2_mmu_channel {
	RK_RGA2_MMU_SRC0,
	RK_RGA2_MMU_SRC1,
	RK_RGA2_MMU_DST,
	RK_RGA2_MMU_ELS,
	RK_RGA2_MMU_CHANNEL_COUNT,
};

/*
 * Every RGA2 page table is framed by guard entries on both sides. They point
 * at per-channel sink pages instead of being left zero or absent, so an engine
 * access that strays outside the computed extent lands in a page the driver
 * owns and checks, not at physical page 0 or in whatever memory surrounds the
 * table. The vendor drivers carve tables from a shared pool, where such an
 * access would hit another table's valid entries instead.
 */
#define RK_RGA2_MMU_GUARD_ENTRIES	1024U
#define RK_RGA2_MMU_SINK_SIDES		2
#define RK_RGA2_MMU_SINK_PAGES \
	(RK_RGA2_MMU_CHANNEL_COUNT * RK_RGA2_MMU_SINK_SIDES)
#define RK_RGA2_MMU_SINK_POISON		0x6b

struct rk_rga2_mmu_table {
	struct device *dev;
	void *vaddr;
	dma_addr_t dma;
	size_t size;
	u32 page_count;
	bool guarded;
};

struct rk_rga_img_layout {
	size_t yrgb_stride;
	size_t uv_stride;
	size_t v_stride;
	size_t yrgb_size;
	size_t uv_size;
	size_t v_size;
	size_t total_size;
};

struct rk_rga_img_imports {
	struct rk_rga_import *yrgb;
	struct rk_rga_import *uv;
	struct rk_rga_import *v;
};

struct rk_rga_task_imports {
	struct rk_rga_img_imports src;
	struct rk_rga_img_imports dst;
	struct rk_rga_img_imports pat;
};

static void
rk_rga_img_use_import_identities(struct rga_img_info_t *img,
				 const struct rk_rga_img_imports *imports)
{
	img->yrgb_addr = (__u64)(unsigned long)imports->yrgb;
	img->uv_addr = (__u64)(unsigned long)imports->uv;
	img->v_addr = (__u64)(unsigned long)imports->v;
}

static void
rk_rga_task_use_import_identities(struct rga_req *task,
				  const struct rk_rga_task_imports *imports)
{
	rk_rga_img_use_import_identities(&task->src, &imports->src);
	rk_rga_img_use_import_identities(&task->dst, &imports->dst);
	rk_rga_img_use_import_identities(&task->pat, &imports->pat);
}

struct rk_rga_request {
	struct rk_rga_service *rga;
	__u32 flags;
	__u32 task_count;
	__u32 sync_mode;
	__u32 mpi_config_flags;
	__s32 acquire_fence_fd;
	__s32 release_fence_fd;
	struct rga_req *tasks;
	struct rk_rga_task_imports *task_imports;
	struct rk_rga_import **imports;
	struct dma_fence **acquire_fences;
	u32 *gauss_coeffs;
	u32 import_count;
	u32 acquire_fence_count;
	bool configured;
};

struct rk_rga_acquire_set;

struct rk_rga_fence_waiter {
	struct dma_fence_cb cb;
	struct rk_rga_acquire_set *set;
};

struct rk_rga_acquire_set {
	struct work_struct work;
	struct rk_rga_job *job;
	struct dma_fence **fences;
	struct rk_rga_fence_waiter *waiters;
	atomic_t pending_count;
	atomic_t work_queued;
	u32 count;
	int result;
	bool waiting;
};

struct rk_rga_acquire_fd {
	int fd;
	bool kernel_close;
};

struct rk_rga_task_plan;

enum rk_rga_task_exec_state {
	RK_RGA_TASK_EXEC_UNINSTALLED,
	RK_RGA_TASK_EXEC_SLOTTED,
	RK_RGA_TASK_EXEC_CLAIMED,
	RK_RGA_TASK_EXEC_RETIRED,
	RK_RGA_TASK_EXEC_QUARANTINED,
};

struct rk_rga_task_exec {
	struct list_head job_link;
	struct rk_rga_job *job;
	struct rk_rga_hw *hw;
	struct rk_rga_job_mapping *mappings;
	struct rk_rga2_mmu_table *rga2_mmu;
	struct rk_rga_hw *cmd_hw;
	struct rk_rga_task_plan *plan;
	struct device *cmd_dev;
	void *cmd_vaddr;
	dma_addr_t cmd_dma;
	size_t cmd_size;
	refcount_t refs;
	u64 generation;
	u64 hw_start_ns;
	u32 task_index;
	u32 mapping_count;
	u32 intr_status;
	u32 hw_status;
	u32 cmd_status;
	u32 work_cycle;
	u32 parse_status;
	int irq_result;
	enum rk_rga_task_exec_state state;
	bool cmd_ready;
	bool irq_seen;
	bool iommu_fault_seen;
	bool iommu_fault_work_pending;
	bool userptr_device_owned;
	bool power_owned;
};

struct rk_rga_task_exec_ref {
	struct rk_rga_task_exec *exec;
	u64 generation;
};

struct rk_rga_fault_event {
	struct list_head node;
	struct rk_rga_task_exec_ref ref;
};

struct rk_rga_job {
	struct list_head node;
	struct list_head session_node;
	struct list_head executions;
	struct rk_rga_task_exec exec_storage;
	struct rk_rga_task_exec *current_exec;
	struct rk_rga_session *session;
	struct rk_rga_service *rga;
	struct rk_rga_acquire_set acquires;
	refcount_t refs;
	struct rga_req *tasks;
	struct rk_rga_task_imports *task_imports;
	struct rk_rga_import **imports;
	u32 *gauss_coeffs;
	struct dma_fence *release_fence;
	wait_queue_head_t wait;
	u32 task_count;
	u32 current_task;
	u32 import_count;
	u32 unmappable_hw_type_mask;
	u64 total_hw_elapsed_ns;
	__u32 sync_mode;
	u8 priority;
	int release_fence_fd;
	int result;
	bool queued;
	bool session_linked;
	bool done;
};

static void rk_rga_job_get(struct rk_rga_job *job);
static void rk_rga_job_put(struct rk_rga_job *job);

static void rk_rga_task_exec_storage_init(struct rk_rga_task_exec *exec,
					  struct rk_rga_job *job,
					  u32 task_index)
{
	INIT_LIST_HEAD(&exec->job_link);
	refcount_set(&exec->refs, 1);
	exec->job = job;
	exec->hw = NULL;
	exec->generation = 0;
	exec->task_index = task_index;
	exec->state = RK_RGA_TASK_EXEC_UNINSTALLED;
}

static void rk_rga_job_init_first_exec(struct rk_rga_job *job)
{
	INIT_LIST_HEAD(&job->executions);
	rk_rga_task_exec_storage_init(&job->exec_storage, job, 0);
	list_add_tail(&job->exec_storage.job_link, &job->executions);
	WRITE_ONCE(job->current_exec, &job->exec_storage);
}

static struct rk_rga_task_exec *
rk_rga_task_exec_alloc_successor(struct rk_rga_job *job, u32 task_index)
{
	struct rk_rga_task_exec *exec;

	exec = kzalloc(sizeof(*exec), GFP_KERNEL);
	if (!exec)
		return NULL;
	rk_rga_task_exec_storage_init(exec, job, task_index);
	list_add_tail(&exec->job_link, &job->executions);

	return exec;
}

static bool
rk_rga_task_exec_ref_empty(const struct rk_rga_task_exec_ref *ref)
{
	return ref && !ref->exec && !ref->generation;
}

static bool
rk_rga_task_exec_ref_valid(const struct rk_rga_task_exec_ref *ref)
{
	return ref && ref->exec && ref->generation && ref->exec->job;
}

static bool rk_rga_task_exec_ref_get(struct rk_rga_task_exec_ref *ref,
				     struct rk_rga_task_exec *exec)
{
	struct rk_rga_job *job;

	if (!rk_rga_task_exec_ref_empty(ref) || !exec || !exec->generation)
		return false;
	job = exec->job;
	if (!job || !refcount_inc_not_zero(&exec->refs))
		return false;
	rk_rga_job_get(job);
	ref->exec = exec;
	ref->generation = exec->generation;

	return true;
}

static bool
rk_rga_task_exec_ref_clone(struct rk_rga_task_exec_ref *dst,
			   const struct rk_rga_task_exec_ref *src)
{
	if (!rk_rga_task_exec_ref_empty(dst) ||
	    !rk_rga_task_exec_ref_valid(src) ||
	    src->generation != src->exec->generation ||
	    !refcount_inc_not_zero(&src->exec->refs))
		return false;
	rk_rga_job_get(src->exec->job);
	*dst = *src;

	return true;
}

static bool rk_rga_task_exec_ref_move(struct rk_rga_task_exec_ref *dst,
				      struct rk_rga_task_exec_ref *src)
{
	if (!rk_rga_task_exec_ref_empty(dst) ||
	    !rk_rga_task_exec_ref_valid(src))
		return false;
	*dst = *src;
	memset(src, 0, sizeof(*src));

	return true;
}

static bool rk_rga_task_exec_ref_put(struct rk_rga_task_exec_ref *ref)
{
	struct rk_rga_task_exec *exec;
	struct rk_rga_job *job;

	if (!rk_rga_task_exec_ref_valid(ref))
		return false;
	exec = ref->exec;
	job = exec->job;
	WARN_ON_ONCE(ref->generation != exec->generation);
	if (WARN_ON_ONCE(!refcount_dec_not_one(&exec->refs)))
		return false;
	memset(ref, 0, sizeof(*ref));
	rk_rga_job_put(job);

	return true;
}

static bool rk_rga_task_exec_retire(struct rk_rga_task_exec *exec)
{
	if (!exec || exec->state != RK_RGA_TASK_EXEC_CLAIMED)
		return false;
	exec->state = RK_RGA_TASK_EXEC_RETIRED;

	return true;
}

static struct rk_rga_task_exec *
rk_rga_job_current_exec(const struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = READ_ONCE(job->current_exec);

#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
	/* Command-emission fixtures predate lifecycle initialization. */
	if (!exec)
		exec = (struct rk_rga_task_exec *)&job->exec_storage;
#endif
	return exec;
}

static struct rk_rga_hw *rk_rga_job_hw(const struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);

	return exec ? exec->hw : NULL;
}

static const struct rga_req *
rk_rga_job_validation_task(const struct rk_rga_job *job, u32 task_index,
			   struct rga_req *validation_task)
{
	if (!job->task_imports)
		return &job->tasks[task_index];

	*validation_task = job->tasks[task_index];
	rk_rga_task_use_import_identities(validation_task,
					  &job->task_imports[task_index]);

	return validation_task;
}

struct rk_rga_hw_match {
	enum rk_rga_hw_type type;
	const char *name;
	__u32 version_major;
	__u32 version_minor;
	__u32 version_revision;
	u32 min_reg_size;
	u32 quirks;
};

struct rk_rga_hw {
	struct list_head node;
	struct list_head fault_node;
	struct device *dev;
	struct rk_rga_service *rga;
	struct device_node *iommu_node;
	struct iommu_domain *iommu_domain;
	void __iomem *regs;
	/* RGA2 only: RK_RGA2_MMU_SINK_PAGES poisoned pages behind table guards */
	void *rga2_mmu_sink;
	dma_addr_t rga2_mmu_sink_dma;
	struct clk_bulk_data *clks;
	struct reset_control *resets;
	int num_clks;
	int irq;
	int index;
	enum rk_rga_hw_type type;
	const struct rk_rga_hw_match *match;
	struct rga_version_t version;
	u32 core_mask;
	refcount_t refs;
	wait_queue_head_t idle;
	spinlock_t job_lock;
	struct mutex run_lock; /* serializes start, timeout, IRQ, and remove */
	struct delayed_work timeout_work;
	struct work_struct iommu_fault_work;
	struct list_head iommu_fault_events;
	struct list_head job_queue;
	struct rk_rga_task_exec_ref active_ref;
	struct rk_rga_task_exec_ref irq_ref;
	struct rk_rga_task_exec_ref timeout_ref;
	u64 activation_generation_seq;
	atomic_t irq_disable_depth;
	u32 queued_jobs;
	/* job_lock-held count of clock-live power holders; gates IRQ MMIO */
	unsigned int regs_live_count;
#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
	struct completion *kunit_job_queued;
	int kunit_recovery_reset_result;
#endif
	bool iommu_fault_handler_registered;
	bool irq_registered;
	bool recovery_failed;
	bool removing;
	bool suspended;
	bool resume_failed;
	bool suspend_fault_handler_unregistered;
	bool suspend_irq_disabled;
};

static struct rk_rga_task_exec *
rk_rga_hw_active_exec_locked(const struct rk_rga_hw *hw)
{
	lockdep_assert_held(&hw->job_lock);

	return hw->active_ref.exec;
}

static struct rk_rga_job *
rk_rga_hw_active_job_locked(const struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec *exec = rk_rga_hw_active_exec_locked(hw);

	return exec ? exec->job : NULL;
}

static u64 rk_rga_hw_active_generation_locked(const struct rk_rga_hw *hw)
{
	lockdep_assert_held(&hw->job_lock);

	return hw->active_ref.generation;
}

static bool rk_rga_hw_install_active_locked(struct rk_rga_hw *hw,
					    struct rk_rga_task_exec *exec)
{
	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->job_lock);

	if (WARN_ON_ONCE(!rk_rga_task_exec_ref_empty(&hw->active_ref)) ||
	    WARN_ON_ONCE(!exec || exec->state != RK_RGA_TASK_EXEC_UNINSTALLED ||
			 exec != READ_ONCE(exec->job->current_exec)))
		return false;
	hw->activation_generation_seq++;
	if (!hw->activation_generation_seq)
		hw->activation_generation_seq++;
	exec->generation = hw->activation_generation_seq;
	exec->state = RK_RGA_TASK_EXEC_SLOTTED;
	if (WARN_ON_ONCE(!rk_rga_task_exec_ref_get(&hw->active_ref, exec))) {
		exec->generation = 0;
		exec->state = RK_RGA_TASK_EXEC_UNINSTALLED;
		return false;
	}

	return true;
}

static struct rk_rga_task_exec *
rk_rga_hw_take_active_locked(struct rk_rga_hw *hw,
			     struct rk_rga_task_exec_ref *claim)
{
	struct rk_rga_task_exec *exec;

	lockdep_assert_held(&hw->job_lock);

	if (!claim || !rk_rga_task_exec_ref_empty(claim) ||
	    !rk_rga_task_exec_ref_valid(&hw->active_ref))
		return NULL;
	exec = hw->active_ref.exec;
	if (WARN_ON_ONCE(exec->state != RK_RGA_TASK_EXEC_SLOTTED &&
			 exec->state != RK_RGA_TASK_EXEC_QUARANTINED) ||
	    WARN_ON_ONCE(!rk_rga_task_exec_ref_move(claim, &hw->active_ref)))
		return NULL;
	exec->state = RK_RGA_TASK_EXEC_CLAIMED;

	return exec;
}

static struct rk_rga_task_exec *
rk_rga_hw_take_active_if_locked(struct rk_rga_hw *hw,
				struct rk_rga_task_exec *match,
				struct rk_rga_task_exec_ref *claim)
{
	lockdep_assert_held(&hw->job_lock);

	if (hw->active_ref.exec != match)
		return NULL;

	return rk_rga_hw_take_active_locked(hw, claim);
}

static bool rk_rga_hw_take_irq_ref(struct rk_rga_hw *hw,
				   struct rk_rga_task_exec_ref *ref)
{
	unsigned long flags;
	bool taken;

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_task_exec_ref_valid(&hw->irq_ref) &&
		rk_rga_task_exec_ref_move(ref, &hw->irq_ref);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return taken;
}

static void rk_rga_hw_drop_matching_irq_ref(
	struct rk_rga_hw *hw, const struct rk_rga_task_exec *exec)
{
	struct rk_rga_task_exec_ref ref = {};
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->irq_ref.exec == exec &&
	    hw->irq_ref.generation == exec->generation)
		WARN_ON_ONCE(!rk_rga_task_exec_ref_move(&ref, &hw->irq_ref));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (rk_rga_task_exec_ref_valid(&ref))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&ref));
}

struct rk_rga_session {
	struct mutex lock;
	spinlock_t job_lock;
	wait_queue_head_t job_wait;
	struct idr imports;
	struct idr requests;
	struct rk_rga_service *rga;
	struct list_head service_node;
	struct list_head jobs;
	u32 dispatching_jobs;
	bool closing;
	bool service_linked;
};

/*
 * Rejection diagnostics.
 *
 * RGA has 121 -EINVAL and 221 -EOPNOTSUPP return sites, and
 * rk_rga_request_ioctl_ret() normalizes every preparation failure to -EFAULT
 * for BSP ioctl-wrapper compatibility (ABI.rst). That normalization is
 * deliberate and stays, but it left an operator with an incremented counter
 * and nothing else for ~340 distinct causes -- no dev_dbg anywhere in the
 * driver, no event ring, while the sibling MPP driver has both and the vendor
 * driver at least dumps the failing request.
 *
 * This ring records the real errno before it is flattened, plus the task index
 * and, for the case that matters most, each backend's individual verdict:
 * "no core matched" is otherwise indistinguishable from any other -EFAULT
 * even though it means the two validators disagreed for different reasons.
 */
enum rk_rga_debug_event_type {
	RK_RGA_DEBUG_REJECT_VALIDATE,
	RK_RGA_DEBUG_REJECT_CONFIG,
	RK_RGA_DEBUG_REJECT_SUBMIT,
	RK_RGA_DEBUG_REJECT_EMIT,
	RK_RGA_DEBUG_JOB_FAIL,
	RK_RGA_DEBUG_JOB_REROUTE,
};

#define RK_RGA_DEBUG_EVENT_COUNT	256
#define RK_RGA_DEBUG_TRACE_REJECT	BIT(0)
#define RK_RGA_DEBUG_TRACE_JOB		BIT(1)
#define RK_RGA_DEBUG_TRACE_DEFAULT	(RK_RGA_DEBUG_TRACE_REJECT | \
					 RK_RGA_DEBUG_TRACE_JOB)

struct rk_rga_debug_event {
	u64 seq;
	u64 timestamp_ns;
	s32 result;
	s32 rga3_result;
	s32 rga2_result;
	/*
	 * Correlation handles only. Printed with %p, which the kernel hashes,
	 * so a reader can group events by job without the ring leaking kernel
	 * addresses; RGA jobs and sessions carry no id of their own.
	 */
	const void *job;
	const void *session;
	u32 task_index;
	u32 render_mode;
	u8 type;
	char hw_name[20];
};

struct rk_rga_service {
	struct miscdevice miscdev;
	struct dentry *debugfs_root;
	struct mutex hw_lock;
	struct mutex import_lock;
	struct mutex session_lock;
	spinlock_t fault_lock; /* protects fault_hws in fault handler context */
	struct list_head hw_list;
	struct list_head imports;
	struct list_head sessions;
	struct list_head fault_hws;
	struct rga_hw_versions_t hw_versions;
	struct rk_rga_debug_event *debug_events;
	raw_spinlock_t debug_lock; /* debug_events ring, taken in IRQ context */
	u64 debug_event_next_seq;
	u32 debug_event_head;
	u32 debug_event_count;
	u32 debug_trace_mask;
	u32 hw_count;
	u32 core_select_seq;
	spinlock_t fence_lock;
	atomic_t ioctl_count;
	atomic_t import_count;
	atomic_long_t pinned_userptr_pages;
	atomic_t prepared_job_count;
	atomic_t release_fence_count;
	atomic_t completed_job_count;
	atomic_t scheduled_job_count;
	atomic_t scheduled_core_count[RK_RGA_CORE_COUNTER_COUNT];
	atomic_t dispatched_job_count;
	atomic_t dispatched_core_count[RK_RGA_CORE_COUNTER_COUNT];
	atomic_t started_job_count;
	atomic_t started_core_count[RK_RGA_CORE_COUNTER_COUNT];
	atomic64_t hw_total_ns;
	atomic64_t hw_max_ns;
	atomic64_t hw_total_core_ns[RK_RGA_CORE_COUNTER_COUNT];
	atomic64_t hw_max_core_ns[RK_RGA_CORE_COUNTER_COUNT];
	atomic_t cmd_alloc_count;
	atomic_t power_cycle_count;
	atomic_t irq_count;
	atomic_t irq_thread_count;
	atomic_t irq_error_count;
	atomic_t irq_spurious_count;
	atomic_t rga2_config_error_count;
	atomic_t rga2_mmu_sink_hit_count;
	atomic_t misaligned_base_reject_count;
	atomic_t rga2_last_config_intr;
	atomic_t rga2_last_parse_status;
	atomic_t timeout_count;
	atomic_t iommu_fault_count;
	atomic_t iommu_refresh_count;
	atomic_t recovery_failure_count;
	atomic_t unsupported_count;
	atomic_t route_b_attempt_count;
	atomic_t route_b_ok_count;
	atomic_t route_b_active_count;
	atomic_t dmabuf_rga2_map_failure_count;
	atomic_t dmabuf_rga2_reroute_count;
	atomic_t userptr_rga2_map_attempt_count;
	atomic_t userptr_rga2_map_failure_count;
	atomic_t userptr_rga2_mmu_mapping_count;
	atomic_t userptr_rga2_mmu_prepare_failure_count;
	atomic_t shadow_head_active_count;
	atomic_t shadow_tail_active_count;
	atomic_t shadow_setup_failure_count;
	atomic64_t shadow_copy_to_bytes;
	atomic64_t shadow_copy_from_bytes;
	bool route_b_force_remap;
};

static struct rk_rga_service rk_rga;
static bool rk_rga_runtime_registered;
static unsigned int rk_rga_userptr_pin_limit_mb = 1024;
module_param_named(userptr_pin_limit_mb, rk_rga_userptr_pin_limit_mb,
		   uint, 0644);
MODULE_PARM_DESC(userptr_pin_limit_mb,
		 "service-wide USERPTR long-term pin limit in MiB");
static int rk_rga_runtime_register(void);
static void rk_rga_runtime_unregister(void);

static void rk_rga_service_state_init(struct rk_rga_service *rga)
{
	memset(rga, 0, sizeof(*rga));
	mutex_init(&rga->hw_lock);
	mutex_init(&rga->import_lock);
	mutex_init(&rga->session_lock);
	spin_lock_init(&rga->fault_lock);
	INIT_LIST_HEAD(&rga->hw_list);
	INIT_LIST_HEAD(&rga->imports);
	INIT_LIST_HEAD(&rga->sessions);
	INIT_LIST_HEAD(&rga->fault_hws);
	spin_lock_init(&rga->fence_lock);
	raw_spin_lock_init(&rga->debug_lock);
	atomic_long_set(&rga->pinned_userptr_pages, 0);
	rga->debug_trace_mask = RK_RGA_DEBUG_TRACE_DEFAULT;
}

static unsigned long rk_rga_userptr_pin_limit_pages(void)
{
	u64 bytes;

	if (check_mul_overflow((u64)READ_ONCE(rk_rga_userptr_pin_limit_mb),
			       (u64)SZ_1M, &bytes))
		return LONG_MAX;

	return min_t(u64, bytes >> PAGE_SHIFT, LONG_MAX);
}

static bool rk_rga_charge_userptr_pages(struct rk_rga_service *rga,
					unsigned int pages)
{
	unsigned long limit = rk_rga_userptr_pin_limit_pages();
	long old;

	if (!pages || pages > limit)
		return false;

	old = atomic_long_read(&rga->pinned_userptr_pages);
	for (;;) {
		if (old < 0 || old > limit || pages > limit - old)
			return false;
		if (atomic_long_try_cmpxchg(&rga->pinned_userptr_pages,
					    &old, old + pages))
			return true;
	}
}

static void rk_rga_uncharge_userptr_pages(struct rk_rga_service *rga,
					  unsigned int pages)
{
	long left;

	left = atomic_long_sub_return(pages, &rga->pinned_userptr_pages);
	WARN_ON_ONCE(left < 0);
}

static const char *rk_rga_debug_event_name(enum rk_rga_debug_event_type type)
{
	switch (type) {
	case RK_RGA_DEBUG_REJECT_VALIDATE:
		return "reject-validate";
	case RK_RGA_DEBUG_REJECT_CONFIG:
		return "reject-config";
	case RK_RGA_DEBUG_REJECT_SUBMIT:
		return "reject-submit";
	case RK_RGA_DEBUG_REJECT_EMIT:
		return "reject-emit";
	case RK_RGA_DEBUG_JOB_FAIL:
		return "job-fail";
	case RK_RGA_DEBUG_JOB_REROUTE:
		return "job-reroute";
	default:
		return "unknown";
	}
}

static u32 rk_rga_debug_event_trace_bit(enum rk_rga_debug_event_type type)
{
	return type == RK_RGA_DEBUG_JOB_FAIL ||
	       type == RK_RGA_DEBUG_JOB_REROUTE ? RK_RGA_DEBUG_TRACE_JOB :
						  RK_RGA_DEBUG_TRACE_REJECT;
}

static void rk_rga_debug_record(struct rk_rga_service *rga,
				enum rk_rga_debug_event_type type,
				struct rk_rga_job *job, u32 task_index,
				int result, int rga3_result, int rga2_result)
{
	struct rk_rga_debug_event event = {};
	unsigned long flags;

	if (!rga || !rga->debug_events)
		return;
	if (!(READ_ONCE(rga->debug_trace_mask) &
	      rk_rga_debug_event_trace_bit(type)))
		return;

	event.timestamp_ns = ktime_get_ns();
	event.type = type;
	event.result = result;
	event.rga3_result = rga3_result;
	event.rga2_result = rga2_result;
	event.task_index = task_index;
	if (job) {
		event.job = job;
		event.session = READ_ONCE(job->session);
		if (task_index < job->task_count && job->tasks)
			event.render_mode = job->tasks[task_index].render_mode;
		if (rk_rga_job_hw(job))
			strscpy(event.hw_name, dev_name(rk_rga_job_hw(job)->dev),
				sizeof(event.hw_name));
	}

	raw_spin_lock_irqsave(&rga->debug_lock, flags);
	event.seq = ++rga->debug_event_next_seq;
	rga->debug_events[rga->debug_event_head] = event;
	rga->debug_event_head = (rga->debug_event_head + 1) %
				RK_RGA_DEBUG_EVENT_COUNT;
	if (rga->debug_event_count < RK_RGA_DEBUG_EVENT_COUNT)
		rga->debug_event_count++;
	raw_spin_unlock_irqrestore(&rga->debug_lock, flags);
}

static int rk_rga_release(struct inode *inode, struct file *file);
static bool rk_rga_session_jobs_empty(struct rk_rga_session *session);
static int rk_rga_task_hw_type_mask(struct rk_rga_job *job, u32 task_index,
				    u32 *type_mask);

static void rk_rga_session_init(struct rk_rga_session *session,
				struct rk_rga_service *rga)
{
	mutex_init(&session->lock);
	spin_lock_init(&session->job_lock);
	init_waitqueue_head(&session->job_wait);
	idr_init(&session->imports);
	idr_init(&session->requests);
	session->rga = rga;
	INIT_LIST_HEAD(&session->service_node);
	INIT_LIST_HEAD(&session->jobs);
}

static void rk_rga_session_link(struct rk_rga_session *session)
{
	struct rk_rga_service *rga = session->rga;

	mutex_lock(&rga->session_lock);
	if (!session->service_linked) {
		list_add_tail(&session->service_node, &rga->sessions);
		session->service_linked = true;
	}
	mutex_unlock(&rga->session_lock);
}

static void rk_rga_session_unlink(struct rk_rga_session *session)
{
	struct rk_rga_service *rga = session->rga;

	mutex_lock(&rga->session_lock);
	if (session->service_linked) {
		list_del_init(&session->service_node);
		session->service_linked = false;
	}
	mutex_unlock(&rga->session_lock);
}

static int rk_rga_core_counter_index(u32 core_mask)
{
	switch (core_mask) {
	case BIT(0):
		return 0;
	case BIT(1):
		return 1;
	case BIT(2):
		return 2;
	case BIT(3):
		return 3;
	default:
		return -EINVAL;
	}
}

static void rk_rga_count_core(atomic_t counters[RK_RGA_CORE_COUNTER_COUNT],
			      const struct rk_rga_hw *hw)
{
	int index = rk_rga_core_counter_index(hw->core_mask);

	if (index >= 0)
		atomic_inc(&counters[index]);
}

static void rk_rga_atomic64_max(atomic64_t *counter, u64 value)
{
	s64 old = atomic64_read(counter);

	while ((u64)old < value) {
		s64 prev = atomic64_cmpxchg(counter, old, value);

		if (prev == old)
			break;
		old = prev;
	}
}

static int rk_rga_debugfs_atomic64_get(void *data, u64 *val)
{
	*val = atomic64_read(data);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(rk_rga_debugfs_atomic64_fops,
			 rk_rga_debugfs_atomic64_get, NULL, "%llu\n");

static void rk_rga_debugfs_create_atomic64(const char *name, atomic64_t *value)
{
	debugfs_create_file(name, 0444, rk_rga.debugfs_root, value,
			    &rk_rga_debugfs_atomic64_fops);
}

static void rk_rga_count_core_ns(atomic64_t counters[RK_RGA_CORE_COUNTER_COUNT],
				 const struct rk_rga_hw *hw, u64 value,
				 bool max)
{
	int index;

	if (!hw)
		return;

	index = rk_rga_core_counter_index(hw->core_mask);
	if (index < 0)
		return;

	if (max)
		rk_rga_atomic64_max(&counters[index], value);
	else
		atomic64_add(value, &counters[index]);
}

static void rk_rga_task_exec_note_hw_done(struct rk_rga_task_exec *exec)
{
	struct rk_rga_job *job = exec->job;
	struct rk_rga_service *rga = job->rga;
	u64 elapsed;
	u64 start = exec->hw_start_ns;

	if (!start)
		return;

	elapsed = ktime_get_ns() - start;
	exec->hw_start_ns = 0;
	job->total_hw_elapsed_ns += elapsed;
	if (!rga)
		return;
	rk_rga_count_core_ns(rga->hw_total_core_ns, exec->hw, elapsed,
			     false);
	rk_rga_count_core_ns(rga->hw_max_core_ns, exec->hw, elapsed,
			     true);
}

static void rk_rga_job_record_hw_stats(struct rk_rga_job *job)
{
	struct rk_rga_service *rga = job->rga;
	u64 elapsed = job->total_hw_elapsed_ns;

	if (!elapsed)
		return;

	if (rga) {
		atomic64_add(elapsed, &rga->hw_total_ns);
		rk_rga_atomic64_max(&rga->hw_max_ns, elapsed);
	}
	job->total_hw_elapsed_ns = 0;
}

static u32 rk_rga_core_distance(u32 core_mask, u32 start)
{
	int index = rk_rga_core_counter_index(core_mask);

	if (index < 0)
		return U32_MAX;

	return (index + RK_RGA_CORE_COUNTER_COUNT -
		(start % RK_RGA_CORE_COUNTER_COUNT)) %
	       RK_RGA_CORE_COUNTER_COUNT;
}

static u32 rk_rga_core_select_next(const struct rk_rga_hw *hw,
				   u32 current_seq)
{
	int index = rk_rga_core_counter_index(hw->core_mask);

	if (index < 0)
		return current_seq;

	return index + 1;
}

static void rk_rga_of_node_put(void *data)
{
	of_node_put(data);
}

static const char *rk_rga_fence_get_name(struct dma_fence *fence)
{
	return "rockchip-rga-rewrite";
}

static void rk_rga_fence_release(struct dma_fence *fence)
{
	dma_fence_free(fence);
	/*
	 * Exported sync_file fds pin only the built-in sync core, not this
	 * module, so each live fence holds a module reference to keep
	 * fence->ops and the shared fence lock resident until the last
	 * holder drops the fence.
	 */
	module_put(THIS_MODULE);
}

static const struct dma_fence_ops rk_rga_fence_ops = {
	.get_driver_name = rk_rga_fence_get_name,
	.get_timeline_name = rk_rga_fence_get_name,
	.release = rk_rga_fence_release,
};

static struct dma_fence *rk_rga_fence_alloc(struct rk_rga_service *rga)
{
	struct dma_fence *fence;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (!fence)
		return ERR_PTR(-ENOMEM);

	/*
	 * Jobs can complete on any core in any order, so a shared timeline
	 * would signal out of order and let a sync_file merge collapse
	 * distinct jobs into the highest seqno.  Give every fence its own
	 * context so no cross-job ordering is ever claimed.
	 */
	__module_get(THIS_MODULE);
	dma_fence_init(fence, &rk_rga_fence_ops, &rga->fence_lock,
		       dma_fence_context_alloc(1), 1);
	atomic_inc(&rga->release_fence_count);

	return fence;
}

static void rk_rga_fence_signal(struct dma_fence *fence, int result)
{
	if (!fence || dma_fence_is_signaled(fence))
		return;

	if (result < 0)
		dma_fence_set_error(fence, result);
	dma_fence_signal(fence);
}

static int rk_rga_fence_create_fd(struct dma_fence *fence,
				  struct sync_file **sync_file_out)
{
	struct sync_file *sync_file;
	int fd;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;

	sync_file = sync_file_create(fence);
	if (!sync_file) {
		put_unused_fd(fd);
		return -ENOMEM;
	}

	*sync_file_out = sync_file;

	return fd;
}

static void rk_rga_fence_install_fd(int fd, struct sync_file *sync_file)
{
	fd_install(fd, sync_file->file);
}

static void rk_rga_fence_abort_fd(int fd, struct sync_file *sync_file)
{
	fput(sync_file->file);
	put_unused_fd(fd);
}

static void rk_rga_set_version(struct rga_version_t *version, __u32 major,
			       __u32 minor, __u32 revision)
{
	version->major = major;
	version->minor = minor;
	version->revision = revision;
	snprintf((char *)version->str, sizeof(version->str), "%x.%01x.%05x",
		 major, minor, revision);
}

static void rk_rga_add_hw_version(struct rga_hw_versions_t *versions,
				  __u32 major, __u32 minor, __u32 revision)
{
	if (versions->size >= RGA_HW_SIZE)
		return;

	rk_rga_set_version(&versions->version[versions->size],
			   major, minor, revision);
	versions->size++;
}

static int rk_rga_decode_hw_version(enum rk_rga_hw_type type, u32 raw,
				    struct rga_version_t *version)
{
	u32 major;
	u32 minor;

	switch (type) {
	case RK_RGA_HW_RGA2:
		major = FIELD_GET(RK_RGA2_VERSION_MAJOR, raw);
		minor = FIELD_GET(RK_RGA2_VERSION_MINOR, raw);
		break;
	case RK_RGA_HW_RGA3:
		major = FIELD_GET(RK_RGA3_VERSION_MAJOR, raw);
		minor = FIELD_GET(RK_RGA3_VERSION_MINOR, raw);
		break;
	default:
		return -EINVAL;
	}

	rk_rga_set_version(version, major, minor,
			   FIELD_GET(RK_RGA_VERSION_REVISION, raw));

	return 0;
}

static int rk_rga_validate_hw_version(const struct rk_rga_hw_match *match,
				      u32 raw,
				      struct rga_version_t *version)
{
	int ret;

	ret = rk_rga_decode_hw_version(match->type, raw, version);
	if (ret)
		return ret;

	if (version->major != match->version_major ||
	    version->minor != match->version_minor ||
	    version->revision != match->version_revision)
		return -ENODEV;

	return 0;
}

static void rk_rga_refresh_hw_versions_locked(struct rk_rga_service *rga)
{
	struct rga_hw_versions_t versions = {};
	struct rk_rga_hw *hw;

	list_for_each_entry(hw, &rga->hw_list, node)
		rk_rga_add_hw_version(&versions, hw->version.major,
				      hw->version.minor,
				      hw->version.revision);

	rga->hw_versions = versions;
	rga->hw_count = versions.size;
}

static void rk_rga_refresh_hw_versions(struct rk_rga_service *rga)
{
	mutex_lock(&rga->hw_lock);
	rk_rga_refresh_hw_versions_locked(rga);
	mutex_unlock(&rga->hw_lock);
}

static void rk_rga_hw_put(struct rk_rga_hw *hw)
{
	unsigned long flags;

	if (!hw)
		return;

	/*
	 * Publish the drop and the wake atomically.  rk_rga_hw_remove() waits
	 * for the last reference and then lets devres free the hardware
	 * object, and wait_event() evaluates its predicate before it ever
	 * touches hw->idle -- so both the drop and the wake must be invisible
	 * to rk_rga_hw_unreferenced() until this critical section ends.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	refcount_dec(&hw->refs);
	wake_up(&hw->idle);
	spin_unlock_irqrestore(&hw->job_lock, flags);
}

static bool rk_rga_hw_unreferenced(struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&hw->job_lock, flags);
	idle = refcount_read(&hw->refs) == 1;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return idle;
}

static int rk_rga_hw_power_on_internal(struct rk_rga_hw *hw, bool count_cycle)
{
	unsigned long flags;
	int ret;

	ret = pm_runtime_resume_and_get(hw->dev);
	if (ret)
		return ret;

	ret = clk_bulk_prepare_enable(hw->num_clks, hw->clks);
	if (ret) {
		pm_runtime_put_sync(hw->dev);
		return ret;
	}

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->regs_live_count++;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (count_cycle)
		atomic_inc(&hw->rga->power_cycle_count);

	return 0;
}

static int rk_rga_hw_power_on(struct rk_rga_hw *hw)
{
	return rk_rga_hw_power_on_internal(hw, true);
}

static void rk_rga_hw_power_off(struct rk_rga_hw *hw)
{
	unsigned long flags;

	/*
	 * Drop the regs-live count before gating clocks.  The hard IRQ
	 * handler performs MMIO under job_lock only while this count is
	 * nonzero, so taking the lock here means no handler is mid-read
	 * when the clocks go down.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	hw->regs_live_count--;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	clk_bulk_disable_unprepare(hw->num_clks, hw->clks);
	pm_runtime_put_sync(hw->dev);
}

static int rk_rga_hw_reset_controls(struct rk_rga_hw *hw)
{
	int ret;

	if (!hw->resets)
		return 0;

	ret = reset_control_assert(hw->resets);
	if (ret)
		return ret;

	udelay(1);

	return reset_control_deassert(hw->resets);
}

static bool rk_rga_hw_disable_irq(struct rk_rga_hw *hw)
{
	if (!hw->irq_registered || READ_ONCE(hw->recovery_failed))
		return false;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq(hw->irq);
	return true;
}

static void rk_rga_hw_quarantine_irq(struct rk_rga_hw *hw)
{
	if (!hw->irq_registered)
		return;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq_nosync(hw->irq);
}

static void rk_rga_hw_enable_irq(struct rk_rga_hw *hw, bool disabled)
{
	if (!disabled || READ_ONCE(hw->recovery_failed))
		return;

	atomic_dec(&hw->irq_disable_depth);
	enable_irq(hw->irq);
}

static void rk_rga_hw_restore_irq_depth(struct rk_rga_hw *hw)
{
	while (atomic_read(&hw->irq_disable_depth) > 0) {
		atomic_dec(&hw->irq_disable_depth);
		enable_irq(hw->irq);
	}
}

static void rk_rga_set_iommu_dma_limit(struct device *dev)
{
	if (!dev->bus_dma_limit || dev->bus_dma_limit > RK_RGA_IOMMU_DMA_LIMIT)
		dev->bus_dma_limit = RK_RGA_IOMMU_DMA_LIMIT;
}

static unsigned int
rk_rga_hw_min_dma_align_mask(enum rk_rga_hw_type type)
{
	return type == RK_RGA_HW_RGA2 ? PAGE_SIZE - 1 : 0;
}

static bool rk_rga_hw_accepting_jobs(const struct rk_rga_hw *hw)
{
	/*
	 * A core suspended for system sleep is paused, not lost: it still
	 * takes work, which rk_rga_hw_dispatch() holds queued until resume.
	 */
	return !READ_ONCE(hw->removing) &&
	       !READ_ONCE(hw->resume_failed) &&
	       !READ_ONCE(hw->recovery_failed);
}

static u32 rk_rga_available_core_mask(struct rk_rga_service *rga)
{
	struct rk_rga_hw *hw;
	u32 core_mask = 0;

	mutex_lock(&rga->hw_lock);
	list_for_each_entry(hw, &rga->hw_list, node) {
		if (rk_rga_hw_accepting_jobs(hw))
			core_mask |= hw->core_mask;
	}
	mutex_unlock(&rga->hw_lock);

	return core_mask;
}

static int rk_rga_check_iova_span(dma_addr_t iova, size_t size,
				  const char *source, bool log_errors)
{
	u64 end;

	if (!size)
		return -EINVAL;

	if (check_add_overflow((u64)iova, (u64)size - 1, &end) ||
	    iova > U32_MAX || end > U32_MAX) {
		if (log_errors)
			pr_err("reject %s DMA mapping: 32-bit IOVA span overflow, iova=%pad size=%zu end=%#llx\n",
			       source, &iova, size, end);
		return -EOVERFLOW;
	}

	return 0;
}

static int rk_rga_validate_clock_count(int count)
{
	if (count < 0)
		return count;

	return count ?: -EINVAL;
}

static int rk_rga_validate_mmio_size(u32 minimum, resource_size_t size)
{
	return size < minimum ? -EINVAL : 0;
}

static unsigned long rk_rga_irq_flags(u32 quirks)
{
	return quirks & RK_RGA_QUIRK_SHARED_IOMMU_IRQ ? IRQF_SHARED : IRQF_ONESHOT;
}

static int rk_rga_check_dma_sgt(struct sg_table *sgt, const char *source,
				size_t required_size, dma_addr_t *iova_out,
				bool log_errors)
{
	struct scatterlist *sg;
	dma_addr_t base = 0;
	u64 expected = 0;
	size_t size = 0;
	unsigned int i;

	/*
	 * Every rejection below is logged under log_errors, because the only
	 * caller that expects a failure -- the RGA2 multi-SG fallback in
	 * rk_rga_job_map_import() -- passes false, and a submit that fails
	 * without saying why costs a full conformance run to notice.  The
	 * errno matters as much as the message: that fallback re-checks only
	 * -EOPNOTSUPP and -EOVERFLOW, so an -EINVAL from here skips it and
	 * fails the job outright.
	 *
	 * Rate-limited because this is per-job on the submit path, and a
	 * userspace loop submitting a permanently invalid mapping would
	 * otherwise flood the kernel log.
	 */
	if (!sgt || !sgt->sgl) {
		if (log_errors)
			pr_err_ratelimited("reject %s DMA mapping: no scatter-gather table\n",
					   source);
		return -EINVAL;
	}
	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);

		if (!len) {
			if (log_errors)
				pr_err_ratelimited("reject %s DMA mapping: segment %u has zero length, nents=%u, orig_nents=%u\n",
						   source, i, sgt->nents,
						   sgt->orig_nents);
			return -EINVAL;
		}
		if (!i)
			base = addr;
		else if ((u64)addr != expected) {
			if (log_errors)
				pr_err_ratelimited("reject %s DMA mapping: segment %u is not adjacent, expected %#llx, got %pad, nents=%u, orig_nents=%u\n",
						   source, i, expected, &addr,
						   sgt->nents, sgt->orig_nents);
			return -EOPNOTSUPP;
		}
		if (check_add_overflow(size, len, &size) ||
		    check_add_overflow((u64)addr, (u64)len, &expected)) {
			if (log_errors)
				pr_err_ratelimited("reject %s DMA mapping: size or address overflow at segment %u, len=%zu, addr=%pad\n",
						   source, i, len, &addr);
			return -EOVERFLOW;
		}
	}

	if (!required_size)
		required_size = size;
	if (size < required_size) {
		if (log_errors)
			pr_err_ratelimited("reject %s DMA mapping: mapped view too small, len=%zu required=%zu\n",
					   source, size, required_size);
		return -EINVAL;
	}

	*iova_out = base;
	return rk_rga_check_iova_span(base, required_size, source,
				      log_errors);
}

/*
 * Deliberately silent, unlike rk_rga_check_dma_sgt() above: this is a
 * predicate asking "can RGA2's internal MMU consume this mapping?", and a
 * negative answer is a normal routing decision rather than a rejection.  When
 * the job does then fail, the reason is already in the log: it was recorded by
 * the caller emits it only if this fallback also fails, so successful RGA2
 * internal-MMU routing remains quiet.
 */
static int rk_rga_check_dma_sgt_coverage(struct sg_table *sgt,
					 size_t required_size,
					 dma_addr_t *first_out)
{
	struct scatterlist *sg;
	size_t size = 0;
	unsigned int i;

	if (!sgt || !sgt->sgl || !sgt->nents || !required_size || !first_out)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);
		u64 end;

		if (!len || check_add_overflow((u64)addr, (u64)len, &end) ||
		    check_add_overflow(size, len, &size))
			return -EOVERFLOW;
		if (!i)
			*first_out = addr;
	}

	return size < required_size ? -EINVAL : 0;
}

/*
 * Clear the bookkeeping left behind by an abandoned dma_map_sgtable().  Route B
 * programs its own IOVA over the same pages, so any residual SG_DMA_SWIOTLB
 * marking would send later dma_sync_sgtable_*() calls -- and the copy-back in
 * dma_unmap_sgtable() -- at a bounce buffer the hardware never touches.
 */
static void rk_rga_reset_sgt_dma_state(struct sg_table *sgt)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		sg_dma_address(sg) = DMA_MAPPING_ERROR;
#ifdef CONFIG_NEED_SG_DMA_LENGTH
		sg_dma_len(sg) = 0;
#endif
#ifdef CONFIG_NEED_SG_DMA_FLAGS
		sg->dma_flags &= ~(SG_DMA_BUS_ADDRESS | SG_DMA_SWIOTLB);
#endif
	}

	sgt->nents = sgt->orig_nents;
}

static unsigned int rk_rga_dma_max_segment_size(struct device *dev)
{
	size_t max_segment = dma_max_mapping_size(dev);

	/*
	 * A zero limit means the DMA backend did not publish one.  Keep the
	 * scatterlist helper's historical unlimited behavior in that case, and
	 * clamp the size_t API to the unsigned-int segment limit it accepts.
	 */
	if (!max_segment || max_segment > UINT_MAX)
		return UINT_MAX;

	return max_segment;
}

static int rk_rga_iommu_prot(struct device *dev, enum dma_data_direction dir)
{
	int prot = dev_is_dma_coherent(dev) ? IOMMU_CACHE : 0;

	switch (dir) {
	case DMA_BIDIRECTIONAL:
		return prot | IOMMU_READ | IOMMU_WRITE;
	case DMA_TO_DEVICE:
		return prot | IOMMU_READ;
	case DMA_FROM_DEVICE:
		return prot | IOMMU_WRITE;
	default:
		return 0;
	}
}

static struct iova_domain *rk_rga_iommu_iovad(struct iommu_domain *domain)
{
	return iommu_dma_get_iova_domain(domain);
}

static int rk_rga_alloc_iommu_iova(struct iommu_domain *domain,
				   struct device *dev, size_t size,
				   dma_addr_t *iova_out)
{
	struct iova_domain *iovad;
	unsigned long shift;
	unsigned long iova_len;
	unsigned long iova;
	u64 dma_limit;

	iovad = rk_rga_iommu_iovad(domain);
	if (!iovad)
		return -EOPNOTSUPP;

	/*
	 * Route B exposes one byte-contiguous RGA span. Larger IOVA granules can
	 * force padding between non-contiguous user pages, so fail closed.
	 */
	if (iovad->granule > PAGE_SIZE)
		return -EOPNOTSUPP;

	if (iova_align(iovad, size) != size)
		return -EINVAL;

	shift = iova_shift(iovad);
	iova_len = size >> shift;
	if (!iova_len)
		return -EINVAL;

	dma_limit = dma_get_mask(dev);
	if (dev->bus_dma_limit)
		dma_limit = min_t(u64, dma_limit, dev->bus_dma_limit);
	dma_limit = min_t(u64, dma_limit, RK_RGA_IOMMU_DMA_LIMIT);
	if (domain->geometry.force_aperture)
		dma_limit = min_t(u64, dma_limit,
				  domain->geometry.aperture_end);

	iova = alloc_iova_fast(iovad, iova_len, dma_limit >> shift, true);
	if (!iova)
		return -ENOMEM;

	*iova_out = (dma_addr_t)iova << shift;

	return 0;
}

static void rk_rga_free_iommu_iova(struct iommu_domain *domain,
				   dma_addr_t iova, size_t size)
{
	struct iova_domain *iovad = rk_rga_iommu_iovad(domain);

	if (!iovad)
		return;

	free_iova_fast(iovad, iova_pfn(iovad, iova),
		       size >> iova_shift(iovad));
}

static int rk_rga_alloc_aligned_sgt(struct sg_table *sgt,
				    struct sg_table *aligned_sgt,
				    size_t *data_size, size_t *map_size)
{
	struct scatterlist *src;
	struct scatterlist *dst;
	size_t data = 0;
	size_t map = 0;
	int ret;
	int i;

	if (!sgt || !sgt->sgl || !sgt->orig_nents)
		return -EINVAL;

	ret = sg_alloc_table(aligned_sgt, sgt->orig_nents, GFP_KERNEL);
	if (ret)
		return ret;

	dst = aligned_sgt->sgl;
	for_each_sg(sgt->sgl, src, sgt->orig_nents, i) {
		phys_addr_t phys = sg_phys(src);
		phys_addr_t start = ALIGN_DOWN(phys, PAGE_SIZE);
		u64 end = (u64)phys + src->length;
		u64 aligned_end = ALIGN(end, PAGE_SIZE);
		size_t len;

		if (!src->length || end < phys || aligned_end < end) {
			ret = -EINVAL;
			goto err_free_table;
		}

		len = aligned_end - start;
		if (len > UINT_MAX ||
		    check_add_overflow(data, (size_t)src->length, &data) ||
		    check_add_overflow(map, len, &map)) {
			ret = -EOVERFLOW;
			goto err_free_table;
		}

		sg_set_page(dst, phys_to_page(start), len, 0);
		dst = sg_next(dst);
	}

	if (!data || !map) {
		ret = -EINVAL;
		goto err_free_table;
	}

	*data_size = data;
	*map_size = map;

	return 0;

err_free_table:
	sg_free_table(aligned_sgt);
	return ret;
}

static int
rk_rga_userptr_shadow_layout(unsigned int page_offset, size_t size,
			     unsigned int page_count, size_t cache_align,
			     size_t min_dma_align,
			     struct rk_rga_userptr_shadow_layout *layout)
{
	size_t active_end;
	size_t capacity;
	size_t short_tail_limit;
	size_t tail_length;
	u32 tail_index;

	memset(layout, 0, sizeof(*layout));
	if (!size || !page_count || page_offset >= PAGE_SIZE || !cache_align ||
	    !is_power_of_2(cache_align))
		return -EINVAL;
	if (check_mul_overflow((size_t)page_count, (size_t)PAGE_SIZE,
			       &capacity) ||
	    check_add_overflow((size_t)page_offset, size, &active_end) ||
	    active_end > capacity)
		return -EOVERFLOW;
	if (check_mul_overflow(min_dma_align, (size_t)2,
			       &short_tail_limit))
		return -EOVERFLOW;

	tail_index = (active_end - 1) >> PAGE_SHIFT;
	tail_length = offset_in_page(active_end);
	if (!tail_length)
		tail_length = PAGE_SIZE;

	layout->head = !IS_ALIGNED(page_offset, cache_align);
	layout->tail = !IS_ALIGNED(active_end, cache_align) ||
		       tail_length < short_tail_limit;
	layout->head_index = 0;
	layout->tail_index = tail_index;
	layout->head_offset = page_offset;
	layout->head_length = min_t(size_t, PAGE_SIZE - page_offset, size);
	layout->tail_offset = 0;
	layout->tail_length = tail_length;
	layout->collapsed = tail_index == 0 &&
			    (layout->head || layout->tail);
	if (layout->collapsed)
		layout->head_length = size;

	return 0;
}

static gfp_t rk_rga_userptr_shadow_gfp(struct device *dev)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	gfp_t gfp = GFP_KERNEL;

	if (dma_get_mask(dev) <= DMA_BIT_MASK(32) &&
	    (!domain || !(domain->type & __IOMMU_DOMAIN_PAGING)))
		gfp |= GFP_DMA32;

	return gfp;
}

static int rk_rga_add_userptr_shadow(struct rk_rga_userptr_view *view,
				     u32 page_index, size_t offset,
				     size_t length, gfp_t gfp)
{
	struct rk_rga_userptr_shadow_page *shadow;

	if (view->shadow_count >= ARRAY_SIZE(view->shadows) ||
	    page_index >= view->page_count || !length)
		return -EINVAL;

	shadow = &view->shadows[view->shadow_count];
	/*
	 * Only [offset, offset + length) is ever filled from the user page, but
	 * the mapping exposes the whole shadow page to the engine.  Zero it so
	 * the slack is never stale kernel memory, whatever init_on_alloc says.
	 */
	shadow->shadow = alloc_page(gfp | __GFP_ZERO);
	if (!shadow->shadow)
		return -ENOMEM;

	if (view->dma_dir != DMA_TO_DEVICE) {
		shadow->before = alloc_page(GFP_KERNEL);
		if (!shadow->before) {
			__free_page(shadow->shadow);
			return -ENOMEM;
		}
	}

	shadow->original = view->pages[page_index];
	shadow->page_index = page_index;
	shadow->offset = offset;
	shadow->length = length;
	view->pages[page_index] = shadow->shadow;
	view->shadow_count++;

	return 0;
}

static void rk_rga_userptr_view_release(struct rk_rga_userptr_view *view)
{
	if (!view)
		return;

	for (u32 i = 0; i < view->shadow_count; i++) {
		__free_page(view->shadows[i].shadow);
		if (view->shadows[i].before)
			__free_page(view->shadows[i].before);
	}
	if (view->shadow_head)
		atomic_dec(&view->rga->shadow_head_active_count);
	if (view->shadow_tail)
		atomic_dec(&view->rga->shadow_tail_active_count);
	kvfree(view->pages);
	kfree(view);
}

static int rk_rga_userptr_view_create(struct rk_rga_import *import,
				      struct device *dev,
				      enum dma_data_direction dma_dir,
				      struct rk_rga_userptr_view **view_out)
{
	struct rk_rga_userptr_shadow_layout layout;
	struct rk_rga_userptr_view *view;
	gfp_t gfp = rk_rga_userptr_shadow_gfp(dev);
	size_t pages_size;
	int ret;

	*view_out = NULL;
	ret = rk_rga_userptr_shadow_layout(import->page_offset, import->size,
					   import->page_count,
					   dma_get_cache_alignment(),
					   ARCH_DMA_MINALIGN, &layout);
	if (ret)
		goto err_count;

	view = kzalloc(sizeof(*view), GFP_KERNEL);
	if (!view) {
		ret = -ENOMEM;
		goto err_count;
	}
	view->rga = import->rga;
	view->dma_dir = dma_dir;
	view->page_count = import->page_count;
	pages_size = array_size(view->page_count, sizeof(*view->pages));
	if (pages_size == SIZE_MAX) {
		ret = -EOVERFLOW;
		goto err_release;
	}
	view->pages = kvmemdup(import->pages, pages_size, GFP_KERNEL);
	if (!view->pages) {
		ret = -ENOMEM;
		goto err_release;
	}

	if (layout.collapsed) {
		ret = rk_rga_add_userptr_shadow(view, layout.head_index,
						layout.head_offset,
						layout.head_length, gfp);
		if (ret)
			goto err_release;
	} else {
		if (layout.head) {
			ret = rk_rga_add_userptr_shadow(view,
							layout.head_index,
							layout.head_offset,
							layout.head_length, gfp);
			if (ret)
				goto err_release;
		}
		if (layout.tail) {
			ret = rk_rga_add_userptr_shadow(view,
							layout.tail_index,
							layout.tail_offset,
							layout.tail_length, gfp);
			if (ret)
				goto err_release;
		}
	}

	view->shadow_head = layout.head;
	view->shadow_tail = layout.tail;
	if (view->shadow_head)
		atomic_inc(&view->rga->shadow_head_active_count);
	if (view->shadow_tail)
		atomic_inc(&view->rga->shadow_tail_active_count);
	*view_out = view;

	return 0;

err_release:
	rk_rga_userptr_view_release(view);
err_count:
	atomic_inc(&import->rga->shadow_setup_failure_count);
	return ret;
}

static void rk_rga_userptr_shadow_fill(struct rk_rga_userptr_view *view)
{
	for (u32 i = 0; i < view->shadow_count; i++) {
		struct rk_rga_userptr_shadow_page *shadow = &view->shadows[i];

		memcpy_page(shadow->shadow, shadow->offset, shadow->original,
			    shadow->offset, shadow->length);
		if (shadow->before)
			memcpy_page(shadow->before, shadow->offset,
				    shadow->shadow, shadow->offset,
				    shadow->length);
		atomic64_add(shadow->length, &view->rga->shadow_copy_to_bytes);
	}
}

/*
 * Give the user page only the bytes the engine changed.  A shadow covers all
 * of the buffer that falls in its page, while the task may own a few rows of
 * it: another job, or the CPU, can have written the rest since the shadow was
 * filled.  Bytes the engine rewrote with the value they had need no copy.
 */
static void rk_rga_userptr_shadow_drain(struct rk_rga_userptr_view *view)
{
	for (u32 i = 0; i < view->shadow_count; i++) {
		struct rk_rga_userptr_shadow_page *shadow = &view->shadows[i];
		u8 *original = kmap_local_page(shadow->original);
		u8 *copy = kmap_local_page(shadow->shadow);
		u8 *before = kmap_local_page(shadow->before);

		for (size_t b = shadow->offset;
		     b < shadow->offset + shadow->length; b++)
			if (copy[b] != before[b])
				WRITE_ONCE(original[b], copy[b]);
		kunmap_local(before);
		kunmap_local(copy);
		kunmap_local(original);
		atomic64_add(shadow->length, &view->rga->shadow_copy_from_bytes);
	}
}

static void rk_rga_unmap_userptr_iommu(struct rk_rga_service *rga,
				       struct iommu_domain *domain,
				       dma_addr_t iova, size_t iova_size,
				       unsigned int page_offset)
{
	dma_addr_t base = iova - page_offset;
	size_t unmapped;

	if (!domain || !iova_size)
		return;

	unmapped = iommu_unmap(domain, base, iova_size);
	if (unmapped != iova_size)
		pr_err("driver-owned IOMMU unmap short: iova=%pad size=%zu unmapped=%zu\n",
		       &base, iova_size, unmapped);

	rk_rga_free_iommu_iova(domain, base, iova_size);
	atomic_dec(&rga->route_b_active_count);
}

static void
rk_rga_sync_userptr_sgt(struct device *dev, struct sg_table *sgt,
			struct rk_rga_userptr_view *view, bool iommu_mapped,
			bool for_device);

static unsigned long
rk_rga_userptr_unmap_attrs(const struct rk_rga_userptr_view *view)
{
	return view && view->cpu_owned ? DMA_ATTR_SKIP_CPU_SYNC : 0;
}

static void rk_rga_unmap_userptr_sgt(struct rk_rga_service *rga,
				     struct device *dev, struct sg_table *sgt,
				     struct rk_rga_userptr_view *view,
				     struct iommu_domain *domain,
				     dma_addr_t iova, size_t iova_size,
				     unsigned int page_offset,
				     bool iommu_mapped)
{
	unsigned long attrs;

	if (!sgt)
		return;
	if (view && !view->cpu_owned)
		rk_rga_sync_userptr_sgt(dev, sgt, view, iommu_mapped, false);
	attrs = rk_rga_userptr_unmap_attrs(view);

	/*
	 * The two mappings are mutually exclusive: route B dropped the
	 * DMA-API mapping before programming its own IOVA, so unmapping it
	 * again here would be a second unmap of an already-released mapping.
	 */
	if (iommu_mapped)
		rk_rga_unmap_userptr_iommu(rga, domain, iova, iova_size,
					   page_offset);
	else
		dma_unmap_sgtable(dev, sgt,
				  view ? view->dma_dir : DMA_BIDIRECTIONAL,
				  attrs);

	sg_free_table(sgt);
	kfree(sgt);
	rk_rga_userptr_view_release(view);
}

static void rk_rga_import_init(struct rk_rga_import *import,
			       struct rk_rga_service *rga,
			       enum rk_rga_import_type type)
{
	INIT_LIST_HEAD(&import->service_node);
	mutex_init(&import->map_lock);
	refcount_set(&import->refs, 1);
	import->rga = rga;
	import->type = type;
	import->fd = -1;
	/*
	 * An import carries logical identity only. Its selected-core DMA address
	 * is installed by rk_rga_job_rebase_img_to_hw() after the core is powered.
	 * Keeping USERPTR consistent with DMA-BUF here prevents an import-time
	 * IOMMU mapping from bypassing that power-domain ordering.
	 */
	import->iova = (dma_addr_t)(unsigned long)import;
	/*
	 * Every caller zeroes the import first, but this field gates the
	 * mixed-provenance alias check, so make the conservative default
	 * structural rather than conventional.
	 */
	import->userptr_anon_backed = false;
}

static void rk_rga_import_register_locked(struct rk_rga_import *import)
{
	list_add_tail(&import->service_node, &import->rga->imports);
	import->service_linked = true;
}

static void rk_rga_import_destroy(struct rk_rga_import *import)
{
	struct rk_rga_service *rga = import->rga;

	mutex_lock(&rga->import_lock);
	if (import->service_linked) {
		list_del_init(&import->service_node);
		import->service_linked = false;
	}
	mutex_unlock(&rga->import_lock);

	if (import->type == RK_RGA_IMPORT_DMABUF) {
		if (import->dmabuf)
			dma_buf_put(import->dmabuf);
	} else if (import->type == RK_RGA_IMPORT_USERPTR) {
		if (import->pages) {
			unpin_user_pages_dirty_lock(import->pages,
						    import->pinned_pages,
						    true);
			kvfree(import->pages);
		}
		if (import->userptr_pages_charged)
			rk_rga_uncharge_userptr_pages(rga,
						      import->pinned_pages);
		kvfree(import->userptr_extents);
	}
	if (import->counted)
		atomic_dec(&rga->import_count);
	kfree(import);
}

static void rk_rga_import_put(struct rk_rga_import *import)
{
	if (refcount_dec_and_test(&import->refs))
		rk_rga_import_destroy(import);
}

static int rk_rga_import_dmabuf_fd(const struct rga_external_buffer *buffer,
				   int *fd)
{
	if (buffer->memory > INT_MAX)
		return -EINVAL;

	*fd = (int)buffer->memory;

	return 0;
}

static int rk_rga_import_dmabuf(struct rk_rga_service *rga,
				struct rga_external_buffer *buffer,
				struct rk_rga_import **import_out);
static int rk_rga_import_dmabuf_object(struct rk_rga_service *rga,
				       struct dma_buf *dmabuf, int fd,
				       struct rk_rga_import **import_out);
static int rk_rga_import_userptr(struct rk_rga_service *rga,
				 struct rga_external_buffer *buffer,
				 struct rk_rga_import **import_out);
static int rk_rga_import_buffer_size(const struct rga_external_buffer *buffer,
				     size_t *size);

static void rk_rga_request_clear_imports(struct rk_rga_request *request)
{
	for (u32 i = 0; i < request->import_count; i++)
		rk_rga_import_put(request->imports[i]);

	kfree(request->imports);
	request->imports = NULL;
	request->import_count = 0;
}

static void rk_rga_put_fence_array(struct dma_fence **fences, u32 fence_count)
{
	for (u32 i = 0; i < fence_count; i++)
		dma_fence_put(fences[i]);
	kfree(fences);
}

static void rk_rga_request_clear_fences(struct rk_rga_request *request)
{
	rk_rga_put_fence_array(request->acquire_fences,
			       request->acquire_fence_count);
	request->acquire_fences = NULL;
	request->acquire_fence_count = 0;
}

static void rk_rga_request_clear_gauss(struct rk_rga_request *request)
{
	kfree(request->gauss_coeffs);
	request->gauss_coeffs = NULL;
}

static void rk_rga_request_free(void *ptr)
{
	struct rk_rga_request *request = ptr;

	kfree(request->task_imports);
	rk_rga_request_clear_imports(request);
	rk_rga_request_clear_fences(request);
	rk_rga_request_clear_gauss(request);
	kfree(request->tasks);
	kfree(request);
}

static bool rk_rga_request_remove_free(struct rk_rga_session *session, __u32 id)
{
	struct rk_rga_request *request;

	mutex_lock(&session->lock);
	request = idr_remove(&session->requests, id);
	mutex_unlock(&session->lock);
	if (!request)
		return false;

	rk_rga_request_free(request);
	return true;
}

static int rk_rga_row_layout(u32 width, u32 height, size_t multiplier,
			     size_t divisor, size_t *stride, size_t *size)
{
	size_t bytes;

	if (!width || !height || !divisor)
		return -EINVAL;
	if (check_mul_overflow((size_t)width, multiplier, &bytes))
		return -EOVERFLOW;

	*stride = DIV_ROUND_UP(bytes, divisor);
	if (!*stride)
		return -EINVAL;
	if (check_mul_overflow(*stride, (size_t)height, size))
		return -EOVERFLOW;

	return 0;
}

static int rk_rga_yuv10_plane_layout(const struct rga_img_info_t *img,
				     u32 height, size_t *stride, size_t *size)
{
	/*
	 * 10-bit vir_w is the BYTE stride: the legacy BSP ABI contract
	 * ("width_stride equals byte_stride") that librga and the JeffyCN
	 * GStreamer plugin rely on, and that both the RGA2 and RGA3 register
	 * writers here already program literally (pixel_width 1).
	 *
	 * This holds for RASTER and TILE alike. The BSP derives both strides
	 * from vir_w * pixel_width (rga3_reg_info.c), and pixel_width stays 1
	 * for every 10-bit format -- the extra * 8 in the TILE expression is
	 * the eight-lines-per-tile-block factor, not a pixel-depth scale. Its
	 * rga_convert_addr() likewise offsets the UV plane by a flat
	 * vir_w * vir_h for every mode. Only the compressed modes carry a
	 * pixel-count vir_w, and they never reach here: rk_rga_img_layout()
	 * dispatches FBC/RKFBC/AFBC32x8 to their own layout helpers first.
	 */
	return rk_rga_row_layout(img->vir_w, height, 1, 1, stride, size);
}

static int rk_rga_bpp_layout_size(const struct rga_img_info_t *img,
				  u8 shift, size_t *stride, size_t *size)
{
	size_t bytes;

	bytes = DIV_ROUND_UP((u32)img->vir_w, 1U << shift);
	*stride = ALIGN(bytes, 4);
	if (!*stride)
		return -EINVAL;
	if (check_mul_overflow(*stride, (size_t)img->vir_h, size))
		return -EOVERFLOW;

	if (!*size)
		return -EINVAL;

	return 0;
}

static int rk_rga_fbc_strides(const struct rga_img_info_t *img,
			      u32 *header_stride, u32 *payload_stride)
{
	u32 aligned_w = ALIGN((u32)img->vir_w, 16);

	*header_stride = aligned_w >> 2;

	switch (img->format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_BGRX_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_XRGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XBGR_8888:
		*payload_stride = aligned_w;
		return 0;
	case RK_RGA_FORMAT_RGB_888:
	case RK_RGA_FORMAT_BGR_888:
		*payload_stride = (aligned_w >> 2) * 3;
		return 0;
	case RK_RGA_FORMAT_RGB_565:
	case RK_RGA_FORMAT_BGR_565:
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		*payload_stride = aligned_w >> 1;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_SP:
		*payload_stride = (aligned_w >> 3) * 3;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		*payload_stride = (aligned_w >> 3) * 5;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int rk_rga_fbc_layout(const struct rga_img_info_t *img,
			     struct rk_rga_img_layout *layout)
{
	size_t header_words;
	size_t payload_words;
	size_t header_size;
	size_t payload_size;
	u32 header_stride;
	u32 payload_stride;
	u32 aligned_h = ALIGN((u32)img->vir_h, 16);
	int ret;

	ret = rk_rga_fbc_strides(img, &header_stride, &payload_stride);
	if (ret)
		return ret;

	if (check_mul_overflow((size_t)header_stride, (size_t)aligned_h,
			       &header_words))
		return -EOVERFLOW;
	header_size = header_words >> 2;

	if (check_mul_overflow((size_t)payload_stride, (size_t)aligned_h,
			       &payload_words) ||
	    check_mul_overflow(payload_words, (size_t)4, &payload_size))
		return -EOVERFLOW;

	if (check_add_overflow(header_size, payload_size,
			       &layout->total_size))
		return -EOVERFLOW;

	layout->yrgb_size = layout->total_size;

	return layout->total_size ? 0 : -EINVAL;
}

/*
 * Deprecated RGA2-Pro compressed-source helpers. They stay isolated so their
 * planned removal does not affect the normal RK3588 RGA2-Enhance/RGA3 paths.
 */

static u32 rk_rga_rkfbc_head_stride(const struct rga_img_info_t *img)
{
	return (ALIGN((u32)img->vir_w, 64) / 64) * 4;
}

static u32 rk_rga_afbc32x8_head_stride(const struct rga_img_info_t *img)
{
	return (ALIGN((u32)img->vir_w, 32) / 32) * 4;
}

static int rk_rga_rkfbc_layout(const struct rga_img_info_t *img,
			       struct rk_rga_img_layout *layout)
{
	size_t header_rows;
	size_t header_words;
	size_t header_size;
	u32 header_stride;

	header_stride = rk_rga_rkfbc_head_stride(img);
	header_rows = DIV_ROUND_UP((u32)img->vir_h, 4);
	if (check_mul_overflow((size_t)header_stride, header_rows,
			       &header_words) ||
	    check_mul_overflow(header_words, sizeof(u32), &header_size))
		return -EOVERFLOW;

	layout->yrgb_size = header_size;
	layout->total_size = header_size;

	return layout->total_size ? 0 : -EINVAL;
}

static int rk_rga_afbc32x8_layout(const struct rga_img_info_t *img,
				  struct rk_rga_img_layout *layout)
{
	size_t header_rows;
	size_t header_words;
	size_t header_size;
	u32 header_stride;

	header_stride = rk_rga_afbc32x8_head_stride(img);
	header_rows = DIV_ROUND_UP((u32)img->vir_h, 8);
	if (check_mul_overflow((size_t)header_stride, header_rows,
			       &header_words) ||
	    check_mul_overflow(header_words, sizeof(u32), &header_size))
		return -EOVERFLOW;

	layout->yrgb_size = header_size;
	layout->total_size = header_size;

	return layout->total_size ? 0 : -EINVAL;
}

static bool rk_rga_img_single_buffer_compressed(const struct rga_img_info_t *img)
{
	return img->rd_mode == RK_RGA_FBC_MODE ||
	       img->rd_mode == RK_RGA_RKFBC_MODE ||
	       img->rd_mode == RK_RGA_AFBC32X8_MODE;
}

static int rk_rga_img_layout(const struct rga_img_info_t *img,
			     struct rk_rga_img_layout *layout)
{
	size_t total;
	u32 chroma_h;
	int ret;

	if (!img->vir_w || !img->vir_h)
		return -EINVAL;

	memset(layout, 0, sizeof(*layout));

	if (img->rd_mode == RK_RGA_FBC_MODE)
		return rk_rga_fbc_layout(img, layout);
	if (img->rd_mode == RK_RGA_RKFBC_MODE)
		return rk_rga_rkfbc_layout(img, layout);
	if (img->rd_mode == RK_RGA_AFBC32X8_MODE)
		return rk_rga_afbc32x8_layout(img, layout);

	switch (img->format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_BGRX_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_XRGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XBGR_8888:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 4, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_RGB_888:
	case RK_RGA_FORMAT_BGR_888:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 3, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_RGB_565:
	case RK_RGA_FORMAT_RGBA_5551:
	case RK_RGA_FORMAT_RGBA_4444:
	case RK_RGA_FORMAT_BGR_565:
	case RK_RGA_FORMAT_BGRA_5551:
	case RK_RGA_FORMAT_BGRA_4444:
	case RK_RGA_FORMAT_ARGB_5551:
	case RK_RGA_FORMAT_ARGB_4444:
	case RK_RGA_FORMAT_ABGR_5551:
	case RK_RGA_FORMAT_ABGR_4444:
	case RK_RGA_FORMAT_YVYU_422:
	case RK_RGA_FORMAT_VYUY_422:
	case RK_RGA_FORMAT_YUYV_422:
	case RK_RGA_FORMAT_UYVY_422:
	case RK_RGA_FORMAT_YVYU_420:
	case RK_RGA_FORMAT_VYUY_420:
	case RK_RGA_FORMAT_YUYV_420:
	case RK_RGA_FORMAT_UYVY_420:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 2, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_YCBCR_444_SP:
	case RK_RGA_FORMAT_YCRCB_444_SP:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		if (ret)
			break;
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 2, 1,
					&layout->uv_stride, &layout->uv_size);
		break;
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		if (ret)
			break;
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 1,
					&layout->uv_stride, &layout->uv_size);
		break;
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		ret = rk_rga_yuv10_plane_layout(img, img->vir_h,
						&layout->yrgb_stride,
						&layout->yrgb_size);
		if (ret)
			break;
		/* 422 chroma plane is byte-for-byte the size of the Y plane. */
		layout->uv_stride = layout->yrgb_stride;
		layout->uv_size = layout->yrgb_size;
		break;
	case RK_RGA_FORMAT_YCBCR_422_P:
	case RK_RGA_FORMAT_YCRCB_422_P:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		if (ret)
			break;
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 2,
					&layout->uv_stride, &layout->uv_size);
		if (ret)
			break;
		layout->v_stride = layout->uv_stride;
		layout->v_size = layout->uv_size;
		break;
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_SP:
		chroma_h = DIV_ROUND_UP((u32)img->vir_h, 2);
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		if (ret)
			break;
		ret = rk_rga_row_layout(img->vir_w, chroma_h, 1, 1,
					&layout->uv_stride, &layout->uv_size);
		break;
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		chroma_h = DIV_ROUND_UP((u32)img->vir_h, 2);
		ret = rk_rga_yuv10_plane_layout(img, img->vir_h,
						&layout->yrgb_stride,
						&layout->yrgb_size);
		if (ret)
			break;
		ret = rk_rga_yuv10_plane_layout(img, chroma_h,
						&layout->uv_stride,
						&layout->uv_size);
		break;
	case RK_RGA_FORMAT_YCBCR_420_P:
	case RK_RGA_FORMAT_YCRCB_420_P:
		chroma_h = DIV_ROUND_UP((u32)img->vir_h, 2);
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		if (ret)
			break;
		ret = rk_rga_row_layout(img->vir_w, chroma_h, 1, 2,
					&layout->uv_stride, &layout->uv_size);
		if (ret)
			break;
		layout->v_stride = layout->uv_stride;
		layout->v_size = layout->uv_size;
		break;
	case RK_RGA_FORMAT_BPP8:
		ret = rk_rga_bpp_layout_size(img, 0, &layout->yrgb_stride,
					     &layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_YCBCR_400:
	case RK_RGA_FORMAT_A8:
	case RK_RGA_FORMAT_Y8:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 1,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_BPP4:
		ret = rk_rga_bpp_layout_size(img, 1, &layout->yrgb_stride,
					     &layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_Y4:
		ret = rk_rga_row_layout(img->vir_w, img->vir_h, 1, 2,
					&layout->yrgb_stride,
					&layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_BPP2:
		ret = rk_rga_bpp_layout_size(img, 2, &layout->yrgb_stride,
					     &layout->yrgb_size);
		break;
	case RK_RGA_FORMAT_BPP1:
		ret = rk_rga_bpp_layout_size(img, 3, &layout->yrgb_stride,
					     &layout->yrgb_size);
		break;
	default:
		return -EINVAL;
	}
	if (ret)
		return ret;

	if (check_add_overflow(layout->yrgb_size, layout->uv_size, &total))
		return -EOVERFLOW;
	if (check_add_overflow(total, layout->v_size, &layout->total_size))
		return -EOVERFLOW;
	if (!layout->total_size)
		return -EINVAL;

	return 0;
}

static bool rk_rga_format_is_yuv10(u32 format);
static bool rk_rga_img_yuv10_compact(const struct rga_img_info_t *img);

static int
rk_rga_validate_virtual_row_strides(const struct rga_img_info_t *img)
{
	struct rga_img_info_t raster = *img;
	struct rk_rga_img_layout layout;
	int ret;

	if (rk_rga_format_is_yuv10(img->format)) {
		size_t bytes;
		u32 act_end;

		if (rk_rga_img_single_buffer_compressed(img)) {
			/*
			 * Only the compressed modes carry a pixel-count
			 * vir_w: their payload strides apply the format's
			 * bytes-per-pixel to it. Bound the uncompressed byte
			 * rows the capability describes.
			 */
			if (rk_rga_img_yuv10_compact(img))
				bytes = DIV_ROUND_UP((size_t)img->vir_w * 10,
						     8);
			else
				bytes = (size_t)img->vir_w * 2;
			return bytes > RK_RGA_MAX_BYTE_STRIDE ? -EINVAL : 0;
		}

		/*
		 * RASTER and TILE 10-bit vir_w is the BYTE stride (legacy
		 * BSP ABI).
		 * The generic act/vir comparison in the per-core validators
		 * compares pixels against bytes for these images, so
		 * additionally require the active window's rows, in bytes,
		 * to fit inside the byte stride.
		 */
		if (check_add_overflow((u32)img->x_offset, (u32)img->act_w,
				       &act_end))
			return -EOVERFLOW;
		if (rk_rga_img_yuv10_compact(img))
			bytes = DIV_ROUND_UP((size_t)act_end * 10, 8);
		else
			bytes = (size_t)act_end * 2;
		if (bytes > img->vir_w)
			return -EINVAL;

		return img->vir_w > RK_RGA_MAX_BYTE_STRIDE ? -EINVAL : 0;
	}

	/*
	 * The capability is an uncompressed byte-row limit even when the
	 * selected storage mode is FBC or TILE.
	 */
	raster.rd_mode = RK_RGA_RASTER_MODE;
	ret = rk_rga_img_layout(&raster, &layout);
	if (ret)
		return ret;

	if (layout.yrgb_stride > RK_RGA_MAX_BYTE_STRIDE ||
	    layout.uv_stride > RK_RGA_MAX_BYTE_STRIDE ||
	    layout.v_stride > RK_RGA_MAX_BYTE_STRIDE)
		return -EINVAL;

	return 0;
}

static int rk_rga_addr_add_size(__u64 base, size_t offset, __u64 *addr)
{
	if (check_add_overflow(base, (__u64)offset, addr))
		return -EOVERFLOW;

	return 0;
}

static struct rk_rga_import *
rk_rga_find_dmabuf_object_import(struct rk_rga_import **imports,
				 u32 import_count,
				 const struct dma_buf *dmabuf);
static struct rk_rga_import *
rk_rga_find_dmabuf_import(struct rk_rga_import **imports, u32 import_count,
			  const struct rk_rga_import *candidate);
static int
rk_rga_find_userptr_import(struct rk_rga_import **imports, u32 import_count,
			   const struct rk_rga_import *candidate,
			   struct rk_rga_import **import_out);
static int
rk_rga_check_alias_provenance(struct rk_rga_import **imports,
			      u32 import_count,
			      const struct rk_rga_import *candidate);

static int rk_rga_resolve_handle_locked(struct rk_rga_session *session,
					__u64 handle, size_t required_size,
					__u64 *addr,
					struct rk_rga_import **imports,
					u32 *import_count)
{
	struct rk_rga_import *import;
	struct rk_rga_import *canonical = NULL;
	int ret;

	if (!handle)
		return 0;

	if (handle > INT_MAX)
		return -EINVAL;

	import = idr_find(&session->imports, (int)handle);
	if (!import)
		return -EINVAL;
	if (required_size && import->size < required_size)
		return -EINVAL;

	ret = rk_rga_check_alias_provenance(imports, *import_count, import);
	if (ret)
		return ret;

	if (import->type == RK_RGA_IMPORT_DMABUF) {
		canonical = rk_rga_find_dmabuf_import(imports, *import_count,
						      import);
	} else if (import->type == RK_RGA_IMPORT_USERPTR) {
		ret = rk_rga_find_userptr_import(imports, *import_count,
						 import, &canonical);
		if (ret)
			return ret;
	}
	if (!canonical)
		canonical = import;

	refcount_inc(&canonical->refs);
	imports[*import_count] = canonical;
	(*import_count)++;
	*addr = canonical->iova;

	return 0;
}

static int rk_rga_materialize_img_import(struct rga_img_info_t *img,
					 struct rk_rga_import *import,
					 struct rk_rga_import **imports,
					 u32 *import_count)
{
	struct rk_rga_img_layout layout;
	int ret;

	__u64 yrgb_addr = import->iova;
	__u64 uv_addr = 0;
	__u64 v_addr = 0;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;
	if (import->size < layout.total_size)
		return -EINVAL;

	/*
	 * Resolve every plane address before taking ownership of the import.
	 * The caller drops its own reference to the import on our error return,
	 * so appending it to imports[] up front would let that reference be
	 * released twice once the plane arithmetic below fails.
	 */
	if (rk_rga_img_single_buffer_compressed(img)) {
		uv_addr = yrgb_addr;
	} else if (layout.uv_size) {
		ret = rk_rga_addr_add_size(yrgb_addr, layout.yrgb_size,
					   &uv_addr);
		if (ret)
			return ret;
		if (layout.v_size) {
			ret = rk_rga_addr_add_size(uv_addr, layout.uv_size,
						   &v_addr);
			if (ret)
				return ret;
		}
	}

	imports[*import_count] = import;
	(*import_count)++;

	img->yrgb_addr = yrgb_addr;
	img->uv_addr = uv_addr;
	img->v_addr = v_addr;

	return 0;
}

static struct rk_rga_import *
rk_rga_find_dmabuf_object_import(struct rk_rga_import **imports,
				 u32 import_count,
				 const struct dma_buf *dmabuf)
{
	u32 i;

	for (i = 0; i < import_count; i++) {
		if (imports[i]->type == RK_RGA_IMPORT_DMABUF &&
		    imports[i]->dmabuf == dmabuf)
			return imports[i];
	}

	return NULL;
}

static int rk_rga_dmabuf_extent_cmp(const void *left, const void *right)
{
	const struct rk_rga_dmabuf_extent *a = left;
	const struct rk_rga_dmabuf_extent *b = right;

	if (a->start != b->start)
		return a->start < b->start ? -1 : 1;
	if (a->logical_offset != b->logical_offset)
		return a->logical_offset < b->logical_offset ? -1 : 1;
	if (a->length != b->length)
		return a->length < b->length ? -1 : 1;

	return 0;
}

static bool
rk_rga_dmabuf_extents_self_overlap(
	const struct rk_rga_dmabuf_extent *extents,
	unsigned int extent_count)
{
	unsigned int i;

	for (i = 1; i < extent_count; i++) {
		const struct rk_rga_dmabuf_extent *previous = &extents[i - 1];
		const struct rk_rga_dmabuf_extent *current_extent = &extents[i];
		u64 previous_end = (u64)previous->start + previous->length;

		if (previous_end > current_extent->start)
			return true;
	}

	return false;
}

static int
rk_rga_dmabuf_build_extents(struct device *dev, struct sg_table *sgt,
			    size_t size,
			    struct rk_rga_dmabuf_extent **extents_out,
			    unsigned int *extent_count_out)
{
	struct rk_rga_dmabuf_extent *extents;
	struct scatterlist *sg;
	struct iommu_domain *domain;
	size_t remaining;
	size_t logical = 0;
	size_t capacity;
	size_t span;
	unsigned int i;
	u32 count = 0;

	if (!dev || !sgt || !sgt->sgl || !sgt->nents || !size ||
	    !extents_out || !extent_count_out)
		return -EINVAL;
	if (size > U32_MAX)
		return -EOVERFLOW;
	*extents_out = NULL;
	*extent_count_out = 0;

	/*
	 * Record the targets of the exact attachment used by this job. They
	 * remain stable until that attachment is unmapped, so they are sound
	 * for detecting hardware-visible aliases between this job's mappings.
	 * They are deliberately not retained as DMA-BUF object provenance:
	 * another attachment can use a different IOVA, bounce buffer, or
	 * exporter-specific staging allocation for the same logical object.
	 */
	domain = iommu_get_domain_for_dev(dev);
	if (!domain) {
		extents = kvmalloc_array(sgt->nents, sizeof(*extents),
					 GFP_KERNEL);
		if (!extents)
			return -ENOMEM;
		remaining = size;
		for_each_sgtable_dma_sg(sgt, sg, i) {
			dma_addr_t addr = sg_dma_address(sg);
			size_t dma_len = sg_dma_len(sg);
			size_t length = min(remaining, dma_len);
			u64 end;

			if (!dma_len || !length ||
			    check_add_overflow((u64)addr, (u64)length, &end) ||
			    logical > U32_MAX || length > U32_MAX)
				goto invalid;
			if (count &&
			    (u64)extents[count - 1].start +
				    extents[count - 1].length == addr &&
			    (u64)extents[count - 1].logical_offset +
				    extents[count - 1].length == logical &&
			    length <= U32_MAX - extents[count - 1].length) {
				extents[count - 1].length += length;
			} else {
				extents[count++] = (struct rk_rga_dmabuf_extent) {
					.start = addr,
					.logical_offset = logical,
					.length = length,
				};
			}
			logical += length;
			remaining -= length;
			if (!remaining)
				break;
		}
		if (remaining)
			goto invalid;
		sort(extents, count, sizeof(*extents),
		     rk_rga_dmabuf_extent_cmp, NULL);
		if (rk_rga_dmabuf_extents_self_overlap(extents, count))
			goto unsupported;
		*extents_out = extents;
		*extent_count_out = count;
		return 0;
	}

	remaining = size;
	capacity = 0;
	for_each_sgtable_dma_sg(sgt, sg, i) {
		size_t dma_len = sg_dma_len(sg);
		size_t length = min(remaining, dma_len);
		size_t pages;

		if (!dma_len || !length ||
		    check_add_overflow((size_t)offset_in_page(
					       sg_dma_address(sg)),
				       length, &span))
			return -EINVAL;
		pages = DIV_ROUND_UP(span, PAGE_SIZE);
		if (check_add_overflow(capacity, pages, &capacity))
			return -EOVERFLOW;
		remaining -= length;
		if (!remaining)
			break;
	}
	if (remaining || !capacity)
		return -EINVAL;
	if (capacity > UINT_MAX)
		return -EOVERFLOW;
	extents = kvmalloc_array(capacity, sizeof(*extents), GFP_KERNEL);
	if (!extents)
		return -ENOMEM;

	remaining = size;
	count = 0;
	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t target_iova = sg_dma_address(sg);
		size_t sg_remaining = min(remaining, (size_t)sg_dma_len(sg));

		while (sg_remaining) {
			phys_addr_t phys = iommu_iova_to_phys(domain, target_iova);
			size_t length;

			/* Zero is the IOMMU API's unmapped result. */
			if (!phys)
				goto unsupported;
			length = min3(sg_remaining,
				      (size_t)PAGE_SIZE -
					      offset_in_page(target_iova),
				      (size_t)PAGE_SIZE - offset_in_page(phys));
			if (!length || logical > U32_MAX || length > U32_MAX)
				goto invalid;

			if (count &&
			    (u64)extents[count - 1].start +
				    extents[count - 1].length == phys &&
			    (u64)extents[count - 1].logical_offset +
				    extents[count - 1].length == logical &&
			    length <= U32_MAX -
				      extents[count - 1].length) {
				extents[count - 1].length += length;
			} else {
				if (WARN_ON_ONCE(count >= capacity))
					goto invalid;
				extents[count++] =
					(struct rk_rga_dmabuf_extent) {
						.start = phys,
						.logical_offset = logical,
						.length = length,
					};
			}
			logical += length;
			remaining -= length;
			sg_remaining -= length;
			target_iova += length;
		}
		if (!remaining)
			break;
	}
	if (remaining)
		goto invalid;

	sort(extents, count, sizeof(*extents),
	     rk_rga_dmabuf_extent_cmp, NULL);
	if (rk_rga_dmabuf_extents_self_overlap(extents, count))
		goto unsupported;

	*extents_out = extents;
	*extent_count_out = count;

	return 0;

invalid:
	kvfree(extents);
	return -EINVAL;
unsupported:
	kvfree(extents);
	return -EOPNOTSUPP;
}

static bool
rk_rga_dmabuf_extents_overlap(const struct rk_rga_dmabuf_extent *a_extents,
			      unsigned int a_count,
			      const struct rk_rga_dmabuf_extent *b_extents,
			      unsigned int b_count)
{
	unsigned int a_index = 0;
	unsigned int b_index = 0;

	while (a_index < a_count && b_index < b_count) {
		const struct rk_rga_dmabuf_extent *a_extent =
			&a_extents[a_index];
		const struct rk_rga_dmabuf_extent *b_extent =
			&b_extents[b_index];
		u64 a_end = (u64)a_extent->start + a_extent->length;
		u64 b_end = (u64)b_extent->start + b_extent->length;

		if (a_end <= b_extent->start) {
			a_index++;
			continue;
		}
		if (b_end <= a_extent->start) {
			b_index++;
			continue;
		}

		return true;
	}

	return false;
}

static struct rk_rga_import *
rk_rga_find_dmabuf_import(struct rk_rga_import **imports, u32 import_count,
			  const struct rk_rga_import *candidate)
{
	u32 i;

	for (i = 0; i < import_count; i++) {
		if (imports[i]->type != RK_RGA_IMPORT_DMABUF)
			continue;
		if (imports[i]->dmabuf == candidate->dmabuf)
			return imports[i];
	}

	return NULL;
}

static int rk_rga_userptr_extent_cmp(const void *left, const void *right)
{
	const struct rk_rga_userptr_extent *a = left;
	const struct rk_rga_userptr_extent *b = right;
	unsigned long a_page = (unsigned long)a->page;
	unsigned long b_page = (unsigned long)b->page;

	if (a_page != b_page)
		return a_page < b_page ? -1 : 1;
	if (a->offset != b->offset)
		return a->offset < b->offset ? -1 : 1;
	if (a->length != b->length)
		return a->length < b->length ? -1 : 1;

	return 0;
}

static bool
rk_rga_physical_extents_self_overlap(
	const struct rk_rga_userptr_extent *extents,
	unsigned int extent_count)
{
	unsigned int i;

	for (i = 1; i < extent_count; i++) {
		const struct rk_rga_userptr_extent *previous = &extents[i - 1];
		const struct rk_rga_userptr_extent *current_extent = &extents[i];
		u64 previous_end;

		if (previous->page != current_extent->page)
			continue;

		previous_end = (u64)previous->offset + previous->length;
		if (previous_end > current_extent->offset)
			return true;
	}

	return false;
}

static int rk_rga_userptr_build_extents(struct rk_rga_import *import)
{
	struct rk_rga_userptr_extent *extents;
	size_t remaining;
	u32 offset;
	u32 i;

	if (import->type != RK_RGA_IMPORT_USERPTR || !import->pages ||
	    !import->page_count || !import->size ||
	    import->page_offset >= PAGE_SIZE || import->userptr_extents ||
	    import->userptr_extent_count)
		return -EINVAL;

	/*
	 * One extent per pinned page, from a page count the caller's u32
	 * buffer size chose. At 16 bytes per extent this passes MAX_PAGE_ORDER
	 * sooner than the pages[] array in rk_rga_import_userptr() does, and
	 * that one already documents why a contiguous allocation here would
	 * WARN rather than fail cleanly. Same reasoning, same fallback.
	 */
	extents = kvcalloc(import->page_count, sizeof(*extents), GFP_KERNEL);
	if (!extents)
		return -ENOMEM;

	remaining = import->size;
	offset = import->page_offset;
	for (i = 0; i < import->page_count; i++) {
		size_t length;

		if (!remaining)
			goto invalid;
		length = min_t(size_t, remaining, PAGE_SIZE - offset);
		if (!length)
			goto invalid;

		extents[i].page = import->pages[i];
		extents[i].offset = offset;
		extents[i].length = length;
		remaining -= length;
		offset = 0;
	}
	if (remaining)
		goto invalid;

	sort(extents, import->page_count, sizeof(*extents),
	     rk_rga_userptr_extent_cmp, NULL);
	if (rk_rga_physical_extents_self_overlap(extents,
						 import->page_count)) {
		kvfree(extents);
		return -EOPNOTSUPP;
	}
	import->userptr_extents = extents;
	import->userptr_extent_count = import->page_count;

	return 0;

invalid:
	kvfree(extents);
	return -EINVAL;
}

static bool
rk_rga_userptr_backing_equal(const struct rk_rga_import *a,
			     const struct rk_rga_import *b)
{
	u32 i;

	if (a->size != b->size || a->page_offset != b->page_offset ||
	    a->page_count != b->page_count)
		return false;

	for (i = 0; i < a->page_count; i++) {
		if (a->pages[i] != b->pages[i])
			return false;
	}

	return true;
}

static bool
rk_rga_physical_extents_overlap(const struct rk_rga_userptr_extent *a_extents,
				unsigned int a_extent_count,
				const struct rk_rga_userptr_extent *b_extents,
				unsigned int b_extent_count)
{
	unsigned int a_index = 0;
	unsigned int b_index = 0;

	while (a_index < a_extent_count && b_index < b_extent_count) {
		const struct rk_rga_userptr_extent *a_extent =
			&a_extents[a_index];
		const struct rk_rga_userptr_extent *b_extent =
			&b_extents[b_index];
		unsigned long a_page = (unsigned long)a_extent->page;
		unsigned long b_page = (unsigned long)b_extent->page;
		u32 a_end;
		u32 b_end;

		if (a_page < b_page) {
			a_index++;
			continue;
		}
		if (a_page > b_page) {
			b_index++;
			continue;
		}

		a_end = a_extent->offset + a_extent->length;
		b_end = b_extent->offset + b_extent->length;
		if (a_end <= b_extent->offset) {
			a_index++;
			continue;
		}
		if (b_end <= a_extent->offset) {
			b_index++;
			continue;
		}

		return true;
	}

	return false;
}

static bool
rk_rga_userptr_backing_overlaps(const struct rk_rga_import *a,
				const struct rk_rga_import *b)
{
	return rk_rga_physical_extents_overlap(a->userptr_extents,
					       a->userptr_extent_count,
					       b->userptr_extents,
					       b->userptr_extent_count);
}

/*
 * A USERPTR and a DMA-BUF in one job can only be the same memory if the
 * USERPTR pin landed on pages some exporter also owns.
 * rk_rga_userptr_pages_are_anon() recorded whether every pinned page is
 * anonymous; no DMA-BUF exporter reachable on this platform hands out
 * anonymous pages, so such a pair cannot alias here and the job may proceed.
 * See that function for the exact scope of that claim.  Everything else --
 * any non-anonymous USERPTR, or a pairing this does not model -- keeps
 * failing closed.
 */
static bool
rk_rga_cross_type_alias_possible(const struct rk_rga_import *a,
				 const struct rk_rga_import *b)
{
	const struct rk_rga_import *userptr;

	if (a->type == RK_RGA_IMPORT_USERPTR &&
	    b->type == RK_RGA_IMPORT_DMABUF)
		userptr = a;
	else if (a->type == RK_RGA_IMPORT_DMABUF &&
		 b->type == RK_RGA_IMPORT_USERPTR)
		userptr = b;
	else
		return true;

	return !userptr->userptr_anon_backed;
}

static int
rk_rga_check_alias_provenance(struct rk_rga_import **imports,
			      u32 import_count,
			      const struct rk_rga_import *candidate)
{
	u32 i;

	if (!candidate)
		return -EINVAL;

	for (i = 0; i < import_count; i++) {
		struct rk_rga_import *import = imports[i];

		if (!import)
			return -EINVAL;
		if (import->type == candidate->type) {
			if (candidate->type != RK_RGA_IMPORT_DMABUF ||
			    import->dmabuf == candidate->dmabuf)
				continue;
			/*
			 * Distinct DMA-BUF objects do not have a generic,
			 * exporter-independent backing identity. Their exact
			 * per-job device mappings are checked before execution.
			 */
			continue;
		}

		/*
		 * DMA-BUF deliberately hides the attachment's struct pages from
		 * importers, so mixed DMA-BUF/USERPTR physical aliasing cannot be
		 * established through the public API. Fail closed for mixed
		 * provenance unless the USERPTR side is provably anonymous, which
		 * no DMA-BUF mapping can be. Same-type aliases are handled by
		 * exact per-job DMA targets or the explicitly pinned USERPTR
		 * page lists.
		 */
		if (rk_rga_cross_type_alias_possible(import, candidate))
			return -EOPNOTSUPP;
	}

	return 0;
}

static int
rk_rga_find_userptr_import(struct rk_rga_import **imports, u32 import_count,
			   const struct rk_rga_import *candidate,
			   struct rk_rga_import **import_out)
{
	u32 i;

	*import_out = NULL;
	if (!candidate || candidate->type != RK_RGA_IMPORT_USERPTR ||
	    !candidate->pages || !candidate->userptr_extents ||
	    !candidate->page_count || !candidate->userptr_extent_count)
		return -EINVAL;

	for (i = 0; i < import_count; i++) {
		struct rk_rga_import *import = imports[i];

		if (import->type != RK_RGA_IMPORT_USERPTR)
			continue;
		if (!import->pages || !import->userptr_extents ||
		    !import->page_count || !import->userptr_extent_count)
			return -EINVAL;

		if (rk_rga_userptr_backing_equal(import, candidate)) {
			*import_out = import;
			return 0;
		}
	}

	return 0;
}

static int
rk_rga_materialize_existing_import(struct rga_img_info_t *img,
				   struct rk_rga_import *import,
				   struct rk_rga_import **imports,
				   u32 *import_count)
{
	int ret;

	mutex_lock(&import->map_lock);
	refcount_inc(&import->refs);
	mutex_unlock(&import->map_lock);
	ret = rk_rga_materialize_img_import(img, import, imports,
					    import_count);
	if (ret)
		rk_rga_import_put(import);

	return ret;
}

static bool rk_rga_direct_img_uses_mmu(const struct rga_req *task,
				       const struct rga_img_info_t *img)
{
	u32 flags = task->mmu_info.mmu_flag;

	if (img == &task->src)
		return flags & RK_RGA_MMU_SRC0;
	if (img == &task->dst)
		return flags & RK_RGA_MMU_DST;

	return flags & (RK_RGA_MMU_SRC1 | RK_RGA_MMU_ELSE);
}

enum rk_rga_direct_img_mem_type {
	RK_RGA_DIRECT_IMG_INVALID,
	RK_RGA_DIRECT_IMG_DMABUF,
	RK_RGA_DIRECT_IMG_USERPTR,
	RK_RGA_DIRECT_IMG_UNSUPPORTED_PHYS,
};

static enum rk_rga_direct_img_mem_type
rk_rga_classify_direct_img(const struct rga_req *task,
			   const struct rga_img_info_t *img)
{
	if (!rk_rga_direct_img_uses_mmu(task, img)) {
		if (!img->yrgb_addr && !img->uv_addr && !img->v_addr)
			return RK_RGA_DIRECT_IMG_INVALID;
		return RK_RGA_DIRECT_IMG_UNSUPPORTED_PHYS;
	}

	if (img->yrgb_addr && img->yrgb_addr <= INT_MAX)
		return RK_RGA_DIRECT_IMG_DMABUF;
	if (img->yrgb_addr || img->uv_addr)
		return RK_RGA_DIRECT_IMG_USERPTR;

	return RK_RGA_DIRECT_IMG_INVALID;
}

/*
 * True when the wire request rotates by 90 or 270 degrees, by the same rule
 * rk_rga2_decode_transform() uses to set rot_90. Per-image rotate modes are
 * refused by both validators; report no swap for them so the preflight
 * checks the raw window and leaves the refusal to the validators.
 */
static bool rk_rga_task_rotates_90(const struct rga_req *task)
{
	if (task->src.rotate_mode || task->dst.rotate_mode)
		return false;

	return (task->rotate_mode & 0x0f) == 1 && task->cosa == 0 &&
	       (task->sina == 65536 || task->sina == -65536);
}

static int rk_rga_preflight_direct_img(const struct rga_req *task,
				       const struct rga_img_info_t *img,
				       bool required)
{
	struct rga_img_info_t canvas = *img;
	struct rk_rga_img_layout layout;
	u32 right;
	u32 bottom;
	int ret;

	switch (rk_rga_classify_direct_img(task, img)) {
	case RK_RGA_DIRECT_IMG_INVALID:
		return required ? -EINVAL : 0;
	case RK_RGA_DIRECT_IMG_UNSUPPORTED_PHYS:
		return -EOPNOTSUPP;
	case RK_RGA_DIRECT_IMG_DMABUF:
	case RK_RGA_DIRECT_IMG_USERPTR:
		break;
	}

	/*
	 * librga's legacy transform path submits a 90/270-degree destination
	 * window pre-swapped (act_w carries the canvas height) while
	 * vir_w/vir_h stay in canvas orientation. The vendor driver and
	 * rk_rga2_validate_bitblt() un-swap before checking act against vir;
	 * do the same here, or every portrait rotate onto a raw dma-buf or
	 * userptr destination is refused. The classification above needs the
	 * caller's pointer; the geometry checks below use the canvas copy.
	 */
	if (img == &task->dst && rk_rga_task_rotates_90(task))
		swap(canvas.act_w, canvas.act_h);
	img = &canvas;

	/*
	 * vir_w is a byte stride for 10-bit raster and tile images, so it has
	 * no pixel bound here: the row-stride check below applies the same
	 * byte limit that handle-imported images get.
	 */
	if (!img->act_w || !img->act_h || !img->vir_w || !img->vir_h ||
	    check_add_overflow((u32)img->x_offset, (u32)img->act_w,
			       &right) ||
	    check_add_overflow((u32)img->y_offset, (u32)img->act_h,
			       &bottom) ||
	    right > img->vir_w || bottom > img->vir_h ||
	    right > 8192 || bottom > 8192)
		return -EINVAL;
	ret = rk_rga_validate_virtual_row_strides(img);
	if (ret)
		return ret;

	return rk_rga_img_layout(img, &layout);
}

static int rk_rga_preflight_direct_task(const struct rga_req *task)
{
	int ret;

	ret = rk_rga_task_validate_ignored_semantics(task);
	if (ret)
		return ret;
	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
	case RK_RGA_RENDER_COLOR_PALETTE:
		ret = rk_rga_preflight_direct_img(task, &task->src, true);
		if (ret)
			return ret;
		ret = rk_rga_preflight_direct_img(task, &task->dst, true);
		if (ret || !task->bsfilter_flag)
			return ret;
		return rk_rga_preflight_direct_img(task, &task->pat, true);
	case RK_RGA_RENDER_COLOR_FILL:
		return rk_rga_preflight_direct_img(task, &task->dst, true);
	case RK_RGA_RENDER_UPDATE_PALETTE:
	case RK_RGA_RENDER_UPDATE_PATTERN:
		return rk_rga_preflight_direct_img(task, &task->pat, true);
	default:
		return -EINVAL;
	}
}

static int rk_rga_resolve_direct_img(struct rk_rga_service *rga,
				     struct rga_req *task,
				     struct rga_img_info_t *img,
				     struct rk_rga_import **imports,
				     u32 *import_count,
				     bool required)
{
	struct rga_external_buffer buffer = {};
	struct rk_rga_import *import = NULL;
	struct rk_rga_import *canonical = NULL;
	struct dma_buf *dmabuf;
	int fd;
	int ret;

	switch (rk_rga_classify_direct_img(task, img)) {
	case RK_RGA_DIRECT_IMG_INVALID:
		return required ? -EINVAL : 0;
	case RK_RGA_DIRECT_IMG_UNSUPPORTED_PHYS:
		return -EOPNOTSUPP;
	case RK_RGA_DIRECT_IMG_DMABUF:
		buffer.type = RGA_DMA_BUFFER;
		buffer.memory = img->yrgb_addr;
		break;
	case RK_RGA_DIRECT_IMG_USERPTR:
		buffer.type = RGA_VIRTUAL_ADDRESS;
		buffer.memory = img->yrgb_addr ? img->yrgb_addr : img->uv_addr;
		break;
	}

	buffer.memory_parm.width = img->vir_w;
	buffer.memory_parm.height = img->vir_h;
	buffer.memory_parm.format = img->format;
	/*
	 * The width/height/format fallback derives a raster extent and
	 * cannot see rd_mode: a compressed or tiled image needs its
	 * header+payload layout, or materialization rejects the import
	 * as too small.  Size the synthesized import from the image's
	 * own layout instead.
	 */
	if (img->rd_mode) {
		struct rk_rga_img_layout layout;

		ret = rk_rga_img_layout(img, &layout);
		if (ret)
			return ret;
		buffer.memory_parm.size = layout.total_size;
	}

	if (buffer.type == RGA_DMA_BUFFER) {
		ret = rk_rga_import_dmabuf_fd(&buffer, &fd);
		if (ret)
			return ret;
		dmabuf = dma_buf_get(fd);
		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);

		import = rk_rga_find_dmabuf_object_import(imports,
							  *import_count,
							  dmabuf);
		if (import) {
			dma_buf_put(dmabuf);
			ret = rk_rga_check_alias_provenance(imports,
							    *import_count,
							    import);
			if (ret)
				return ret;
			return rk_rga_materialize_existing_import(img, import,
								  imports,
								  import_count);
		}

		/*
		 * The object importer consumes the dma-buf reference on both
		 * success and failure. Comparing acquired objects, rather than
		 * fd numbers, also closes the close/reuse race on an fd slot.
		 */
		ret = rk_rga_import_dmabuf_object(rga, dmabuf, fd, &import);
	} else {
		if ((u64)(unsigned long)buffer.memory != buffer.memory)
			return -EINVAL;
		ret = rk_rga_import_userptr(rga, &buffer, &import);
		if (ret)
			return ret;
		ret = rk_rga_check_alias_provenance(imports, *import_count,
						    import);
		if (ret) {
			rk_rga_import_put(import);
			return ret;
		}
		ret = rk_rga_find_userptr_import(imports, *import_count,
						 import, &canonical);
		if (ret) {
			rk_rga_import_put(import);
			return ret;
		}
		if (canonical) {
			rk_rga_import_put(import);
			return rk_rga_materialize_existing_import(img, canonical,
								  imports,
								  import_count);
		}
	}
	if (ret)
		return ret;
	if (buffer.type == RGA_DMA_BUFFER) {
		ret = rk_rga_check_alias_provenance(imports, *import_count,
						    import);
		if (ret) {
			rk_rga_import_put(import);
			return ret;
		}
		canonical = rk_rga_find_dmabuf_import(imports, *import_count,
						      import);
		if (canonical) {
			rk_rga_import_put(import);
			return rk_rga_materialize_existing_import(
				img, canonical, imports, import_count);
		}
	}

	ret = rk_rga_materialize_img_import(img, import, imports, import_count);
	if (ret) {
		rk_rga_import_put(import);
		return ret;
	}

	return 0;
}

static int rk_rga_resolve_img_handles_locked(struct rk_rga_session *session,
					     struct rga_img_info_t *img,
					     struct rk_rga_import **imports,
					     u32 *import_count,
					     bool required)
{
	struct rk_rga_img_layout layout;
	__u64 yrgb_handle = img->yrgb_addr;
	__u64 uv_handle = img->uv_addr;
	__u64 v_handle = img->v_addr;
	u32 plane_import_start;
	int ret;

	if (!yrgb_handle)
		return required ? -EINVAL : 0;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	/*
	 * librga uses uv_addr as the separate-plane discriminator.  In handle
	 * mode its legacy request builder still leaves v_addr at
	 * base + vir_w * vir_h even when base is zero, including for RGB and
	 * compressed images.  Match the vendor driver's ABI: v_addr is a plane
	 * handle only when uv_addr is one too.
	 */
	if (rk_rga_img_single_buffer_compressed(img) && uv_handle)
		return -EOPNOTSUPP;

	if (uv_handle) {
		if (!layout.uv_size)
			return -EINVAL;
		if (v_handle && !layout.v_size)
			return -EINVAL;
		if (layout.v_size && !v_handle)
			return -EINVAL;

		plane_import_start = *import_count;
		ret = rk_rga_resolve_handle_locked(session, yrgb_handle,
						   layout.yrgb_size,
						   &img->yrgb_addr, imports,
						   import_count);
		if (ret)
			return ret;
		ret = rk_rga_resolve_handle_locked(session, uv_handle,
						   layout.uv_size,
						   &img->uv_addr, imports,
						   import_count);
		if (ret)
			return ret;
		if (imports[plane_import_start] ==
		    imports[plane_import_start + 1])
			return -EOPNOTSUPP;
		if (v_handle) {
			ret = rk_rga_resolve_handle_locked(session, v_handle,
							   layout.v_size,
							   &img->v_addr,
							   imports,
							   import_count);
			if (ret)
				return ret;
			if (imports[plane_import_start] ==
			    imports[plane_import_start + 2] ||
			    imports[plane_import_start + 1] ==
			    imports[plane_import_start + 2])
				return -EOPNOTSUPP;
		}

		return 0;
	}

	ret = rk_rga_resolve_handle_locked(session, yrgb_handle,
					   layout.total_size, &img->yrgb_addr,
					   imports, import_count);
	if (ret)
		return ret;
	if (rk_rga_img_single_buffer_compressed(img)) {
		img->uv_addr = img->yrgb_addr;
		img->v_addr = 0;
		return 0;
	}
	if (!layout.uv_size) {
		img->uv_addr = 0;
		img->v_addr = 0;
		return 0;
	}

	ret = rk_rga_addr_add_size(img->yrgb_addr, layout.yrgb_size,
				   &img->uv_addr);
	if (ret)
		return ret;
	if (layout.v_size) {
		ret = rk_rga_addr_add_size(img->uv_addr, layout.uv_size,
					   &img->v_addr);
		if (ret)
			return ret;
	} else {
		img->v_addr = 0;
	}

	return 0;
}

static int
rk_rga_capture_img_imports(const struct rga_img_info_t *img,
			   struct rk_rga_import **imports,
			   u32 import_start, u32 import_count,
			   bool explicit_planes, bool explicit_v,
			   struct rk_rga_img_imports *img_imports)
{
	struct rk_rga_img_layout layout;
	u32 expected_count = explicit_planes ? 2 + explicit_v : 1;
	int ret;

	if (!img_imports || import_count < import_start ||
	    import_count - import_start != expected_count)
		return -EINVAL;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	memset(img_imports, 0, sizeof(*img_imports));
	img_imports->yrgb = imports[import_start];
	if (explicit_planes) {
		img_imports->uv = imports[import_start + 1];
		if (explicit_v)
			img_imports->v = imports[import_start + 2];
	} else {
		if (rk_rga_img_single_buffer_compressed(img) || layout.uv_size)
			img_imports->uv = imports[import_start];
		if (layout.v_size)
			img_imports->v = imports[import_start];
	}

	return 0;
}

static int
rk_rga_resolve_img_handles_with_imports_locked(
	struct rk_rga_session *session, struct rga_img_info_t *img,
	struct rk_rga_import **imports, u32 *import_count,
	struct rk_rga_img_imports *img_imports, bool required)
{
	bool explicit_planes = !!img->uv_addr;
	bool explicit_v = explicit_planes && !!img->v_addr;
	u32 import_start = *import_count;
	int ret;

	ret = rk_rga_resolve_img_handles_locked(session, img, imports,
						import_count, required);
	if (ret)
		return ret;

	return rk_rga_capture_img_imports(img, imports, import_start,
					  *import_count, explicit_planes,
					  explicit_v, img_imports);
}

static int
rk_rga_resolve_direct_img_with_imports(
	struct rk_rga_service *rga, struct rga_req *task,
	struct rga_img_info_t *img,
	struct rk_rga_import **imports, u32 *import_count,
	struct rk_rga_img_imports *img_imports, bool required)
{
	u32 import_start = *import_count;
	int ret;

	ret = rk_rga_resolve_direct_img(rga, task, img, imports, import_count,
					required);
	if (ret)
		return ret;

	return rk_rga_capture_img_imports(img, imports, import_start,
					  *import_count, false, false,
					  img_imports);
}

static bool
rk_rga_img_imports_intersect(const struct rk_rga_img_imports *a,
			     const struct rk_rga_img_imports *b)
{
	struct rk_rga_import *a_planes[] = { a->yrgb, a->uv, a->v };
	struct rk_rga_import *b_planes[] = { b->yrgb, b->uv, b->v };

	for (u32 i = 0; i < ARRAY_SIZE(a_planes); i++) {
		if (!a_planes[i])
			continue;
		for (u32 j = 0; j < ARRAY_SIZE(b_planes); j++) {
			if (a_planes[i] == b_planes[j])
				return true;
		}
	}

	return false;
}

static bool
rk_rga_img_imports_equal(const struct rk_rga_img_imports *a,
			 const struct rk_rga_img_imports *b)
{
	return a->yrgb == b->yrgb && a->uv == b->uv && a->v == b->v;
}

static bool
rk_rga_dmabuf_destination_copyback_safe(
	const struct rk_rga_img_imports *dst)
{
	struct rk_rga_import *planes[] = { dst->yrgb, dst->uv, dst->v };
	struct rk_rga_import *first = NULL;

	for (u32 i = 0; i < ARRAY_SIZE(planes); i++) {
		struct rk_rga_import *import = planes[i];

		if (!import || import->type != RK_RGA_IMPORT_DMABUF)
			continue;
		if (!first) {
			first = import;
			continue;
		}
		if (import != first)
			return false;
	}

	return true;
}

/*
 * Two USERPTR imports with equal backing are one import by now.  Any other
 * overlap means two mappings, with their own bounce and shadow copies, of the
 * same bytes.  Tasks map and unmap in turn and readers write nothing back, so
 * that is only unsafe between a destination plane and another plane of the
 * same task.
 */
static bool
rk_rga_task_writes_overlapping_userptr(const struct rk_rga_task_imports *imports)
{
	const struct rk_rga_import *planes[] = {
		imports->dst.yrgb, imports->dst.uv, imports->dst.v,
		imports->src.yrgb, imports->src.uv, imports->src.v,
		imports->pat.yrgb, imports->pat.uv, imports->pat.v,
	};

	for (u32 i = 0; i < 3; i++) {
		if (!planes[i] || planes[i]->type != RK_RGA_IMPORT_USERPTR)
			continue;
		for (u32 j = i + 1; j < ARRAY_SIZE(planes); j++) {
			if (planes[j] && planes[j] != planes[i] &&
			    planes[j]->type == RK_RGA_IMPORT_USERPTR &&
			    rk_rga_userptr_backing_overlaps(planes[i],
							    planes[j]))
				return true;
		}
	}

	return false;
}

static int
rk_rga_validate_task_import_aliases(const struct rga_req *task,
				    const struct rk_rga_task_imports *imports)
{
	/*
	 * Distinct DMA-BUF objects have no generic backing identity. Even when
	 * their device targets are disjoint bounce/staging buffers, unmapping
	 * multiple writable destination planes can copy stale full-buffer data
	 * back onto overlapping logical backing. A single object (including
	 * duplicated fds canonicalized to it) has one mapping and copyback.
	 */
	if (!rk_rga_dmabuf_destination_copyback_safe(&imports->dst))
		return -EOPNOTSUPP;
	if (rk_rga_task_writes_overlapping_userptr(imports))
		return -EOPNOTSUPP;

	if (task->render_mode != RK_RGA_RENDER_BITBLT &&
	    task->render_mode != RK_RGA_RENDER_COLOR_PALETTE)
		return 0;

	/*
	 * A supported in-place operation must use the same backing for every
	 * plane. Partial or cross-plane read/write aliases are not represented
	 * by the backends' Y-base overlap controls and could silently corrupt
	 * chroma or packed data.
	 */
	if (rk_rga_img_imports_intersect(&imports->src, &imports->dst) &&
	    !rk_rga_img_imports_equal(&imports->src, &imports->dst))
		return -EOPNOTSUPP;

	/* Pattern data is read while the destination is written. */
	if (imports->pat.yrgb &&
	    rk_rga_img_imports_intersect(&imports->pat, &imports->dst))
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga_resolve_task_handles_locked(struct rk_rga_session *session,
					      struct rga_req *task,
					      struct rk_rga_import **imports,
					      u32 *import_count,
					      struct rk_rga_task_imports *task_imports)
{
	int ret;

	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
	case RK_RGA_RENDER_COLOR_PALETTE:
		ret = rk_rga_resolve_img_handles_with_imports_locked(
			session, &task->src, imports, import_count,
			&task_imports->src, true);
		if (ret)
			return ret;
		ret = rk_rga_resolve_img_handles_with_imports_locked(
			session, &task->dst, imports, import_count,
			&task_imports->dst, true);
		if (ret)
			return ret;
		if (task->pat.yrgb_addr || task->bsfilter_flag) {
			ret = rk_rga_resolve_img_handles_with_imports_locked(
				session, &task->pat, imports, import_count,
				&task_imports->pat, task->bsfilter_flag);
			if (ret)
				return ret;
		}
		break;
	case RK_RGA_RENDER_COLOR_FILL:
		ret = rk_rga_resolve_img_handles_with_imports_locked(
			session, &task->dst, imports, import_count,
			&task_imports->dst, true);
		if (ret)
			return ret;
		break;
	case RK_RGA_RENDER_UPDATE_PALETTE:
	case RK_RGA_RENDER_UPDATE_PATTERN:
		ret = rk_rga_resolve_img_handles_with_imports_locked(
			session, &task->pat, imports, import_count,
			&task_imports->pat, true);
		if (ret)
			return ret;
		break;
	default:
		return -EINVAL;
	}

	task->handle_flag &= ~1;

	return 0;
}

static int
rk_rga_resolve_task_direct_buffers(struct rk_rga_service *rga,
				      struct rga_req *task,
					      struct rk_rga_import **imports,
					      u32 *import_count,
					      struct rk_rga_task_imports *task_imports)
{
	int ret;

	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
	case RK_RGA_RENDER_COLOR_PALETTE:
		ret = rk_rga_resolve_direct_img_with_imports(
			rga, task, &task->src, imports, import_count,
			&task_imports->src, true);
		if (ret)
			return ret;
		ret = rk_rga_resolve_direct_img_with_imports(
			rga, task, &task->dst, imports, import_count,
			&task_imports->dst, true);
		if (ret)
			return ret;
		if (task->bsfilter_flag) {
			ret = rk_rga_resolve_direct_img_with_imports(
				rga, task, &task->pat, imports, import_count,
				&task_imports->pat, true);
			if (ret)
				return ret;
		}
		break;
	case RK_RGA_RENDER_COLOR_FILL:
		ret = rk_rga_resolve_direct_img_with_imports(
			rga, task, &task->dst, imports, import_count,
			&task_imports->dst, true);
		if (ret)
			return ret;
		break;
	case RK_RGA_RENDER_UPDATE_PALETTE:
	case RK_RGA_RENDER_UPDATE_PATTERN:
		ret = rk_rga_resolve_direct_img_with_imports(
			rga, task, &task->pat, imports, import_count,
			&task_imports->pat, true);
		if (ret)
			return ret;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int rk_rga_record_acquire_fd(struct rk_rga_acquire_fd *acquire_fds,
				    u32 *acquire_fd_count,
				    u32 acquire_fd_capacity, int fd,
				    bool kernel_close)
{
	u32 i;

	if (fd < 0)
		return 0;

	for (i = 0; i < *acquire_fd_count; i++) {
		if (acquire_fds[i].fd == fd) {
			acquire_fds[i].kernel_close &= kernel_close;
			return 0;
		}
	}

	if (*acquire_fd_count >= acquire_fd_capacity)
		return -EOVERFLOW;

	acquire_fds[*acquire_fd_count].fd = fd;
	acquire_fds[*acquire_fd_count].kernel_close = kernel_close;
	(*acquire_fd_count)++;

	return 0;
}

static bool rk_rga_update_acquire_fd(struct rk_rga_acquire_fd *acquire_fds,
				     u32 acquire_fd_count, int fd,
				     bool kernel_close)
{
	u32 i;

	for (i = 0; i < acquire_fd_count; i++) {
		if (acquire_fds[i].fd == fd) {
			acquire_fds[i].kernel_close &= kernel_close;
			return true;
		}
	}

	return false;
}

static void rk_rga_close_kernel_acquire_fds(const struct rk_rga_acquire_fd *fds,
					    u32 fd_count)
{
	for (u32 i = 0; i < fd_count; i++) {
		if (fds[i].kernel_close)
			close_fd(fds[i].fd);
	}
}

static int rk_rga_get_fence_fd(int fd, bool kernel_close_fd,
			       struct dma_fence **fences, u32 *fence_count,
			       struct rk_rga_acquire_fd *acquire_fds,
			       u32 *acquire_fd_count,
			       u32 acquire_fd_capacity)
{
	struct dma_fence *fence;
	int ret;

	/*
	 * Requests are zero-initialized, and the vendor driver takes only a
	 * positive fd for a fence: zero is "none", never stdin.
	 */
	if (fd <= 0)
		return 0;

	if (rk_rga_update_acquire_fd(acquire_fds, *acquire_fd_count, fd,
				     kernel_close_fd))
		return 0;

	fence = sync_file_get_fence(fd);
	if (!fence)
		return -EINVAL;

	ret = rk_rga_record_acquire_fd(acquire_fds, acquire_fd_count,
				       acquire_fd_capacity, fd, kernel_close_fd);
	if (ret) {
		dma_fence_put(fence);
		return ret;
	}

	fences[*fence_count] = fence;
	(*fence_count)++;

	return 0;
}

static void rk_rga_put_import_array(struct rk_rga_import **imports,
				    u32 import_count)
{
	for (u32 i = 0; i < import_count; i++)
		rk_rga_import_put(imports[i]);
	kfree(imports);
}

static void
rk_rga_sync_raw_userptr_sgt(struct device *dev, struct sg_table *sgt,
			    enum dma_data_direction dma_dir, bool for_device)
{
	struct scatterlist *sg;
	unsigned int i;

	if (dev_is_dma_coherent(dev))
		return;

	/*
	 * Route B intentionally discarded the DMA-API mapping before installing
	 * a driver-owned IOVA.  Its SG DMA fields are therefore invalid and must
	 * not be passed back to dma_sync_sgtable_*().  Match the cache-maintenance
	 * half of iommu-dma directly over the physical pages instead.
	 */
	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		if (for_device)
			arch_sync_dma_for_device(sg_phys(sg), sg->length,
						 dma_dir);
		else
			arch_sync_dma_for_cpu(sg_phys(sg), sg->length,
					      dma_dir);
	}
}

static bool
rk_rga_userptr_sync_needed(const struct rk_rga_userptr_view *view,
			   bool for_device)
{
	return view && view->cpu_owned == for_device;
}

static void
rk_rga_sync_userptr_sgt(struct device *dev, struct sg_table *sgt,
			struct rk_rga_userptr_view *view, bool iommu_mapped,
			bool for_device)
{
	if (!rk_rga_userptr_sync_needed(view, for_device))
		return;

	if (for_device) {
		rk_rga_userptr_shadow_fill(view);
		if (iommu_mapped)
			rk_rga_sync_raw_userptr_sgt(dev, sgt, view->dma_dir,
						    true);
		else
			dma_sync_sgtable_for_device(dev, sgt, view->dma_dir);
		view->cpu_owned = false;
	} else {
		if (iommu_mapped)
			rk_rga_sync_raw_userptr_sgt(dev, sgt, view->dma_dir,
						    false);
		else
			dma_sync_sgtable_for_cpu(dev, sgt, view->dma_dir);
		/* A source's shadows only hold what the CPU put there. */
		if (view->dma_dir != DMA_TO_DEVICE)
			rk_rga_userptr_shadow_drain(view);
		view->cpu_owned = true;
	}
}

static void
rk_rga_task_exec_sync_userptr_for_device(struct rk_rga_task_exec *exec,
					 struct device *dev)
{
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->userptr && mapping->dev == dev && mapping->sgt)
			rk_rga_sync_userptr_sgt(dev, mapping->sgt,
						mapping->userptr_view,
						mapping->iommu_mapped, true);
	}
}

static void rk_rga_task_exec_sync_userptr_for_cpu(
	struct rk_rga_task_exec *exec, struct device *dev)
{
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->userptr && mapping->dev == dev && mapping->sgt)
			rk_rga_sync_userptr_sgt(mapping->dev, mapping->sgt,
						mapping->userptr_view,
						mapping->iommu_mapped, false);
	}
}

static void *rk_rga2_mmu_sink_page(const struct rk_rga_hw *hw, u32 channel,
				   u32 side)
{
	return hw->rga2_mmu_sink +
	       (size_t)(channel * RK_RGA2_MMU_SINK_SIDES + side) * PAGE_SIZE;
}

static dma_addr_t rk_rga2_mmu_sink_dma(const struct rk_rga_hw *hw, u32 channel,
				       u32 side)
{
	return hw->rga2_mmu_sink_dma +
	       (dma_addr_t)(channel * RK_RGA2_MMU_SINK_SIDES + side) * PAGE_SIZE;
}

static void rk_rga2_mmu_check_sinks(struct rk_rga_task_exec *exec, u32 channel,
				    const struct rk_rga2_mmu_table *table);

static void rk_rga_task_exec_release_rga2_mmu(struct rk_rga_task_exec *exec)
{
	if (!exec->rga2_mmu)
		return;

	for (u32 i = 0; i < RK_RGA2_MMU_CHANNEL_COUNT; i++) {
		struct rk_rga2_mmu_table *table = &exec->rga2_mmu[i];

		if (table->vaddr)
			rk_rga2_mmu_check_sinks(exec, i, table);
		if (table->vaddr)
			dma_free_coherent(table->dev, table->size, table->vaddr,
					  table->dma);
		if (table->dev)
			put_device(table->dev);
		memset(table, 0, sizeof(*table));
	}
	kfree(exec->rga2_mmu);
	exec->rga2_mmu = NULL;
}

static void
__rk_rga_task_exec_release_mappings(struct rk_rga_task_exec *exec)
{
	/* RGA2 page-table entries refer to the job mappings released below. */
	rk_rga_task_exec_release_rga2_mmu(exec);

	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->sgt && mapping->userptr) {
			rk_rga_unmap_userptr_sgt(mapping->import->rga,
						 mapping->dev, mapping->sgt,
						 mapping->userptr_view,
						 mapping->domain,
						 mapping->iova,
						 mapping->iova_size,
						 mapping->page_offset,
						 mapping->iommu_mapped);
		} else if (mapping->sgt) {
			dma_buf_unmap_attachment_unlocked(mapping->attach,
							  mapping->sgt,
							  mapping->dma_dir);
		}
		kvfree(mapping->dmabuf_extents);
		if (mapping->attach)
			dma_buf_detach(mapping->import->dmabuf, mapping->attach);
		if (mapping->dev)
			put_device(mapping->dev);
		rk_rga_hw_put(mapping->hw);
	}

	kfree(exec->mappings);
	exec->mappings = NULL;
	exec->mapping_count = 0;
}

/*
 * Retire every selected-core mapping while the core -- and therefore its
 * shared IOMMU power domain -- is still powered. Callers must have stopped the
 * engine first. DMA-BUF unmap may perform bounce-buffer copyback, and USERPTR
 * copyback must likewise finish before completion is published.
 */
static void rk_rga_task_exec_release_mappings_powered(
	struct rk_rga_task_exec *exec, struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool powered;

	lockdep_assert_held(&hw->run_lock);
	WARN_ON_ONCE(exec->hw != hw);
	spin_lock_irqsave(&hw->job_lock, flags);
	powered = hw->regs_live_count;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	WARN_ON_ONCE(!powered);

	if (exec->userptr_device_owned) {
		rk_rga_task_exec_sync_userptr_for_cpu(exec, hw->dev);
		exec->userptr_device_owned = false;
	}

	__rk_rga_task_exec_release_mappings(exec);
}

/*
 * Cancel any still-pending acquire callbacks. Returns true when this cancel
 * drove pending_acquire_count to zero, i.e. it (not a racing callback) is the
 * party responsible for queuing the acquire work. Only the caller whose own
 * decrement crosses zero may queue, so the zero-crossing right is held by
 * exactly one of the callback path and the cancel path.
 */
static bool rk_rga_job_cancel_acquire_callbacks(struct rk_rga_job *job)
{
	bool crossed = false;

	if (!job->acquires.waiters)
		return false;

	for (u32 i = 0; i < job->acquires.count; i++) {
		struct rk_rga_fence_waiter *waiter = &job->acquires.waiters[i];
		struct rk_rga_acquire_set *owner;

		if (!READ_ONCE(waiter->set))
			continue;

		dma_fence_remove_callback(job->acquires.fences[i],
					  &waiter->cb);
		/* Removal and callback claim the waiter exactly once. */
		owner = xchg(&waiter->set, NULL);
		if (owner &&
		    atomic_dec_and_test(&owner->pending_count))
			crossed = true;
	}

	return crossed;
}

static size_t rk_rga_cmd_size(struct rk_rga_hw *hw)
{
	if (hw->type == RK_RGA_HW_RGA3)
		return RK_RGA3_CMD_REG_COUNT * sizeof(u32);

	return RK_RGA2_CMD_REG_COUNT * sizeof(u32);
}

static void rk_rga_task_exec_free_cmd(struct rk_rga_task_exec *exec)
{
	if (!exec->cmd_vaddr)
		return;

	dma_free_coherent(exec->cmd_dev, exec->cmd_size, exec->cmd_vaddr,
			  exec->cmd_dma);
	put_device(exec->cmd_dev);
	rk_rga_hw_put(exec->cmd_hw);
	exec->cmd_hw = NULL;
	exec->cmd_dev = NULL;
	exec->cmd_vaddr = NULL;
	exec->cmd_dma = 0;
	exec->cmd_size = 0;
	exec->cmd_ready = false;
}

enum rk_rga_retire_disposition {
	RK_RGA_RETIRE_DESTROYED,
	RK_RGA_RETIRE_QUARANTINED,
};

struct rk_rga_retirement {
	struct rk_rga_job *job;
	int result;
	enum rk_rga_retire_disposition disposition;
};

/*
 * The sole execution-resource retirement engine.  A caller arrives with the
 * exact slot claim and an isolation verdict.  Once DMA is known stopped this
 * function performs copyback, destroys every execution allocation, releases
 * power, crosses RETIRED, and drops the claim.  Without that proof it moves
 * the same typed reference back to the hardware slot as an accounted
 * quarantine tombstone; no DMA-visible resource is released.
 */
static bool rk_rga_task_exec_retire_engine(
	struct rk_rga_hw *hw, struct rk_rga_task_exec_ref *claim, int result,
	bool dma_stopped, struct rk_rga_retirement *retirement)
{
	struct rk_rga_task_exec *exec;
	unsigned long flags;

	lockdep_assert_held(&hw->run_lock);
	if (WARN_ON_ONCE(!rk_rga_task_exec_ref_valid(claim) ||
			 claim->generation != claim->exec->generation ||
			 claim->exec->state != RK_RGA_TASK_EXEC_CLAIMED))
		return false;
	exec = claim->exec;
	retirement->job = exec->job;
	retirement->result = result;
	rk_rga_hw_drop_matching_irq_ref(hw, exec);

	if (!dma_stopped) {
		spin_lock_irqsave(&hw->job_lock, flags);
		if (WARN_ON_ONCE(!rk_rga_task_exec_ref_empty(&hw->active_ref) ||
				 !rk_rga_task_exec_ref_move(&hw->active_ref,
							claim))) {
			spin_unlock_irqrestore(&hw->job_lock, flags);
			return false;
		}
		exec->state = RK_RGA_TASK_EXEC_QUARANTINED;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		retirement->disposition = RK_RGA_RETIRE_QUARANTINED;
		return true;
	}

	rk_rga_task_exec_note_hw_done(exec);
	if (exec->power_owned) {
		rk_rga_task_exec_release_mappings_powered(exec, hw);
		rk_rga_task_exec_free_cmd(exec);
		rk_rga_hw_power_off(hw);
		exec->power_owned = false;
	} else {
		WARN_ON_ONCE(exec->mappings || exec->mapping_count ||
			     exec->rga2_mmu || exec->userptr_device_owned);
		rk_rga_task_exec_free_cmd(exec);
	}
	if (WARN_ON_ONCE(!rk_rga_task_exec_retire(exec)) ||
	    WARN_ON_ONCE(!rk_rga_task_exec_ref_put(claim)))
		return false;
	retirement->disposition = RK_RGA_RETIRE_DESTROYED;

	return true;
}

static int rk_rga_task_exec_alloc_cmd(struct rk_rga_task_exec *exec,
				      struct rk_rga_hw *hw)
{
	struct rk_rga_job *job = exec->job;
	size_t size = rk_rga_cmd_size(hw);

	if (exec->cmd_vaddr && exec->cmd_hw == hw &&
	    exec->cmd_size >= size)
		return 0;

	rk_rga_task_exec_free_cmd(exec);

	exec->cmd_size = size;
	exec->cmd_dev = get_device(hw->dev);
	exec->cmd_vaddr = dma_alloc_coherent(hw->dev, exec->cmd_size,
					     &exec->cmd_dma, GFP_KERNEL);
	if (!exec->cmd_vaddr) {
		put_device(exec->cmd_dev);
		exec->cmd_dev = NULL;
		exec->cmd_size = 0;
		return -ENOMEM;
	}
	refcount_inc(&hw->refs);
	exec->cmd_hw = hw;
	if (rk_rga_check_iova_span(exec->cmd_dma, exec->cmd_size,
				   "command buffer", true)) {
		rk_rga_task_exec_free_cmd(exec);
		return -EOVERFLOW;
	}

	memset(exec->cmd_vaddr, 0, exec->cmd_size);
	if (job->rga)
		atomic_inc(&job->rga->cmd_alloc_count);

	return 0;
}

static int rk_rga_map_userptr_sgt(struct rk_rga_import *import,
				  struct device *dev,
				  enum dma_data_direction dma_dir,
				  struct sg_table **sgt_out,
				  struct rk_rga_userptr_view **view_out,
				  dma_addr_t *iova_out,
				  struct iommu_domain **domain_out,
				  size_t *iova_size_out,
				  bool *iommu_mapped_out,
				  bool allow_rga2_mmu,
				  bool *rga2_mmu_out);

/*
 * RGA may read destination pixels for blending and overlap handling, so every
 * destination mapping is bidirectional.  A source mapping must not be: its
 * bounce or shadow copy would be written back over memory that the CPU, or
 * another mapping of the same pages, has changed since.
 */
static enum dma_data_direction
rk_rga_job_import_dma_dir(const struct rk_rga_job *job,
			  const struct rk_rga_import *import)
{
	const struct rk_rga_img_imports *dst;

	if (!job->task_imports || job->current_task >= job->task_count)
		return DMA_TO_DEVICE;
	dst = &job->task_imports[job->current_task].dst;
	if (dst->yrgb == import || dst->uv == import || dst->v == import)
		return DMA_BIDIRECTIONAL;

	return DMA_TO_DEVICE;
}

static int rk_rga_job_map_import(struct rk_rga_job *job,
				 struct rk_rga_import *import,
				 struct rk_rga_hw *hw,
				 dma_addr_t *iova)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	struct rk_rga_dmabuf_extent *dmabuf_extents = NULL;
	struct dma_buf_attachment *attach;
	struct rk_rga_job_mapping *mappings;
	struct device *dev = hw->dev;
	struct sg_table *sgt;
	size_t bytes;
	unsigned int dmabuf_extent_count = 0;
	enum dma_data_direction dma_dir;
	bool rga2_mmu = false;
	u32 count;
	int ret;

	if (WARN_ON_ONCE(!exec))
		return -EUCLEAN;
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->import == import && mapping->hw == hw) {
			*iova = mapping->iova;
			return 0;
		}
	}

	if (check_add_overflow(exec->mapping_count, 1U, &count))
		return -EOVERFLOW;
	bytes = array_size(count, sizeof(*mappings));
	if (bytes == SIZE_MAX)
		return -EOVERFLOW;

	mappings = krealloc(exec->mappings, bytes, GFP_KERNEL);
	if (!mappings)
		return -ENOMEM;
	exec->mappings = mappings;
	refcount_inc(&hw->refs);
	dma_dir = rk_rga_job_import_dma_dir(job, import);

	if (import->type == RK_RGA_IMPORT_USERPTR) {
		dma_addr_t mapped_iova;
		struct iommu_domain *domain;
		struct rk_rga_userptr_view *view;
		size_t iova_size;
		bool iommu_mapped;
		bool rga2_mmu;

		if (hw->type == RK_RGA_HW_RGA2)
			atomic_inc(&job->rga->userptr_rga2_map_attempt_count);
		ret = rk_rga_map_userptr_sgt(import, dev, dma_dir, &sgt,
					     &view,
					     &mapped_iova, &domain,
					     &iova_size, &iommu_mapped,
					     hw->type == RK_RGA_HW_RGA2,
					     &rga2_mmu);
		if (ret) {
			if (hw->type == RK_RGA_HW_RGA2) {
				if (ret == -EIO)
					job->unmappable_hw_type_mask |=
						RK_RGA_HW_TYPE_MASK_RGA2;
				atomic_inc(&job->rga->userptr_rga2_map_failure_count);
			}
			rk_rga_hw_put(hw);
			return ret;
		}
		if (hw->type == RK_RGA_HW_RGA2 && rga2_mmu)
			atomic_inc(&job->rga->userptr_rga2_mmu_mapping_count);

		exec->mappings[exec->mapping_count] = (struct rk_rga_job_mapping) {
			.import = import,
			.hw = hw,
			.dev = get_device(dev),
			.sgt = sgt,
			.userptr_view = view,
			.domain = domain,
			.iova = mapped_iova,
			.iova_size = iova_size,
			.page_offset = import->page_offset,
			.dma_dir = dma_dir,
			.userptr = true,
			.iommu_mapped = iommu_mapped,
			.rga2_mmu_required = rga2_mmu,
		};
		*iova = exec->mappings[exec->mapping_count].iova;
		exec->mapping_count = count;

		return 0;
	}

	/*
	 * Serialize attachment setup for callers sharing one imported object.
	 * Once mapped, this job-owned attachment pins the same backing that was
	 * covered by alias validation until the job releases it.
	 */
	mutex_lock(&import->map_lock);
	attach = dma_buf_attach(import->dmabuf, dev);
	if (IS_ERR(attach)) {
		mutex_unlock(&import->map_lock);
		rk_rga_hw_put(hw);
		return PTR_ERR(attach);
	}

	sgt = dma_buf_map_attachment_unlocked(attach, dma_dir);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		if (hw->type == RK_RGA_HW_RGA2 && ret == -EIO) {
			job->unmappable_hw_type_mask |=
				RK_RGA_HW_TYPE_MASK_RGA2;
			atomic_inc(&job->rga->dmabuf_rga2_map_failure_count);
		}
		dma_buf_detach(import->dmabuf, attach);
		mutex_unlock(&import->map_lock);
		rk_rga_hw_put(hw);
		return ret;
	}

	/*
	 * A discontinuous selected-device mapping is a normal RGA2 input: its
	 * internal MMU consumes the mapped DMA pages below.  Delay the rejection
	 * diagnostic until that fallback has also failed so a successful job does
	 * not leave a misleading "reject dma-buf remap" line in dmesg.
	 */
	ret = rk_rga_check_dma_sgt(sgt, "dma-buf remap", import->size, iova,
				   hw->type != RK_RGA_HW_RGA2);
	if (ret && hw->type == RK_RGA_HW_RGA2 &&
	    (ret == -EOPNOTSUPP || ret == -EOVERFLOW) &&
	    !rk_rga_check_dma_sgt_coverage(sgt, import->size, iova)) {
		/*
		 * RGA2's internal MMU can consume a discontinuous selected-device
		 * DMA mapping. Keep the attachment mapped so its page table can use
		 * these exact DMA entries, including any DMA-API bounce storage.
		 */
		*iova = 0;
		rga2_mmu = true;
		ret = 0;
	}
	if (ret) {
		if (hw->type == RK_RGA_HW_RGA2)
			rk_rga_check_dma_sgt(sgt, "dma-buf remap",
					     import->size, iova, true);
		dma_buf_unmap_attachment_unlocked(attach, sgt,
						  dma_dir);
		dma_buf_detach(import->dmabuf, attach);
		mutex_unlock(&import->map_lock);
		rk_rga_hw_put(hw);
		return ret;
	}

	ret = rk_rga_dmabuf_build_extents(dev, sgt, import->size,
					  &dmabuf_extents,
					  &dmabuf_extent_count);
	if (ret) {
		dma_buf_unmap_attachment_unlocked(attach, sgt, dma_dir);
		dma_buf_detach(import->dmabuf, attach);
		mutex_unlock(&import->map_lock);
		rk_rga_hw_put(hw);
		return ret;
	}

	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->userptr || mapping->hw != hw ||
		    mapping->import->dmabuf == import->dmabuf)
			continue;
		if (rk_rga_dmabuf_extents_overlap(
			    mapping->dmabuf_extents,
			    mapping->dmabuf_extent_count,
			    dmabuf_extents, dmabuf_extent_count)) {
			ret = -EOPNOTSUPP;
			goto err_unmap_dmabuf;
		}
	}

	exec->mappings[exec->mapping_count] = (struct rk_rga_job_mapping) {
		.import = import,
		.hw = hw,
		.dev = get_device(dev),
		.attach = attach,
		.sgt = sgt,
		.dmabuf_extents = dmabuf_extents,
		.iova = *iova,
		.dmabuf_extent_count = dmabuf_extent_count,
		.dma_dir = dma_dir,
		.rga2_mmu_required = rga2_mmu,
	};
	exec->mapping_count = count;
	mutex_unlock(&import->map_lock);

	return 0;

err_unmap_dmabuf:
	kvfree(dmabuf_extents);
	dma_buf_unmap_attachment_unlocked(attach, sgt, dma_dir);
	dma_buf_detach(import->dmabuf, attach);
	mutex_unlock(&import->map_lock);
	rk_rga_hw_put(hw);
	return ret;
}

struct rk_rga2_mmu_view {
	struct sg_table *sgt;
	dma_addr_t iova;
	size_t size;
	bool linear;
	bool required;
};

static struct rk_rga_job_mapping *
rk_rga_job_find_mapping(struct rk_rga_job *job,
			struct rk_rga_import *import,
			struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);

	if (!exec)
		return NULL;
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->import == import && mapping->hw == hw)
			return mapping;
	}

	return NULL;
}

static bool rk_rga2_import_requires_mmu(struct rk_rga_job *job,
					struct rk_rga_import *import,
					struct rk_rga_hw *hw)
{
	struct rk_rga_job_mapping *mapping;

	mapping = rk_rga_job_find_mapping(job, import, hw);

	return mapping && mapping->rga2_mmu_required;
}

static bool
rk_rga2_img_uses_userptr_mmu(struct rk_rga_job *job,
			     const struct rk_rga_img_imports *imports,
			     struct rk_rga_hw *hw)
{
	struct rk_rga_import *plane_imports[] = {
		imports->yrgb, imports->uv, imports->v,
	};

	for (u32 i = 0; i < ARRAY_SIZE(plane_imports); i++) {
		struct rk_rga_import *import = plane_imports[i];

		if (import && import->type == RK_RGA_IMPORT_USERPTR &&
		    rk_rga2_import_requires_mmu(job, import, hw))
			return true;
	}

	return false;
}

static int rk_rga2_get_mmu_view(struct rk_rga_job *job,
				struct rk_rga_import *import,
				struct rk_rga_hw *hw,
				struct rk_rga2_mmu_view *view)
{
	struct rk_rga_job_mapping *mapping;

	if (!import || !view)
		return -EINVAL;

	mapping = rk_rga_job_find_mapping(job, import, hw);
	if (mapping) {
		*view = (struct rk_rga2_mmu_view) {
			.sgt = mapping->sgt,
			.iova = mapping->iova,
			.size = import->size,
			.linear = mapping->iommu_mapped,
			.required = mapping->rga2_mmu_required,
		};
	} else {
		return -ENOENT;
	}

	if ((!view->linear && (!view->sgt || !view->sgt->sgl)) ||
	    !view->size)
		return -EINVAL;

	return 0;
}

static int rk_rga2_mmu_emit_run(dma_addr_t address, size_t length,
				u32 *page_table, u32 capacity,
				u32 *page_count)
{
	u64 base = (u64)address & PAGE_MASK;
	u64 span;
	u64 pages;
	u64 new_count;

	if (!length ||
	    check_add_overflow((u64)offset_in_page(address), (u64)length,
			       &span))
		return -EINVAL;
	pages = DIV_ROUND_UP_ULL(span, PAGE_SIZE);
	if (check_add_overflow((u64)*page_count, pages, &new_count) ||
	    new_count > capacity)
		return -EOVERFLOW;

	for (u64 i = 0; i < pages; i++) {
		u64 pte;

		if (check_add_overflow(base, i << PAGE_SHIFT, &pte) ||
		    pte > U32_MAX - (PAGE_SIZE - 1))
			return -EOPNOTSUPP;
		if (page_table)
			page_table[*page_count + i] = (u32)pte;
	}
	*page_count = new_count;

	return 0;
}

static int rk_rga2_mmu_append_sgt(struct sg_table *sgt, size_t offset,
				  size_t length, u32 *page_table,
				  u32 capacity, u32 *page_count,
				  u32 *head_offset)
{
	struct scatterlist *sg;
	dma_addr_t run_address = 0;
	size_t run_length = 0;
	size_t skip = offset;
	size_t remaining = length;
	unsigned int i;
	int ret;

	if (!sgt || !sgt->sgl || !length || !page_count || !head_offset)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t address = sg_dma_address(sg);
		size_t dma_len = sg_dma_len(sg);
		size_t take;
		u64 end;

		if (!dma_len ||
		    check_add_overflow((u64)address, (u64)dma_len, &end))
			return -EOVERFLOW;
		if (skip >= dma_len) {
			skip -= dma_len;
			continue;
		}

		address += skip;
		dma_len -= skip;
		skip = 0;
		take = min(remaining, dma_len);
		if (remaining == length)
			*head_offset = offset_in_page(address);

		if (!run_length) {
			run_address = address;
			run_length = take;
		} else {
			u64 run_end;

			if (check_add_overflow((u64)run_address,
					       (u64)run_length, &run_end))
				return -EOVERFLOW;
			if (run_end == address) {
				if (check_add_overflow(run_length, take,
						       &run_length))
					return -EOVERFLOW;
			} else {
				if (!IS_ALIGNED(run_end, PAGE_SIZE) ||
				    !IS_ALIGNED(address, PAGE_SIZE))
					return -EOPNOTSUPP;
				ret = rk_rga2_mmu_emit_run(run_address,
						       run_length, page_table,
						       capacity, page_count);
				if (ret)
					return ret;
				run_address = address;
				run_length = take;
			}
		}

		remaining -= take;
		if (!remaining)
			break;
	}

	if (skip || remaining || !run_length)
		return -EINVAL;

	return rk_rga2_mmu_emit_run(run_address, run_length, page_table,
				    capacity, page_count);
}

static int rk_rga2_mmu_append_import(struct rk_rga_job *job,
				     struct rk_rga_import *import,
				     struct rk_rga_hw *hw,
				     size_t offset, size_t length,
				     u32 *page_table, u32 capacity,
				     u32 *page_count, __u64 *address)
{
	struct rk_rga2_mmu_view view;
	u32 first_page = *page_count;
	u32 head_offset;
	int ret;

	ret = rk_rga2_get_mmu_view(job, import, hw, &view);
	if (ret)
		return ret;
	if (offset > view.size || length > view.size - offset)
		return -EINVAL;

	if (view.linear) {
		dma_addr_t start;

		if (check_add_overflow(view.iova, (dma_addr_t)offset, &start))
			return -EOVERFLOW;
		head_offset = offset_in_page(start);
		ret = rk_rga2_mmu_emit_run(start, length, page_table, capacity,
					   page_count);
	} else {
		ret = rk_rga2_mmu_append_sgt(view.sgt, offset, length,
					     page_table, capacity, page_count,
					     &head_offset);
	}
	if (ret)
		return ret;
	if (first_page > U32_MAX >> PAGE_SHIFT)
		return -EOVERFLOW;
	*address = ((u64)first_page << PAGE_SHIFT) + head_offset;

	return 0;
}

static int rk_rga2_mmu_fill_img(struct rk_rga_job *job,
				struct rga_img_info_t *img,
				const struct rk_rga_img_imports *imports,
				const struct rk_rga_img_layout *layout,
				struct rk_rga_hw *hw, u32 *page_table,
				u32 capacity, u32 *page_count)
{
	int ret;

	if (imports->uv == imports->yrgb &&
	    (!imports->v || imports->v == imports->yrgb)) {
		ret = rk_rga2_mmu_append_import(job, imports->yrgb, hw, 0,
						layout->total_size, page_table,
						capacity, page_count,
						&img->yrgb_addr);
		if (ret)
			return ret;
		if (rk_rga_img_single_buffer_compressed(img)) {
			img->uv_addr = img->yrgb_addr;
			img->v_addr = 0;
			return 0;
		}
		if (!layout->uv_size) {
			img->uv_addr = 0;
			img->v_addr = 0;
			return 0;
		}
		ret = rk_rga_addr_add_size(img->yrgb_addr, layout->yrgb_size,
					   &img->uv_addr);
		if (ret)
			return ret;
		if (layout->v_size)
			return rk_rga_addr_add_size(img->uv_addr,
						    layout->uv_size,
						    &img->v_addr);
		img->v_addr = 0;
		return 0;
	}

	ret = rk_rga2_mmu_append_import(job, imports->yrgb, hw, 0,
					layout->yrgb_size, page_table, capacity,
					page_count, &img->yrgb_addr);
	if (ret || !layout->uv_size)
		return ret;
	ret = rk_rga2_mmu_append_import(job, imports->uv, hw, 0,
					layout->uv_size, page_table, capacity,
					page_count, &img->uv_addr);
	if (ret)
		return ret;
	if (layout->v_size)
		return rk_rga2_mmu_append_import(job, imports->v, hw, 0,
						 layout->v_size, page_table,
						 capacity, page_count,
						 &img->v_addr);
	img->v_addr = 0;

	return 0;
}

static int rk_rga2_prepare_img_mmu(struct rk_rga_job *job,
				   struct rga_img_info_t *img,
				   const struct rk_rga_img_imports *imports,
				   const struct rk_rga_img_layout *layout,
				   struct rk_rga_hw *hw,
				   enum rk_rga2_mmu_channel channel)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	struct rk_rga2_mmu_table *table;
	struct rk_rga_import *plane_imports[] = {
		imports->yrgb, imports->uv, imports->v,
	};
	u32 guard = hw->rga2_mmu_sink ? RK_RGA2_MMU_GUARD_ENTRIES : 0;
	u32 page_count = 0;
	u32 filled;
	u32 total;
	u32 *entries;
	size_t size;
	bool required = false;
	int ret;

	for (u32 i = 0; i < ARRAY_SIZE(plane_imports); i++) {
		if (!plane_imports[i])
			continue;
		required |= rk_rga2_import_requires_mmu(job,
							 plane_imports[i], hw);
	}
	if (!required)
		return 0;
	if (channel >= RK_RGA2_MMU_CHANNEL_COUNT)
		return -EINVAL;
	if (WARN_ON_ONCE(!exec))
		return -EUCLEAN;
	if (!exec->rga2_mmu) {
		exec->rga2_mmu = kcalloc(RK_RGA2_MMU_CHANNEL_COUNT,
					       sizeof(*exec->rga2_mmu), GFP_KERNEL);
		if (!exec->rga2_mmu)
			return -ENOMEM;
	}
	table = &exec->rga2_mmu[channel];
	if (table->vaddr)
		return -EINVAL;

	ret = rk_rga2_mmu_fill_img(job, img, imports, layout, hw, NULL,
				   U32_MAX, &page_count);
	if (ret)
		return ret;
	if (!page_count || check_add_overflow(page_count, 2 * guard, &total) ||
	    check_mul_overflow((size_t)total, sizeof(u32), &size))
		return -EOVERFLOW;

	table->dev = get_device(hw->dev);
	table->size = size;
	table->page_count = page_count;
	table->guarded = guard != 0;
	table->vaddr = dma_alloc_coherent(hw->dev, size, &table->dma,
					  GFP_KERNEL);
	if (!table->vaddr) {
		put_device(table->dev);
		memset(table, 0, sizeof(*table));
		return -ENOMEM;
	}
	if (!IS_ALIGNED(table->dma, 16) ||
	    rk_rga_check_iova_span(table->dma, size, "RGA2 MMU table", true)) {
		ret = -EOVERFLOW;
		goto err_free_table;
	}

	/*
	 * The image's entries start after the head guard, so its RGA2 virtual
	 * addresses do too; anything the engine reaches below or above them
	 * resolves to this channel's head or tail sink page.
	 */
	entries = table->vaddr;
	for (u32 i = 0; i < guard; i++) {
		entries[i] = lower_32_bits(rk_rga2_mmu_sink_dma(hw, channel, 0));
		entries[guard + page_count + i] =
			lower_32_bits(rk_rga2_mmu_sink_dma(hw, channel, 1));
	}
	filled = guard;
	ret = rk_rga2_mmu_fill_img(job, img, imports, layout, hw,
				   table->vaddr, guard + page_count, &filled);
	if (ret)
		goto err_free_table;
	if (filled != guard + page_count) {
		ret = -EINVAL;
		goto err_free_table;
	}

	return 0;

err_free_table:
	dma_free_coherent(table->dev, table->size, table->vaddr, table->dma);
	put_device(table->dev);
	memset(table, 0, sizeof(*table));
	return ret;
}

/*
 * RGA3 fetches a window base on a 16-byte granularity: the low four bits of
 * its *_BASE registers are ignored. A buffer mapped at a base that is not
 * 16-byte aligned (a USERPTR import keeps its sub-page offset in the IOVA)
 * makes the engine read or write the wrong bytes; measured as all-zero output
 * on 2026-12-17. The forward port refuses the same case (its patch 0071).
 */
#define RK_RGA3_BASE_ALIGN	16

static int rk_rga2_check_img_base_align(const struct rga_img_info_t *img,
					bool write);

/*
 * A USERPTR import's IOVA is a page-aligned mapping plus its page_offset, so
 * whether RGA3 can fetch a plane is known before a core is chosen. RGA2 maps
 * the same pages through its own byte-granular MMU.
 */
static bool rk_rga_img_imports_rga3_misaligned(
	const struct rk_rga_img_imports *imports)
{
	const struct rk_rga_import *planes[] = {
		imports->yrgb, imports->uv, imports->v,
	};

	for (u32 i = 0; i < ARRAY_SIZE(planes); i++) {
		if (planes[i] && planes[i]->type == RK_RGA_IMPORT_USERPTR &&
		    !IS_ALIGNED(planes[i]->page_offset, RK_RGA3_BASE_ALIGN))
			return true;
	}

	return false;
}

/* The sub-page offset an import's first byte lands at on either engine. */
static u64 rk_rga_import_base_offset(const struct rk_rga_import *import)
{
	return import->type == RK_RGA_IMPORT_USERPTR ? import->page_offset : 0;
}

/*
 * Predict rk_rga2_check_img_base_align() before a core is chosen. An RGA2
 * plane address is a page-aligned MMU address plus the import's sub-page
 * offset, and a plane carried in the same import follows the previous one,
 * as rk_rga2_mmu_fill_img() lays them out.
 */
static bool rk_rga2_img_imports_base_aligned(
	const struct rga_img_info_t *img,
	const struct rk_rga_img_imports *imports, bool write)
{
	struct rga_img_info_t probe;
	struct rk_rga_img_layout layout;

	if (!imports->yrgb)
		return true;
	if (rk_rga_img_layout(img, &layout))
		return false;

	probe = *img;
	probe.yrgb_addr = rk_rga_import_base_offset(imports->yrgb);
	if (!imports->uv || imports->uv == imports->yrgb) {
		if (rk_rga_addr_add_size(probe.yrgb_addr, layout.yrgb_size,
					 &probe.uv_addr))
			return false;
	} else {
		probe.uv_addr = rk_rga_import_base_offset(imports->uv);
	}

	return !rk_rga2_check_img_base_align(&probe, write);
}

/*
 * A task RGA3 cannot fetch moves to RGA2 only if RGA2 will accept every one
 * of its plane bases; otherwise both engines refuse it and RGA3 keeps it.
 */
static bool rk_rga2_task_bases_aligned(const struct rk_rga_job *job,
				       const struct rga_req *task,
				       u32 task_index)
{
	const struct rk_rga_task_imports *imports;

	if (!job->task_imports || task_index >= job->task_count)
		return true;
	imports = &job->task_imports[task_index];

	return rk_rga2_img_imports_base_aligned(&task->src, &imports->src,
						false) &&
	       rk_rga2_img_imports_base_aligned(&task->dst, &imports->dst,
						true) &&
	       rk_rga2_img_imports_base_aligned(&task->pat, &imports->pat,
						false);
}

static bool rk_rga_task_rga3_misaligned(const struct rk_rga_job *job,
					u32 task_index)
{
	const struct rk_rga_task_imports *imports;

	if (!job->task_imports || task_index >= job->task_count)
		return false;
	imports = &job->task_imports[task_index];

	return rk_rga_img_imports_rga3_misaligned(&imports->src) ||
	       rk_rga_img_imports_rga3_misaligned(&imports->dst) ||
	       rk_rga_img_imports_rga3_misaligned(&imports->pat);
}

static int rk_rga_check_mapped_base(struct rk_rga_job *job,
				    const struct rk_rga_hw *hw, dma_addr_t iova)
{
	if (hw->type != RK_RGA_HW_RGA3 || IS_ALIGNED(iova, RK_RGA3_BASE_ALIGN))
		return 0;
	atomic_inc(&job->rga->misaligned_base_reject_count);
	return -EINVAL;
}

static int rk_rga_job_rebase_img_to_hw(struct rk_rga_job *job,
				       struct rga_img_info_t *img,
				       const struct rk_rga_img_imports *img_imports,
				       struct rk_rga_hw *hw,
				       enum rk_rga2_mmu_channel channel)
{
	struct rk_rga_img_layout layout;
	dma_addr_t iova;
	int ret;

	if (!img_imports || !img_imports->yrgb)
		return -EINVAL;
	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	ret = rk_rga_job_map_import(job, img_imports->yrgb, hw, &iova);
	if (ret)
		return ret;
	ret = rk_rga_check_mapped_base(job, hw, iova);
	if (ret)
		return ret;
	img->yrgb_addr = iova;
	if (rk_rga_img_single_buffer_compressed(img)) {
		if (img_imports->uv != img_imports->yrgb || img_imports->v)
			return -EINVAL;
		img->uv_addr = img->yrgb_addr;
		img->v_addr = 0;
		goto prepare_mmu;
	}
	if (!layout.uv_size) {
		if (img_imports->uv || img_imports->v)
			return -EINVAL;
		img->uv_addr = 0;
		img->v_addr = 0;
		goto prepare_mmu;
	}
	if (!img_imports->uv)
		return -EINVAL;

	if (img_imports->uv == img_imports->yrgb) {
		ret = rk_rga_addr_add_size(img->yrgb_addr, layout.yrgb_size,
					   &img->uv_addr);
		if (ret)
			return ret;
	} else {
		ret = rk_rga_job_map_import(job, img_imports->uv, hw, &iova);
		if (ret)
			return ret;
		ret = rk_rga_check_mapped_base(job, hw, iova);
		if (ret)
			return ret;
		img->uv_addr = iova;
	}

	if (layout.v_size) {
		if (!img_imports->v)
			return -EINVAL;
		if (img_imports->v == img_imports->yrgb) {
			if (img_imports->uv != img_imports->yrgb)
				return -EINVAL;
			ret = rk_rga_addr_add_size(img->uv_addr,
						   layout.uv_size,
						   &img->v_addr);
			if (ret)
				return ret;
		} else {
			if (img_imports->v == img_imports->uv)
				return -EINVAL;
			ret = rk_rga_job_map_import(job, img_imports->v, hw,
						    &iova);
			if (ret)
				return ret;
			ret = rk_rga_check_mapped_base(job, hw, iova);
			if (ret)
				return ret;
			img->v_addr = iova;
		}
	} else {
		if (img_imports->v)
			return -EINVAL;
		img->v_addr = 0;
	}

prepare_mmu:
	if (hw->type != RK_RGA_HW_RGA2)
		return 0;

	ret = rk_rga2_prepare_img_mmu(job, img, img_imports, &layout, hw,
				      channel);
	if (ret && rk_rga2_img_uses_userptr_mmu(job, img_imports, hw))
		atomic_inc(&job->rga->userptr_rga2_mmu_prepare_failure_count);
	if (ret)
		return ret;

	/* The plane addresses are final here, RGA2 MMU offsets included. */
	ret = rk_rga2_check_img_base_align(img, channel == RK_RGA2_MMU_DST);
	if (ret)
		atomic_inc(&job->rga->misaligned_base_reject_count);

	return ret;
}

static void rk_rga_task_plan_free(struct rk_rga_task_plan *plan);

static bool rk_rga_job_release_exec_storage(struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec, *tmp;

	list_for_each_entry(exec, &job->executions, job_link) {
		if (WARN_ON_ONCE(refcount_read(&exec->refs) != 1 || exec->hw ||
				 exec->mappings || exec->mapping_count ||
				 exec->rga2_mmu || exec->cmd_vaddr ||
				 exec->cmd_hw || exec->cmd_dev ||
				 exec->userptr_device_owned || exec->power_owned ||
				 (exec->state != RK_RGA_TASK_EXEC_UNINSTALLED &&
				  exec->state != RK_RGA_TASK_EXEC_RETIRED)))
			return false;
	}
	WRITE_ONCE(job->current_exec, NULL);
	list_for_each_entry_safe(exec, tmp, &job->executions, job_link) {
		list_del_init(&exec->job_link);
		if (WARN_ON_ONCE(!refcount_dec_and_test(&exec->refs)))
			return false;
		rk_rga_task_plan_free(exec->plan);
		exec->plan = NULL;
		if (exec != &job->exec_storage)
			kfree(exec);
	}

	return true;
}

static void rk_rga_job_free(struct rk_rga_job *job)
{
	if (!job)
		return;

	if (job->release_fence) {
		rk_rga_fence_signal(job->release_fence,
				    RK_RGA_RELEASE_FENCE_ABORT_ERR);
		dma_fence_put(job->release_fence);
	}
	rk_rga_job_cancel_acquire_callbacks(job);
	kfree(job->task_imports);
	rk_rga_put_import_array(job->imports, job->import_count);
	rk_rga_put_fence_array(job->acquires.fences, job->acquires.count);
	kfree(job->acquires.waiters);
	kfree(job->gauss_coeffs);
	kfree(job->tasks);
	if (WARN_ON_ONCE(!rk_rga_job_release_exec_storage(job)))
		return;
	kfree(job);
}

static void rk_rga_job_get(struct rk_rga_job *job)
{
	refcount_inc(&job->refs);
}

static void rk_rga_job_put(struct rk_rga_job *job)
{
	if (!job)
		return;
	if (refcount_dec_and_test(&job->refs))
		rk_rga_job_free(job);
}

static int rk_rga_session_track_job(struct rk_rga_session *session,
				    struct rk_rga_job *job)
{
	unsigned long flags;
	int ret = 0;

	rk_rga_job_get(job);
	spin_lock_irqsave(&session->job_lock, flags);
	if (session->closing) {
		ret = -ESHUTDOWN;
	} else {
		job->session = session;
		job->rga = session->rga;
		job->session_linked = true;
		list_add_tail(&job->session_node, &session->jobs);
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	if (ret)
		rk_rga_job_put(job);

	return ret;
}

static bool rk_rga_session_begin_job_dispatch(struct rk_rga_session *session)
{
	unsigned long flags;
	bool dispatch = false;

	spin_lock_irqsave(&session->job_lock, flags);
	if (!session->closing) {
		session->dispatching_jobs++;
		dispatch = true;
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	return dispatch;
}

static void rk_rga_session_end_job_dispatch(struct rk_rga_session *session)
{
	unsigned long flags;

	spin_lock_irqsave(&session->job_lock, flags);
	WARN_ON_ONCE(!session->dispatching_jobs);
	if (session->dispatching_jobs)
		session->dispatching_jobs--;
	/*
	 * Wake under job_lock.  rk_rga_release() frees the session as soon as
	 * rk_rga_session_dispatches_idle() observes the drop, and wait_event()
	 * evaluates that predicate before it ever touches job_wait, so a wake
	 * issued after the unlock can land on freed memory.
	 */
	wake_up_all(&session->job_wait);
	spin_unlock_irqrestore(&session->job_lock, flags);
}

static void rk_rga_session_mark_closing(struct rk_rga_session *session)
{
	unsigned long flags;

	spin_lock_irqsave(&session->job_lock, flags);
	session->closing = true;
	spin_unlock_irqrestore(&session->job_lock, flags);
}

static bool rk_rga_session_dispatches_idle(struct rk_rga_session *session)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&session->job_lock, flags);
	idle = !session->dispatching_jobs;
	spin_unlock_irqrestore(&session->job_lock, flags);

	return idle;
}

static void rk_rga_job_unlink_session(struct rk_rga_job *job)
{
	struct rk_rga_session *session = job->session;
	unsigned long flags;
	bool linked = false;

	if (!session)
		return;

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session_linked) {
		list_del_init(&job->session_node);
		job->session_linked = false;
		job->session = NULL;
		linked = true;
		/*
		 * Wake under job_lock.  rk_rga_release() frees the session as
		 * soon as rk_rga_session_jobs_empty() observes the empty list,
		 * and wait_event() evaluates that predicate before it ever
		 * touches job_wait, so a wake issued after the unlock can land
		 * on freed memory.  rk_rga_job_put() must stay outside the
		 * lock because rk_rga_job_free() can sleep.
		 */
		wake_up_all(&session->job_wait);
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	if (linked)
		rk_rga_job_put(job);
}

static void rk_rga_job_forget_release_fence_fd(struct rk_rga_job *job, int fd)
{
	if (!job || fd < 0)
		return;
	if (job->release_fence_fd == fd)
		job->release_fence_fd = -1;
}

static void rk_rga_job_install_fd(struct rk_rga_job *job,
				  struct sync_file *sync_file)
{
	int fd = job->release_fence_fd;

	rk_rga_fence_install_fd(fd, sync_file);
	rk_rga_job_forget_release_fence_fd(job, fd);
}

static void rk_rga_job_abort_fd(struct rk_rga_job *job,
				struct sync_file *sync_file)
{
	int fd = job->release_fence_fd;

	rk_rga_fence_abort_fd(fd, sync_file);
	rk_rga_job_forget_release_fence_fd(job, fd);
}

static void rk_rga_job_acquire_work(struct work_struct *work);

static void rk_rga_job_init(struct rk_rga_job *job)
{
	INIT_LIST_HEAD(&job->node);
	INIT_LIST_HEAD(&job->session_node);
	rk_rga_job_init_first_exec(job);
	INIT_WORK(&job->acquires.work, rk_rga_job_acquire_work);
	job->acquires.job = job;
	refcount_set(&job->refs, 1);
	init_waitqueue_head(&job->wait);
	atomic_set(&job->acquires.pending_count, 0);
	atomic_set(&job->acquires.work_queued, 0);
	job->release_fence_fd = -1;
}

static u8 rk_rga_job_priority_from_tasks(const struct rga_req *tasks,
					 u32 task_count)
{
	u8 priority = 0;

	for (u32 i = 0; i < task_count; i++)
		priority = max_t(u8, priority,
				 min_t(u8, tasks[i].priority,
				       RK_RGA_SCHED_PRIORITY_MAX));

	return priority;
}

static int rk_rga_prepare_tasks_locked(struct rk_rga_session *session,
				       struct rga_req *tasks,
				       __u32 task_count,
				       __s32 acquire_fence_fd,
				       struct rk_rga_import ***imports_out,
				       u32 *import_count_out,
				       struct rk_rga_task_imports **task_imports_out,
				       struct dma_fence ***fences_out,
				       u32 *fence_count_out,
				       struct rk_rga_acquire_fd *acquire_fds,
				       u32 *acquire_fd_count)
{
	struct dma_fence **fences;
	struct rk_rga_import **imports;
	struct rk_rga_task_imports *task_imports;
	u32 fence_count = 0;
	u32 import_count = 0;
	size_t fence_bytes;
	size_t import_bytes;
	size_t task_import_bytes;
	int ret;

	import_bytes = array_size(task_count, 9 * sizeof(*imports));
	if (import_bytes == SIZE_MAX)
		return -EOVERFLOW;
	fence_bytes = array_size(task_count + 1, sizeof(*fences));
	if (fence_bytes == SIZE_MAX)
		return -EOVERFLOW;
	task_import_bytes = array_size(task_count, sizeof(*task_imports));
	if (task_import_bytes == SIZE_MAX)
		return -EOVERFLOW;

	imports = kzalloc(import_bytes, GFP_KERNEL);
	if (!imports)
		return -ENOMEM;

	task_imports = kzalloc(task_import_bytes, GFP_KERNEL);
	if (!task_imports) {
		kfree(imports);
		return -ENOMEM;
	}

	fences = kzalloc(fence_bytes, GFP_KERNEL);
	if (!fences) {
		kfree(task_imports);
		kfree(imports);
		return -ENOMEM;
	}

	*acquire_fd_count = 0;

	ret = rk_rga_get_fence_fd(acquire_fence_fd,
				  !tasks[0].feature.user_close_fence,
				  fences, &fence_count,
				  acquire_fds, acquire_fd_count,
				  RGA_TASK_NUM_MAX + 1);
	if (ret)
		goto err_put_resources;

	/*
	 * Take every acquire fd before anything can refuse the request: a
	 * kernel-owned fd is closed on preparation failure too, which needs
	 * it recorded first.
	 */
	for (u32 i = 0; i < task_count; i++) {
		ret = rk_rga_get_fence_fd(tasks[i].in_fence_fd,
					  !tasks[i].feature.user_close_fence,
					  fences, &fence_count,
					  acquire_fds, acquire_fd_count,
					  RGA_TASK_NUM_MAX + 1);
		if (ret)
			goto err_put_resources;
	}

	/* Check every direct image before importing any of them. */
	for (u32 i = 0; i < task_count; i++) {
		if (tasks[i].handle_flag & 1)
			continue;
		ret = rk_rga_preflight_direct_task(&tasks[i]);
		if (ret)
			goto err_put_resources;
	}

	for (u32 i = 0; i < task_count; i++) {
		struct rga_req *task = &tasks[i];

		if (task->handle_flag & 1)
			ret = rk_rga_resolve_task_handles_locked(session, task,
								 imports,
								 &import_count,
								 &task_imports[i]);
		else
			ret = rk_rga_resolve_task_direct_buffers(session->rga,
								task, imports,
								&import_count,
								&task_imports[i]);
		if (ret)
			goto err_put_resources;

		ret = rk_rga_validate_task_import_aliases(task,
							 &task_imports[i]);
		if (ret)
			goto err_put_resources;
	}

	*imports_out = imports;
	*import_count_out = import_count;
	*task_imports_out = task_imports;
	*fences_out = fences;
	*fence_count_out = fence_count;

	return 0;

err_put_resources:
	kfree(task_imports);
	rk_rga_put_import_array(imports, import_count);
	rk_rga_put_fence_array(fences, fence_count);
	rk_rga_close_kernel_acquire_fds(acquire_fds, *acquire_fd_count);

	return ret;
}

static int rk_rga_copy_gauss_coeffs(struct rga_req *tasks, u32 task_count,
				    u32 **coeffs_out)
{
	u32 *coeffs = NULL;
	int ret = 0;

	for (u32 i = 0; i < task_count; i++) {
		struct rga_req *task = &tasks[i];
		u32 user_coeffs[3];

		if (!task->gauss_config.size)
			continue;

		if (task->gauss_config.size != 3 || !task->gauss_config.coe_ptr) {
			ret = -EINVAL;
			goto err_free;
		}

		if (!coeffs) {
			coeffs = kcalloc(task_count, sizeof(*coeffs), GFP_KERNEL);
			if (!coeffs) {
				ret = -ENOMEM;
				goto err_free;
			}
		}

		if (copy_from_user(user_coeffs,
				   u64_to_user_ptr(task->gauss_config.coe_ptr),
				   sizeof(user_coeffs))) {
			ret = -EFAULT;
			goto err_free;
		}

		coeffs[i] = FIELD_PREP(RK_RGA2_GAUSS_COE0, user_coeffs[0]) |
			    FIELD_PREP(RK_RGA2_GAUSS_COE1, user_coeffs[1]) |
			    FIELD_PREP(RK_RGA2_GAUSS_COE2, user_coeffs[2]);
	}

	*coeffs_out = coeffs;

	return 0;

err_free:
	kfree(coeffs);

	return ret;
}

static int rk_rga_job_clone_request_locked(struct rk_rga_request *request,
					   struct rk_rga_job **job_out)
{
	struct dma_fence **fences = NULL;
	struct rk_rga_import **imports = NULL;
	struct rk_rga_job *job;
	size_t bytes;

	if (!request->configured || !request->task_imports)
		return -EINVAL;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return -ENOMEM;
	rk_rga_job_init(job);

	bytes = array_size(request->task_count, sizeof(*job->tasks));
	if (bytes == SIZE_MAX) {
		kfree(job);
		return -EOVERFLOW;
	}

	job->tasks = kmemdup(request->tasks, bytes, GFP_KERNEL);
	if (!job->tasks) {
		kfree(job);
		return -ENOMEM;
	}

	bytes = array_size(request->task_count, sizeof(*job->task_imports));
	if (bytes == SIZE_MAX) {
		rk_rga_job_free(job);
		return -EOVERFLOW;
	}
	job->task_imports = kmemdup(request->task_imports, bytes, GFP_KERNEL);
	if (!job->task_imports) {
		rk_rga_job_free(job);
		return -ENOMEM;
	}

	if (request->gauss_coeffs) {
		bytes = array_size(request->task_count,
				   sizeof(*job->gauss_coeffs));
		if (bytes == SIZE_MAX) {
			rk_rga_job_free(job);
			return -EOVERFLOW;
		}

		job->gauss_coeffs = kmemdup(request->gauss_coeffs, bytes,
					    GFP_KERNEL);
		if (!job->gauss_coeffs) {
			rk_rga_job_free(job);
			return -ENOMEM;
		}
	}

	if (request->import_count) {
		bytes = array_size(request->import_count, sizeof(*imports));
		if (bytes == SIZE_MAX) {
			rk_rga_job_free(job);
			return -EOVERFLOW;
		}

		imports = kmemdup(request->imports, bytes, GFP_KERNEL);
		if (!imports) {
			rk_rga_job_free(job);
			return -ENOMEM;
		}

		for (u32 i = 0; i < request->import_count; i++)
			refcount_inc(&imports[i]->refs);
	}

	if (request->acquire_fence_count) {
		bytes = array_size(request->acquire_fence_count,
				   sizeof(*fences));
		if (bytes == SIZE_MAX) {
			rk_rga_put_import_array(imports, request->import_count);
			rk_rga_job_free(job);
			return -EOVERFLOW;
		}

		fences = kmemdup(request->acquire_fences, bytes, GFP_KERNEL);
		if (!fences) {
			rk_rga_put_import_array(imports, request->import_count);
			rk_rga_job_free(job);
			return -ENOMEM;
		}

		for (u32 i = 0; i < request->acquire_fence_count; i++)
			dma_fence_get(fences[i]);
	}

	job->imports = imports;
	job->import_count = request->import_count;
	job->acquires.fences = fences;
	job->acquires.count = request->acquire_fence_count;
	job->task_count = request->task_count;
	job->sync_mode = request->sync_mode;
	job->priority = rk_rga_job_priority_from_tasks(job->tasks, job->task_count);
	job->rga = request->rga;
	atomic_inc(&request->rga->prepared_job_count);

	*job_out = job;

	return 0;
}

static int rk_rga_job_take_prepared(struct rk_rga_service *rga,
				    struct rga_req *tasks, u32 task_count,
				    struct rk_rga_task_imports *task_imports,
				    __u32 sync_mode,
				    struct rk_rga_import **imports,
				    u32 import_count,
				    struct dma_fence **fences,
				    u32 fence_count,
				    u32 *gauss_coeffs,
				    struct rk_rga_job **job_out)
{
	struct rk_rga_job *job;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return -ENOMEM;
	rk_rga_job_init(job);

	job->tasks = tasks;
	job->task_imports = task_imports;
	job->task_count = task_count;
	job->sync_mode = sync_mode;
	job->imports = imports;
	job->import_count = import_count;
	job->acquires.fences = fences;
	job->acquires.count = fence_count;
	job->gauss_coeffs = gauss_coeffs;
	job->rga = rga;
	job->priority = rk_rga_job_priority_from_tasks(job->tasks, job->task_count);
	atomic_inc(&rga->prepared_job_count);

	*job_out = job;

	return 0;
}

static int rk_rga_job_acquire_status(struct rk_rga_job *job, bool *pending)
{
	for (u32 i = 0; i < job->acquires.count; i++) {
		int status = dma_fence_get_status(job->acquires.fences[i]);

		if (status < 0)
			return status;
		if (!status)
			*pending = true;
	}

	return 0;
}

static void rk_rga_job_set_acquire_result(struct rk_rga_job *job, int result)
{
	if (result < 0 && !READ_ONCE(job->acquires.result))
		WRITE_ONCE(job->acquires.result, result);
}

static void rk_rga_job_set_waiting_acquire(struct rk_rga_job *job,
					   bool waiting)
{
	struct rk_rga_session *session = READ_ONCE(job->session);
	unsigned long flags;

	if (!session) {
		WRITE_ONCE(job->acquires.waiting, waiting);
		return;
	}

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session == session && job->session_linked)
		job->acquires.waiting = waiting;
	spin_unlock_irqrestore(&session->job_lock, flags);
}

static void rk_rga_job_abort_acquire_state(struct rk_rga_job *job,
					   int result)
{
	struct rk_rga_session *session = READ_ONCE(job->session);
	unsigned long flags;

	if (!session) {
		if (READ_ONCE(job->acquires.waiting)) {
			rk_rga_job_set_acquire_result(job, result);
			WRITE_ONCE(job->acquires.waiting, false);
		}
		return;
	}

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session == session && job->session_linked &&
	    job->acquires.waiting) {
		rk_rga_job_set_acquire_result(job, result);
		job->acquires.waiting = false;
	}
	spin_unlock_irqrestore(&session->job_lock, flags);
}

static bool
rk_rga_session_begin_acquire_dispatch(struct rk_rga_session *session,
				      struct rk_rga_job *job)
{
	unsigned long flags;
	bool dispatch = false;

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session == session && job->session_linked &&
	    job->acquires.waiting) {
		job->acquires.waiting = false;
		if (!session->closing) {
			session->dispatching_jobs++;
			dispatch = true;
		}
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	return dispatch;
}

static void rk_rga_job_queue_acquire_work(struct rk_rga_job *job)
{
	if (atomic_cmpxchg(&job->acquires.work_queued, 0, 1) == 0)
		queue_work(system_highpri_wq, &job->acquires.work);
}

static bool rk_rga_job_is_pending_acquire(struct rk_rga_job *job)
{
	return job->acquires.waiting;
}

static void rk_rga_job_abort_pending_acquire(struct rk_rga_job *job,
					     int result)
{
	rk_rga_job_abort_acquire_state(job, result);
	/*
	 * Queue only if this cancel is the decrement that reached zero. Reading
	 * the count instead would let a concurrent callback's decrement be
	 * observed here, so both parties would call into the job after the
	 * acquire work had already run and dropped the last reference.
	 */
	if (rk_rga_job_cancel_acquire_callbacks(job))
		rk_rga_job_queue_acquire_work(job);
}

static void rk_rga_session_abort_pending_acquire_jobs(
	struct rk_rga_session *session, int result)
{
	for (;;) {
		struct rk_rga_job *job = NULL;
		unsigned long flags;
		bool found = false;

		spin_lock_irqsave(&session->job_lock, flags);
		list_for_each_entry(job, &session->jobs, session_node) {
			if (rk_rga_job_is_pending_acquire(job)) {
				rk_rga_job_set_acquire_result(job, result);
				job->acquires.waiting = false;
				rk_rga_job_get(job);
				found = true;
				break;
			}
		}
		if (!found)
			job = NULL;
		spin_unlock_irqrestore(&session->job_lock, flags);

		if (!job)
			return;

		rk_rga_job_abort_pending_acquire(job, result);
		rk_rga_job_put(job);
	}
}

static bool rk_rga_pending_job_can_run_on_core_mask(
	struct rk_rga_job *job, u32 available_core_mask)
{
	/*
	 * A pending-acquire job has not dispatched, and every later task must
	 * also be runnable after its predecessor completes. The task array and
	 * imported-resource count remain immutable while a job reference is
	 * held.
	 */
	if (!job->tasks || !job->task_count)
		return false;

	for (u32 i = 0; i < job->task_count; i++) {
		const struct rga_req *task = &job->tasks[i];
		u32 eligible_core_mask = 0;
		u32 type_mask;

		if (rk_rga_task_hw_type_mask(job, i, &type_mask))
			return false;

		if (type_mask & RK_RGA_HW_TYPE_MASK_RGA3)
			eligible_core_mask |= RK_RGA_CORE_RGA3_MASK;
		if (type_mask & RK_RGA_HW_TYPE_MASK_RGA2)
			eligible_core_mask |= RK_RGA_CORE_RGA2_MASK;

		if (task->core)
			eligible_core_mask &= task->core;
		if (!(eligible_core_mask & available_core_mask))
			return false;
	}

	return true;
}

static struct rk_rga_job *
rk_rga_session_take_incompatible_pending_acquire_job(
	struct rk_rga_session *session, u32 available_core_mask, int result)
{
	struct rk_rga_job *job;
	unsigned long flags;

	spin_lock_irqsave(&session->job_lock, flags);
	list_for_each_entry(job, &session->jobs, session_node) {
		if (!rk_rga_job_is_pending_acquire(job))
			continue;

		/*
		 * This path is used only when the snapshot allocation fails.
		 * rk_rga_pending_job_can_run_on_core_mask() and its task-profile
		 * validators only read immutable job/task fields and perform no
		 * allocation, locking, or sleeping, so validation is safe under
		 * job_lock.
		 */
		if (rk_rga_pending_job_can_run_on_core_mask(
			    job, available_core_mask))
			continue;

		rk_rga_job_set_acquire_result(job, result);
		job->acquires.waiting = false;
		rk_rga_job_get(job);
		spin_unlock_irqrestore(&session->job_lock, flags);
		return job;
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	return NULL;
}

static void
rk_rga_session_abort_incompatible_pending_acquire_jobs_slow(
	struct rk_rga_session *session, u32 available_core_mask, int result)
{
	struct rk_rga_job *job;

	for (;;) {
		job = rk_rga_session_take_incompatible_pending_acquire_job(
			session, available_core_mask, result);
		if (!job)
			return;

		rk_rga_job_abort_pending_acquire(job, result);
		rk_rga_job_put(job);
	}
}

static void
rk_rga_session_abort_incompatible_pending_acquire_jobs(
	struct rk_rga_session *session, u32 available_core_mask, int result)
{
	struct rk_rga_job **jobs;
	struct rk_rga_job *job;
	unsigned long flags;
	size_t capacity = 0;
	size_t count = 0;

	spin_lock_irqsave(&session->job_lock, flags);
	list_for_each_entry(job, &session->jobs, session_node) {
		if (rk_rga_job_is_pending_acquire(job))
			capacity++;
	}
	spin_unlock_irqrestore(&session->job_lock, flags);
	if (!capacity)
		return;

	jobs = kcalloc(capacity, sizeof(*jobs), GFP_KERNEL);
	if (!jobs) {
		/* Topology loss must not leave impossible fences pinned. */
		rk_rga_session_abort_incompatible_pending_acquire_jobs_slow(
			session, available_core_mask, result);
		return;
	}

	spin_lock_irqsave(&session->job_lock, flags);
	list_for_each_entry(job, &session->jobs, session_node) {
		if (count == capacity)
			break;
		if (!rk_rga_job_is_pending_acquire(job))
			continue;

		rk_rga_job_get(job);
		jobs[count++] = job;
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	for (size_t i = 0; i < count; i++) {
		job = jobs[i];
		if (READ_ONCE(job->acquires.waiting) &&
		    !rk_rga_pending_job_can_run_on_core_mask(
			    job, available_core_mask))
			rk_rga_job_abort_pending_acquire(job, result);
		rk_rga_job_put(job);
	}
	kfree(jobs);
}

static void
rk_rga_abort_incompatible_pending_acquire_jobs(struct rk_rga_service *rga,
						int result)
{
	struct rk_rga_session *session;
	u32 available_core_mask = rk_rga_available_core_mask(rga);

	mutex_lock(&rga->session_lock);
	list_for_each_entry(session, &rga->sessions, service_node)
		rk_rga_session_abort_incompatible_pending_acquire_jobs(
			session, available_core_mask, result);
	mutex_unlock(&rga->session_lock);
}

static void rk_rga_job_acquire_cb(struct dma_fence *fence,
				  struct dma_fence_cb *cb)
{
	struct rk_rga_fence_waiter *waiter =
		container_of(cb, struct rk_rga_fence_waiter, cb);
	struct rk_rga_acquire_set *set = xchg(&waiter->set, NULL);
	struct rk_rga_job *job;
	int status;

	if (!set)
		return;
	job = READ_ONCE(set->job);
	if (WARN_ON_ONCE(!job))
		return;

	status = dma_fence_get_status_locked(fence);
	if (status < 0)
		rk_rga_job_set_acquire_result(job, status);

	if (atomic_dec_and_test(&set->pending_count))
		rk_rga_job_queue_acquire_work(job);
}

static void
rk_rga_job_publish_armed_acquire_callbacks(struct rk_rga_job *job)
{
	/*
	 * The initial count is an arming sentinel: callbacks may run while later
	 * entries are initialized, but none can reach zero before every waiter is
	 * either registered or retired. Publish waiting_acquire only after that
	 * point, so abort paths never remove an uninitialized callback. Dropping
	 * the sentinel then gives exactly one callback, abort, or this path the
	 * zero-crossing right to queue acquire_work.
	 */
	rk_rga_job_set_waiting_acquire(job, true);
	if (atomic_dec_and_test(&job->acquires.pending_count))
		rk_rga_job_queue_acquire_work(job);
}

static int rk_rga_job_arm_acquire_callbacks(struct rk_rga_job *job)
{
	struct rk_rga_fence_waiter *waiters;
	int ret;

	waiters = kcalloc(job->acquires.count, sizeof(*waiters),
			 GFP_KERNEL);
	if (!waiters)
		return -ENOMEM;

	job->acquires.waiters = waiters;
	atomic_set(&job->acquires.pending_count, 1);
	atomic_set(&job->acquires.work_queued, 0);
	WRITE_ONCE(job->acquires.result, 0);

	for (u32 i = 0; i < job->acquires.count; i++) {
		struct dma_fence *fence = job->acquires.fences[i];
		int status;

		status = dma_fence_get_status(fence);
		if (status < 0) {
			rk_rga_job_set_acquire_result(job, status);
			continue;
		}
		if (status > 0)
			continue;

		atomic_inc(&job->acquires.pending_count);
		waiters[i].set = &job->acquires;
		ret = dma_fence_add_callback(fence, &waiters[i].cb,
					     rk_rga_job_acquire_cb);
		if (ret == -ENOENT) {
			WRITE_ONCE(waiters[i].set, NULL);
			status = dma_fence_get_status(fence);
			if (status < 0)
				rk_rga_job_set_acquire_result(job, status);
			if (atomic_dec_and_test(&job->acquires.pending_count))
				rk_rga_job_queue_acquire_work(job);
		} else if (ret) {
			WRITE_ONCE(waiters[i].set, NULL);
			rk_rga_job_set_acquire_result(job, ret);
			if (atomic_dec_and_test(&job->acquires.pending_count))
				rk_rga_job_queue_acquire_work(job);
		}
	}

	rk_rga_job_publish_armed_acquire_callbacks(job);

	return 0;
}

static int rk_rga_job_prepare_release_fence(struct rk_rga_job *job)
{
	struct dma_fence *fence;

	if (job->sync_mode != RGA_BLIT_ASYNC)
		return 0;

	fence = rk_rga_fence_alloc(job->rga);
	if (IS_ERR(fence))
		return PTR_ERR(fence);

	job->release_fence = fence;

	return 0;
}

static void rk_rga_job_complete(struct rk_rga_job *job, int result)
{
	struct rk_rga_service *rga = job->rga;
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	struct rk_rga_hw *hw = rk_rga_job_hw(job);

	rk_rga_job_record_hw_stats(job);
	WRITE_ONCE(job->result, result);
	/* Publish the result before waking synchronous waiters. */
	smp_store_release(&job->done, true);
	if (exec)
		exec->hw = NULL;
	rk_rga_fence_signal(job->release_fence, result);
	wake_up_all(&job->wait);
	if (rga)
		atomic_inc(&rga->completed_job_count);
	if (hw)
		rk_rga_hw_put(hw);
	rk_rga_job_unlink_session(job);
}

static void rk_rga_job_complete_queued(struct rk_rga_job *job, int result)
{
	rk_rga_job_complete(job, result);
	rk_rga_job_put(job);
}

static int rk_rga_job_replace_exec(struct rk_rga_job *job, u32 task_index)
{
	struct rk_rga_task_exec *old = READ_ONCE(job->current_exec);
	struct rk_rga_task_exec *successor;

	if (!old || old->state != RK_RGA_TASK_EXEC_RETIRED)
		return -EUCLEAN;
	successor = rk_rga_task_exec_alloc_successor(job, task_index);
	if (!successor)
		return -ENOMEM;
	/*
	 * A timeout, fault event or threaded IRQ can still hold the retired
	 * execution, so it stays on the job's list until the job is released.
	 */
	WRITE_ONCE(job->current_exec, successor);

	return 0;
}

static int rk_rga_job_advance_task(struct rk_rga_job *job, int result)
{
	int ret;

	if (result)
		return 0;
	if (job->current_task + 1 >= job->task_count)
		return 0;

	ret = rk_rga_job_replace_exec(job, job->current_task + 1);
	if (ret)
		return ret;
	job->current_task++;
	job->unmappable_hw_type_mask = 0;

	return 1;
}

static void rk_rga_job_release_hw(struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = READ_ONCE(job->current_exec);
	struct rk_rga_hw *hw = rk_rga_job_hw(job);

	if (!hw)
		return;

	exec->hw = NULL;
	rk_rga_hw_put(hw);
}

static void rk_rga_hw_dispatch(struct rk_rga_hw *hw);
static void rk_rga_hw_timeout_work(struct work_struct *work);
static void rk_rga_hw_iommu_fault_work(struct work_struct *work);
static bool rk_rga_hw_mark_iommu_fault(struct rk_rga_hw *hw);
static bool
rk_rga_hw_take_iommu_fault_ref(struct rk_rga_hw *hw,
			       struct rk_rga_task_exec_ref *fault);
static bool
rk_rga_hw_iommu_fault_matches_locked(
	struct rk_rga_hw *hw, const struct rk_rga_task_exec_ref *fault);
static void rk_rga_hw_abort_queued_jobs(struct rk_rga_hw *hw, int result);
static void rk_rga_hw_fail_resume(struct rk_rga_hw *hw);
static int rk_rga_hw_abort_jobs(struct rk_rga_hw *hw, int result);
static int rk_rga_job_queue_ref(struct rk_rga_job *job, bool take_ref);
static int rk_rga_job_queue_on_hw(struct rk_rga_job *job, struct rk_rga_hw *hw,
				  bool take_ref);

static inline u32 rk_rga_read(struct rk_rga_hw *hw, u32 offset)
{
	return readl(hw->regs + offset);
}

static inline void rk_rga_write(struct rk_rga_hw *hw, u32 value, u32 offset)
{
	writel(value, hw->regs + offset);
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

	if (!(csc->flag & RK_RGA_FULL_CSC_ENABLE))
		return;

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

static void rk_rga2_read_irq_status(struct rk_rga_hw *hw,
				    struct rk_rga_task_exec *exec)
{
	exec->intr_status = rk_rga_read(hw, RK_RGA2_INT);
	exec->hw_status = rk_rga_read(hw, RK_RGA2_STATUS2);
	exec->cmd_status = rk_rga_read(hw, RK_RGA2_STATUS1);
	exec->work_cycle = rk_rga_read(hw, RK_RGA2_WORK_CNT);
	exec->parse_status = rk_rga_read(hw, RK_RGA2_INTR_STATUS2);
}

static void rk_rga3_read_irq_status(struct rk_rga_hw *hw,
				    struct rk_rga_task_exec *exec)
{
	exec->intr_status = rk_rga_read(hw, RK_RGA3_INT_RAW);
	exec->hw_status = rk_rga_read(hw, RK_RGA3_STATUS0);
	exec->cmd_status = rk_rga_read(hw, RK_RGA3_CMD_STATE);
	exec->work_cycle = 0;
	exec->parse_status = 0;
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
static u32 rk_rga2_line_irq_ack(u32 intr)
{
	intr &= ~(RK_RGA2_INT_DONE_MASK | RK_RGA2_INT_ERROR_MASK |
		  RK_RGA2_INT_LINE_MASK | RK_RGA2_INT_CLEAR_MASK);

	return intr | RK_RGA2_INT_LINE_RD_CLEAR | RK_RGA2_INT_LINE_WR_CLEAR;
}

static void rk_rga2_clear_line_irq(struct rk_rga_hw *hw)
{
	rk_rga_write(hw, rk_rga2_line_irq_ack(rk_rga_read(hw, RK_RGA2_INT)),
		     RK_RGA2_INT);
}

static void rk_rga3_clear_irq(struct rk_rga_hw *hw)
{
	rk_rga_write(hw, RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK,
		     RK_RGA3_INT_CLR);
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

/*
 * Put the MMU serving this core back into translation after the core's reset.
 * The MMU register bank sits inside the block that was reset, so the reset can
 * return its directory address, fault interrupt mask and paging enable to
 * their reset values while runtime PM keeps the MMU active.  An IOTLB flush
 * restores none of those and cannot fail.  Probe refuses a translated core
 * that rockchip-iommu does not serve, so there is no other provider to handle.
 *
 * run_lock serializes the restores of this core, the caller has released the
 * reset, and this driver never attaches or detaches a domain.
 */
static int rk_rga_hw_refresh_iommu(struct rk_rga_hw *hw)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);

	if (!hw->iommu_domain)
		return 0;

	ret = rockchip_iommu_restore(hw->dev);
	if (ret)
		return ret;
	atomic_inc(&hw->rga->iommu_refresh_count);

	return 0;
}

static void rk_rga_hw_mark_recovery_failed(struct rk_rga_hw *hw, int error)
{
	unsigned long flags;
	bool newly_failed = false;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (!hw->recovery_failed) {
		hw->recovery_failed = true;
		newly_failed = true;
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (!newly_failed)
		return;

	atomic_inc(&hw->rga->recovery_failure_count);
	dev_err(hw->dev,
		"%s core %d quarantined after recovery reset failure: %d\n",
		hw->match->name, hw->index, error);
}

/*
 * Finish a recovery reset that succeeded.  The reset is what stopped the
 * core's DMA, so a failed MMU restore does not turn it into a failed reset:
 * the caller still retires the job and releases its resources.  The core must
 * never be started again, though, because an MMU with paging off is bypass and
 * the next job would do DMA to physical addresses equal to its IOVAs.
 */
static void rk_rga_hw_restore_iommu_after_reset(struct rk_rga_hw *hw)
{
	int ret = rk_rga_hw_refresh_iommu(hw);

	if (!ret)
		return;

	dev_err(hw->dev, "%s IOMMU restore after recovery reset failed: %d\n",
		hw->match->name, ret);
	rk_rga_hw_mark_recovery_failed(hw, ret);
}

/*
 * A nonzero return means the reset did not prove that the core's DMA stopped.
 * Zero means it did.  The core can still have been quarantined, when its MMU
 * could not be restored; dispatch and admission honour that through
 * recovery_failed, so callers treat the job itself as stopped either way.
 */
static int rk_rga_hw_reset_for_recovery(struct rk_rga_hw *hw)
{
	int ret;

#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
	ret = READ_ONCE(hw->kunit_recovery_reset_result);
	if (ret)
		goto failed;
#endif

	if (hw->type == RK_RGA_HW_RGA3)
		ret = rk_rga3_soft_reset(hw);
	else
		ret = rk_rga2_soft_reset(hw);

	if (!ret) {
		rk_rga_hw_restore_iommu_after_reset(hw);
		return 0;
	}

	dev_warn(hw->dev, "%s soft reset during recovery failed: %d\n",
		 hw->match->name, ret);

	if (!hw->resets)
		goto failed;

	ret = rk_rga_hw_reset_controls(hw);
	if (ret) {
		dev_warn(hw->dev,
			 "%s reset-control recovery fallback failed: %d\n",
			 hw->match->name, ret);
		goto failed;
	}

	rk_rga_hw_restore_iommu_after_reset(hw);

	return 0;

failed:
	rk_rga_hw_mark_recovery_failed(hw, ret);

	return ret;
}

static u32 rk_rga2_start_sys_ctrl(const struct rk_rga_hw_match *match)
{
	u32 sys_ctrl = RK_RGA2_SYS_CTRL_AUTO_CKG |
		       RK_RGA2_SYS_CTRL_CMD_MODE;

	if (!(match->quirks & RK_RGA_QUIRK_RGA2_DISABLE_AUTO_RST))
		sys_ctrl |= RK_RGA2_SYS_CTRL_AUTO_RST;

	return sys_ctrl;
}

static u32 rk_rga3_start_sys_ctrl(const struct rk_rga_hw_match *match)
{
	u32 sys_ctrl = RK_RGA3_SYS_CTRL_CMD_MODE;

	if (match->quirks & RK_RGA_QUIRK_RGA3_LOGIC_CLK_ON)
		sys_ctrl |= RK_RGA3_SYS_CTRL_RGA_LGC_CLK_ON;

	return sys_ctrl;
}

static const struct rga_pre_intr_info *
rk_rga_task_exec_pre_intr(const struct rk_rga_task_exec *exec);
static const struct rk_rga_task_plan *
rk_rga_task_exec_plan(const struct rk_rga_task_exec *exec);
static int rk_rga_task_exec_write_full_csc(struct rk_rga_hw *hw,
					   const struct rk_rga_task_exec *exec);
static int rk_rga_hw_schedule_timeout(struct rk_rga_hw *hw,
				      struct rk_rga_task_exec *exec);
static void rk_rga_hw_cancel_timeout(struct rk_rga_hw *hw);

/*
 * The slot is filled well before the task starts, so an interrupt the core had
 * latched earlier can already be recorded against it.  Drop that record with
 * the latch: only an interrupt the task itself raises may retire it.  The IRQ
 * thread checks irq_seen for the same reason.
 */
static void rk_rga_task_exec_forget_irq(struct rk_rga_hw *hw,
					struct rk_rga_task_exec *exec)
{
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->type == RK_RGA_HW_RGA3)
		rk_rga3_clear_irq(hw);
	else
		rk_rga2_clear_irq(hw);
	exec->irq_result = 0;
	exec->irq_seen = false;
	spin_unlock_irqrestore(&hw->job_lock, flags);
}

static int rk_rga2_execution_publish_and_start(struct rk_rga_hw *hw,
					       struct rk_rga_task_exec *exec)
{
	const struct rga_pre_intr_info *intr = rk_rga_task_exec_pre_intr(exec);
	u32 sys_ctrl = rk_rga2_start_sys_ctrl(hw->match);
	u32 int_enable = RK_RGA2_INT_ENABLE_MASK |
			 rk_rga2_pre_intr_int_enable(intr);
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (!intr || exec->hw != hw || !exec->cmd_ready)
		return -EUCLEAN;
	exec->hw_start_ns = ktime_get_ns();
	ret = rk_rga_hw_schedule_timeout(hw, exec);
	if (ret)
		goto err_start;
	dma_wmb();

	if (hw->match->quirks & RK_RGA_QUIRK_RGA2_DISABLE_AUTO_RST) {
		ret = rk_rga2_soft_reset(hw);
		if (ret)
			goto err_timeout;
	}

	rk_rga_task_exec_forget_irq(hw, exec);
	ret = rk_rga_task_exec_write_full_csc(hw, exec);
	if (ret)
		goto err_timeout;
	if (intr->enable) {
		u32 read_line = rk_rga2_pre_intr_read_line(intr);
		u32 write_line = rk_rga2_pre_intr_write_line(intr);

		if (intr->read_intr_en)
			rk_rga_write(hw, read_line, RK_RGA2_READ_LINE_CNT);
		if (intr->write_intr_en)
			rk_rga_write(hw, write_line, RK_RGA2_WRITE_LINE_CNT);
		sys_ctrl |= rk_rga2_pre_intr_sys_ctrl(intr);
	}
	rk_rga_write(hw, rk_rga_read(hw, RK_RGA2_INT) |
		     int_enable, RK_RGA2_INT);
	rk_rga_write(hw, lower_32_bits(exec->cmd_dma), RK_RGA2_CMD_BASE);
	rk_rga_write(hw, sys_ctrl, RK_RGA2_SYS_CTRL);
	rk_rga_write(hw, rk_rga_read(hw, RK_RGA2_CMD_CTRL) |
		     RK_RGA2_CMD_CTRL_CMD_LINE_ST, RK_RGA2_CMD_CTRL);
	atomic_inc(&hw->rga->started_job_count);
	rk_rga_count_core(hw->rga->started_core_count, hw);

	return 0;

err_timeout:
	rk_rga_hw_cancel_timeout(hw);
err_start:
	exec->hw_start_ns = 0;
	return ret;
}

static int rk_rga3_execution_publish_and_start(struct rk_rga_hw *hw,
					       struct rk_rga_task_exec *exec)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (exec->hw != hw || !exec->cmd_ready ||
	    !rk_rga_task_exec_plan(exec))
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

static bool
rk_rga_hw_take_timeout_ref(struct rk_rga_hw *hw,
			   struct rk_rga_task_exec_ref *ref)
{
	unsigned long flags;
	bool taken;

	/*
	 * Cancelling does not wait for a worker that is already running, so an
	 * expiry meant for the last task can get here after the next one armed
	 * the timer.  The timer is armed under job_lock with its reference:
	 * while it is pending, the reference belongs to that later expiry.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	taken = !delayed_work_pending(&hw->timeout_work) &&
		rk_rga_task_exec_ref_valid(&hw->timeout_ref) &&
		rk_rga_task_exec_ref_move(ref, &hw->timeout_ref);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return taken;
}

static void rk_rga_hw_cancel_timeout(struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec_ref ref = {};

	cancel_delayed_work(&hw->timeout_work);
	if (rk_rga_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&ref));
}

static void rk_rga_hw_cancel_timeout_sync(struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec_ref ref = {};

	cancel_delayed_work_sync(&hw->timeout_work);
	if (rk_rga_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&ref));
}

static int rk_rga_hw_schedule_timeout(struct rk_rga_hw *hw,
				      struct rk_rga_task_exec *exec)
{
	struct rk_rga_task_exec_ref old = {};
	struct rk_rga_task_exec_ref next = {};
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->active_ref.exec != exec ||
	    hw->active_ref.generation != exec->generation) {
		ret = -ESTALE;
	} else if (hw->timeout_ref.exec != exec ||
		   hw->timeout_ref.generation != exec->generation) {
		if (!rk_rga_task_exec_ref_clone(&next, &hw->active_ref)) {
			ret = -EUCLEAN;
		} else {
			if (rk_rga_task_exec_ref_valid(&hw->timeout_ref))
				WARN_ON_ONCE(!rk_rga_task_exec_ref_move(
						     &old, &hw->timeout_ref));
			WARN_ON_ONCE(!rk_rga_task_exec_ref_move(
					     &hw->timeout_ref, &next));
		}
	}
	if (!ret)
		mod_delayed_work(system_wq, &hw->timeout_work,
				 msecs_to_jiffies(RK_RGA_JOB_TIMEOUT_MS));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (rk_rga_task_exec_ref_valid(&old))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&old));

	return ret;
}

static int rk_rga2_irq_result(const struct rk_rga_task_exec *exec)
{
	if (exec->intr_status & RK_RGA2_INT_CONFIG_ERR)
		return -EACCES;
	if (exec->intr_status & RK_RGA2_INT_ERROR_INT_FLAG)
		return -EFAULT;
	if (exec->intr_status & RK_RGA2_INT_MMU_INT_FLAG)
		return -EACCES;
	if (exec->intr_status & RK_RGA2_INT_SCL_ERROR_INTR)
		return -EACCES;
	if (exec->intr_status & RK_RGA2_INT_FBCIN_DEC_ERROR)
		return -EACCES;
	if (exec->hw_status & (RK_RGA2_STATUS2_RPP_ERROR |
			      RK_RGA2_STATUS2_BUS_ERROR))
		return -EFAULT;

	return -EFAULT;
}

static void rk_rga2_log_parse_error(struct rk_rga_hw *hw,
				    const struct rk_rga_task_exec *exec)
{
	u32 status = exec->parse_status;

	dev_err_ratelimited(hw->dev,
			    "RGA2 config error: intr=%#x parse_status=%#x\n",
			    exec->intr_status, status);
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

static int rk_rga3_irq_result(const struct rk_rga_task_exec *exec)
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

static int rk_rga_irq_completion_result(enum rk_rga_hw_type type,
					const struct rk_rga_task_exec *exec)
{
	if (type == RK_RGA_HW_RGA3)
		return exec->intr_status & RK_RGA3_INT_ERROR_MASK ?
		       rk_rga3_irq_result(exec) : 0;
	if (type == RK_RGA_HW_RGA2)
		return exec->intr_status & RK_RGA2_INT_ERROR_MASK ?
		       rk_rga2_irq_result(exec) : 0;

	return -EINVAL;
}

static int
rk_rga_task_exec_terminal_result(const struct rk_rga_task_exec *exec,
				 int result)
{
	return exec->iommu_fault_seen ? -EIO : result;
}

static irqreturn_t rk_rga_hw_irq_status(struct rk_rga_hw *hw,
					struct rk_rga_task_exec *exec)
{
	bool done;
	bool error;

	if (hw->type == RK_RGA_HW_RGA3) {
		rk_rga3_read_irq_status(hw, exec);
		done = exec->intr_status & RK_RGA3_INT_DONE_MASK;
		error = exec->intr_status & RK_RGA3_INT_ERROR_MASK;
		if (!done && !error)
			return IRQ_NONE;
		exec->irq_seen = true;
		rk_rga3_clear_irq(hw);
	} else {
		rk_rga2_read_irq_status(hw, exec);
		done = exec->intr_status & RK_RGA2_INT_DONE_MASK;
		error = exec->intr_status & RK_RGA2_INT_ERROR_MASK;
		if (!done && !error) {
			if (exec->intr_status & RK_RGA2_INT_LINE_MASK) {
				rk_rga2_clear_line_irq(hw);
				return IRQ_HANDLED;
			}
			return IRQ_NONE;
		}
		exec->irq_seen = true;
		if (exec->intr_status & RK_RGA2_INT_CONFIG_ERR) {
			atomic_inc(&hw->rga->rga2_config_error_count);
			atomic_set(&hw->rga->rga2_last_config_intr,
				   exec->intr_status);
			atomic_set(&hw->rga->rga2_last_parse_status,
				   exec->parse_status);
		}
		rk_rga2_clear_irq(hw);
	}
	/*
	 * RGA3 keeps running after an error, and its shared line stays enabled
	 * until the thread runs, so a DONE can follow.  It must not turn the
	 * failed task into a good one or skip its recovery reset.
	 */
	if (!exec->irq_result) {
		exec->irq_result = rk_rga_irq_completion_result(hw->type, exec);
		if (exec->irq_result)
			atomic_inc(&hw->rga->irq_error_count);
	}

	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_rga_hw_clear_spurious_irq(struct rk_rga_hw *hw)
{
	u32 intr;

	if (hw->type == RK_RGA_HW_RGA3) {
		intr = rk_rga_read(hw, RK_RGA3_INT_RAW);
		if (!(intr & (RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK)))
			return IRQ_NONE;
		rk_rga3_clear_irq(hw);
	} else {
		intr = rk_rga_read(hw, RK_RGA2_INT);
		if (!(intr & (RK_RGA2_INT_DONE_MASK | RK_RGA2_INT_ERROR_MASK |
			      RK_RGA2_INT_LINE_MASK)))
			return IRQ_NONE;
		rk_rga2_clear_irq(hw);
	}

	atomic_inc(&hw->rga->irq_spurious_count);

	return IRQ_HANDLED;
}

struct rk_rga3_format_info {
	u8 pic_format;
	u8 bus_format;
	u8 pixel_width;
	u8 pix_swap;
	u8 yc_swap;
	bool rgb;
	bool yuv;
	bool alpha;
	bool yuv_sp;
	bool yuv420_sp;
	bool yuv10;
};

enum rk_rga_alpha_blend_mode {
	RK_RGA_ALPHA_NONE = 0,
	RK_RGA_ALPHA_BLEND_SRC,
	RK_RGA_ALPHA_BLEND_DST,
	RK_RGA_ALPHA_BLEND_SRC_OVER,
	RK_RGA_ALPHA_BLEND_DST_OVER,
	RK_RGA_ALPHA_BLEND_SRC_IN,
	RK_RGA_ALPHA_BLEND_DST_IN,
	RK_RGA_ALPHA_BLEND_SRC_OUT,
	RK_RGA_ALPHA_BLEND_DST_OUT,
	RK_RGA_ALPHA_BLEND_SRC_ATOP,
	RK_RGA_ALPHA_BLEND_DST_ATOP,
	RK_RGA_ALPHA_BLEND_XOR,
	RK_RGA_ALPHA_BLEND_CLEAR,
};

struct rk_rga3_bitblt_profile {
	struct rk_rga3_format_info src_fmt;
	struct rk_rga3_format_info bg_fmt;
	struct rk_rga3_format_info dst_fmt;
	u32 src_mode;
	u32 bg_mode;
	u32 dst_mode;
	u32 rotate_flags;
	bool alpha_blend;
	bool pattern_blend;
	bool swap_layers;
	bool color_key;
	bool overlap_copy;
};

struct rk_rga2_format_info {
	u8 hw_format;
	u8 pixel_width;
	u8 plane_width;
	u8 x_div;
	u8 y_div;
	bool rb_swap;
	bool alpha_swap;
	bool uv_swap;
	bool yuv;
	bool yuv400;
	bool yuv10;
	bool alpha;
	bool y4;
	bool y4_lut;
	bool packed_yuv420;
	bool packed_yuv422;
	bool planar_420;
};

struct rk_rga2_transform {
	u8 src_rot_mode;
	u8 src_mir_mode;
	u16 dst_act_w;
	u16 dst_act_h;
	bool rot_90;
	bool x_mirror;
	bool y_mirror;
};

struct rk_rga2_bitblt_profile {
	struct rk_rga2_format_info src_fmt;
	struct rk_rga2_format_info pat_fmt;
	struct rk_rga2_format_info dst_fmt;
	struct rk_rga2_transform transform;
	bool alpha_bitmap;
	bool color_key;
	bool osd;
};

struct rk_rga2_fill_profile {
	struct rk_rga2_format_info dst_fmt;
};

struct rk_rga2_palette_profile {
	struct rk_rga2_format_info dst_fmt;
};

/*
 * Immutable semantic command plan.  The userspace ABI request remains the
 * parser/validator input; emitters consume only this normalized, execution-
 * owned representation and the backend profile selected during planning.
 */
struct rk_rga_task_plan {
#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
	/* Set only for a direct-emitter fixture plan that KUnit will free. */
	struct kunit *kunit_test;
#endif
	enum rk_rga_hw_type hw_type;
	u8 render_mode;
	struct rga_img_info_t src;
	struct rga_img_info_t dst;
	struct rga_img_info_t pat;
	u16 alpha_rop_flag;
	struct rga_interp interp;
	u32 color_key_max;
	u32 color_key_min;
	u32 fg_color;
	u32 bg_color;
	struct rga_color_fill_t gr_color;
	struct rga_fading_t fading;
	u8 PD_mode;
	u16 rop_code;
	u8 bsfilter_flag;
	u8 palette_mode;
	u8 palette_shift;
	u8 yuv2rgb_mode;
	u8 endian_mode;
	u8 alpha_rop_mode;
	u8 src_trans_mode;
	u8 dither_mode;
	struct rga_full_csc full_csc;
	struct rga_mosaic_info mosaic_info;
	struct rga_osd_info osd_info;
	struct rga_pre_intr_info pre_intr_info;
	u8 fg_global_alpha;
	u8 bg_global_alpha;
	struct rga_feature feature;
	struct rga_csc_clip full_csc_clip;
	struct rga_rgba5551_alpha rgba5551_alpha;
	struct rga_gauss_config gauss_config;
	bool uses_rop;
	bool uses_color_key;
	bool uses_quantize;
	union {
		struct rk_rga3_bitblt_profile rga3_bitblt;
		struct rk_rga2_bitblt_profile rga2_bitblt;
		struct rk_rga2_fill_profile rga2_fill;
		struct rk_rga2_palette_profile rga2_palette;
	} profile;
};

/*
 * Report and re-poison any sink page the engine wrote through a guard entry.
 * Runs with the engine stopped; reads that strayed are harmless and unseen.
 */
static void rk_rga2_mmu_check_sinks(struct rk_rga_task_exec *exec, u32 channel,
				    const struct rk_rga2_mmu_table *table)
{
	static const char * const channel_names[] = {
		[RK_RGA2_MMU_SRC0] = "src0",
		[RK_RGA2_MMU_SRC1] = "src1",
		[RK_RGA2_MMU_DST] = "dst",
		[RK_RGA2_MMU_ELS] = "els",
	};
	struct rk_rga_hw *hw = exec->hw;
	const struct rk_rga_task_plan *task = exec->plan;

	if (!hw || !hw->rga2_mmu_sink || !table->guarded)
		return;

	for (u32 side = 0; side < RK_RGA2_MMU_SINK_SIDES; side++) {
		u8 *page = rk_rga2_mmu_sink_page(hw, channel, side);
		u8 *first = memchr_inv(page, RK_RGA2_MMU_SINK_POISON,
				       PAGE_SIZE);
		u32 dirty = 0;
		u32 last = 0;

		if (!first)
			continue;
		for (u32 i = first - page; i < PAGE_SIZE; i++) {
			if (page[i] != RK_RGA2_MMU_SINK_POISON) {
				dirty++;
				last = i;
			}
		}
		atomic_inc(&hw->rga->rga2_mmu_sink_hit_count);
		dev_err_ratelimited(hw->dev,
			"RGA2 MMU %s %s guard written: %u bytes at sink offset %#tx..%#x, table %u pages; mode %u src %ux%u+%u+%u vir %ux%u fmt %#x rot %#x dst %ux%u+%u+%u vir %ux%u fmt %#x rot %#x\n",
			channel_names[channel], side ? "tail" : "head", dirty,
			first - page, last, table->page_count,
			task ? task->render_mode : 0,
			task ? task->src.act_w : 0, task ? task->src.act_h : 0,
			task ? task->src.x_offset : 0,
			task ? task->src.y_offset : 0,
			task ? task->src.vir_w : 0, task ? task->src.vir_h : 0,
			task ? task->src.format : 0,
			task ? task->src.rotate_mode : 0,
			task ? task->dst.act_w : 0, task ? task->dst.act_h : 0,
			task ? task->dst.x_offset : 0,
			task ? task->dst.y_offset : 0,
			task ? task->dst.vir_w : 0, task ? task->dst.vir_h : 0,
			task ? task->dst.format : 0,
			task ? task->dst.rotate_mode : 0);
		memset(page, RK_RGA2_MMU_SINK_POISON, PAGE_SIZE);
	}
}

static const struct rga_pre_intr_info *
rk_rga_task_exec_pre_intr(const struct rk_rga_task_exec *exec)
{
	const struct rk_rga_task_plan *plan;

	/* Pair with task-plan release publication after validation completes. */
	plan = exec ? smp_load_acquire(&exec->plan) : NULL;

	return plan ? &plan->pre_intr_info : NULL;
}

static int rk_rga_task_exec_write_full_csc(struct rk_rga_hw *hw,
					   const struct rk_rga_task_exec *exec)
{
	const struct rk_rga_task_plan *plan;

	/* Pair with task-plan release publication after validation completes. */
	plan = exec ? smp_load_acquire(&exec->plan) : NULL;

	if (!plan)
		return -EUCLEAN;
	rk_rga2_write_full_csc(hw, &plan->full_csc,
			       plan->feature.full_csc_clip_en,
			       &plan->full_csc_clip);

	return 0;
}

static bool rk_rga_format_is_yuv(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCBCR_422_P:
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCBCR_420_P:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_P:
	case RK_RGA_FORMAT_YCRCB_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_P:
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
	case RK_RGA_FORMAT_YVYU_422:
	case RK_RGA_FORMAT_YVYU_420:
	case RK_RGA_FORMAT_VYUY_422:
	case RK_RGA_FORMAT_VYUY_420:
	case RK_RGA_FORMAT_YUYV_422:
	case RK_RGA_FORMAT_YUYV_420:
	case RK_RGA_FORMAT_UYVY_422:
	case RK_RGA_FORMAT_UYVY_420:
	case RK_RGA_FORMAT_YCBCR_444_SP:
	case RK_RGA_FORMAT_YCRCB_444_SP:
	case RK_RGA_FORMAT_YCBCR_400:
		return true;
	default:
		return false;
	}
}

static bool rk_rga_format_is_yuv10(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		return true;
	default:
		return false;
	}
}

static bool rk_rga_format_is_rga3_yuv422_rotate_blocked(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
	case RK_RGA_FORMAT_YVYU_422:
	case RK_RGA_FORMAT_VYUY_422:
	case RK_RGA_FORMAT_YUYV_422:
	case RK_RGA_FORMAT_UYVY_422:
		return true;
	default:
		return false;
	}
}

static bool rk_rga_format_is_alpha(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
		return true;
	default:
		return false;
	}
}

static bool rk_rga2_format_is_alpha(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_RGBA_5551:
	case RK_RGA_FORMAT_BGRA_5551:
	case RK_RGA_FORMAT_ARGB_5551:
	case RK_RGA_FORMAT_ABGR_5551:
	case RK_RGA_FORMAT_RGBA_4444:
	case RK_RGA_FORMAT_BGRA_4444:
	case RK_RGA_FORMAT_ARGB_4444:
	case RK_RGA_FORMAT_ABGR_4444:
		return true;
	default:
		return false;
	}
}

static int rk_rga3_format_info(u32 format, bool write,
			       struct rk_rga3_format_info *info)
{
	memset(info, 0, sizeof(*info));
	info->bus_format = 1;
	info->pixel_width = 1;
	info->yuv = rk_rga_format_is_yuv(format);
	info->rgb = !info->yuv;
	info->alpha = rk_rga_format_is_alpha(format);
	info->yuv10 = rk_rga_format_is_yuv10(format);

	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
		info->pic_format = write ? 0x6 : 0x8;
		info->pixel_width = 4;
		info->bus_format = 2;
		info->pix_swap = write ? 1 : 0;
		break;
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_BGRX_8888:
		info->pic_format = 0x6;
		info->pixel_width = 4;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_XRGB_8888:
		if (write)
			return -EOPNOTSUPP;
		info->pic_format = 0x9;
		info->pixel_width = 4;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XBGR_8888:
		if (write)
			return -EOPNOTSUPP;
		info->pic_format = 0x7;
		info->pixel_width = 4;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_RGB_888:
		info->pic_format = 0x5;
		info->pixel_width = 3;
		info->bus_format = 2;
		info->pix_swap = 1;
		break;
	case RK_RGA_FORMAT_BGR_888:
		info->pic_format = 0x5;
		info->pixel_width = 3;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_RGB_565:
		info->pic_format = 0x4;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->pix_swap = 1;
		break;
	case RK_RGA_FORMAT_BGR_565:
		info->pic_format = 0x4;
		info->pixel_width = 2;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_YVYU_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->pix_swap = 1;
		info->yc_swap = 1;
		break;
	case RK_RGA_FORMAT_VYUY_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->pix_swap = 1;
		break;
	case RK_RGA_FORMAT_YUYV_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->yc_swap = 1;
		break;
	case RK_RGA_FORMAT_UYVY_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_YCBCR_422_SP:
		info->pic_format = 0x1;
		info->yuv_sp = true;
		break;
	case RK_RGA_FORMAT_YCBCR_420_SP:
		info->pic_format = 0x0;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_422_SP:
		info->pic_format = 0x1;
		info->pix_swap = 1;
		info->yuv_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_420_SP:
		info->pic_format = 0x0;
		info->pix_swap = 1;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
		info->pic_format = 0x2;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		info->pic_format = 0x2;
		info->pix_swap = 1;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
		info->pic_format = 0x3;
		info->yuv_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		info->pic_format = 0x3;
		info->pix_swap = 1;
		info->yuv_sp = true;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static bool rk_rga_img_yuv10_compact(const struct rga_img_info_t *img)
{
	return img->compact_mode != RK_RGA_10BIT_INCOMPACT;
}

static bool rk_rga3_fbc_format_supported(u32 format, bool write)
{
	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_BGRX_8888:
	case RK_RGA_FORMAT_RGB_888:
	case RK_RGA_FORMAT_BGR_888:
	case RK_RGA_FORMAT_RGB_565:
	case RK_RGA_FORMAT_BGR_565:
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCRCB_420_SP:
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		return true;
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_XRGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XBGR_8888:
		return !write;
	default:
		return false;
	}
}

static bool rk_rga3_tile_format_supported(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_SP:
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		return true;
	default:
		return false;
	}
}

static int rk_rga2_format_info(u32 format, bool write,
			       struct rk_rga2_format_info *info)
{
	memset(info, 0, sizeof(*info));
	info->pixel_width = 1;
	info->x_div = 1;
	info->y_div = 1;
	info->yuv = rk_rga_format_is_yuv(format);
	info->alpha = rk_rga2_format_is_alpha(format);

	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		return 0;
	case RK_RGA_FORMAT_BGRA_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGBX_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		return 0;
	case RK_RGA_FORMAT_BGRX_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGB_888:
		info->hw_format = 0x2;
		info->pixel_width = 3;
		return 0;
	case RK_RGA_FORMAT_BGR_888:
		info->hw_format = 0x2;
		info->pixel_width = 3;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGB_565:
		info->hw_format = 0x4;
		info->pixel_width = 2;
		return 0;
	case RK_RGA_FORMAT_BGR_565:
		info->hw_format = 0x4;
		info->pixel_width = 2;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGBA_5551:
		/* The read side only has the alpha-first layouts. */
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x5;
		info->pixel_width = 2;
		return 0;
	case RK_RGA_FORMAT_BGRA_5551:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x5;
		info->pixel_width = 2;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGBA_4444:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x6;
		info->pixel_width = 2;
		return 0;
	case RK_RGA_FORMAT_BGRA_4444:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x6;
		info->pixel_width = 2;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_ARGB_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		info->alpha_swap = true;
		return 0;
	case RK_RGA_FORMAT_ABGR_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		info->alpha_swap = true;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_XRGB_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		info->alpha_swap = true;
		return 0;
	case RK_RGA_FORMAT_XBGR_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		info->alpha_swap = true;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_ARGB_5551:
		info->hw_format = 0x5;
		info->pixel_width = 2;
		info->alpha_swap = write;
		return 0;
	case RK_RGA_FORMAT_ABGR_5551:
		info->hw_format = 0x5;
		info->pixel_width = 2;
		info->alpha_swap = write;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_ARGB_4444:
		info->hw_format = 0x6;
		info->pixel_width = 2;
		info->alpha_swap = write;
		return 0;
	case RK_RGA_FORMAT_ABGR_4444:
		info->hw_format = 0x6;
		info->pixel_width = 2;
		info->alpha_swap = write;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_YVYU_422:
		info->hw_format = write ? 0xe : 0x7;
		info->pixel_width = 2;
		info->uv_swap = !write;
		info->rb_swap = !write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_VYUY_422:
		info->hw_format = write ? 0xc : 0x7;
		info->pixel_width = 2;
		info->uv_swap = !write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_YUYV_422:
		info->hw_format = write ? 0xe : 0x7;
		info->pixel_width = 2;
		info->uv_swap = write;
		info->rb_swap = !write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_UYVY_422:
		info->hw_format = write ? 0xc : 0x7;
		info->pixel_width = 2;
		info->uv_swap = write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_YVYU_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xf;
		info->pixel_width = 2;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_VYUY_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xd;
		info->pixel_width = 2;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_YUYV_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xf;
		info->pixel_width = 2;
		info->uv_swap = true;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_UYVY_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xd;
		info->pixel_width = 2;
		info->uv_swap = true;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_SP:
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_422_SP:
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_P:
		info->hw_format = 0x9;
		info->plane_width = 1;
		info->x_div = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_422_P:
		info->hw_format = 0x9;
		info->plane_width = 1;
		info->x_div = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_SP:
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_420_SP:
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = true;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		info->uv_swap = true;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_P:
		info->hw_format = 0xb;
		info->plane_width = 1;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = write;
		info->planar_420 = true;
		return 0;
	case RK_RGA_FORMAT_YCRCB_420_P:
		info->hw_format = 0xb;
		info->plane_width = 1;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = !write;
		info->planar_420 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_444_SP:
		info->hw_format = 0x3;
		info->plane_width = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_444_SP:
		info->hw_format = 0x3;
		info->plane_width = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_Y4:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->yuv400 = true;
		info->y4 = true;
		info->y4_lut = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_400:
		info->hw_format = 0x8;
		info->yuv400 = true;
		return 0;
	case RK_RGA_FORMAT_Y8:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->yuv400 = true;
		info->y4_lut = true;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * RGA2 cannot start a plane at an address that is not a multiple of the
 * plane's sample size. Measured on RK3588 RGA2 on 2026-12-18 with scattered
 * USERPTR copies: an RGBA 8888 source 1-3 bytes off a 4-byte boundary reads
 * wrong pixels and reports success; such a destination fails with an error
 * interrupt; with both misaligned the engine can write outside the
 * destination. An NV12 destination at an odd base writes one wrong byte
 * through its interleaved chroma plane. RGB 888 and 8-bit luma tolerate any
 * base. The 2-byte formats follow the same rule by inference; they were not
 * measured.
 */
static int rk_rga2_check_img_base_align(const struct rga_img_info_t *img,
					bool write)
{
	struct rk_rga2_format_info info;
	u32 align;

	/* Unknown or refused formats are rejected by the format gates. */
	if (rk_rga2_format_info(img->format, write, &info))
		return 0;

	align = is_power_of_2(info.pixel_width) ? info.pixel_width : 1;
	if (!IS_ALIGNED(img->yrgb_addr, align))
		return -EINVAL;
	if (info.plane_width && !IS_ALIGNED(img->uv_addr, info.plane_width))
		return -EINVAL;

	return 0;
}

static int rk_rga2_fill_format_info(u32 format,
				    struct rk_rga2_fill_profile *profile)
{
	memset(profile, 0, sizeof(*profile));

	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
	case RK_RGA_FORMAT_BGRX_8888:
	case RK_RGA_FORMAT_RGB_888:
	case RK_RGA_FORMAT_BGR_888:
	case RK_RGA_FORMAT_RGB_565:
	case RK_RGA_FORMAT_BGR_565:
	case RK_RGA_FORMAT_RGBA_5551:
	case RK_RGA_FORMAT_BGRA_5551:
	case RK_RGA_FORMAT_RGBA_4444:
	case RK_RGA_FORMAT_BGRA_4444:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XRGB_8888:
	case RK_RGA_FORMAT_XBGR_8888:
	case RK_RGA_FORMAT_ARGB_5551:
	case RK_RGA_FORMAT_ABGR_5551:
	case RK_RGA_FORMAT_ARGB_4444:
	case RK_RGA_FORMAT_ABGR_4444:
	case RK_RGA_FORMAT_YVYU_422:
	case RK_RGA_FORMAT_YVYU_420:
	case RK_RGA_FORMAT_VYUY_422:
	case RK_RGA_FORMAT_VYUY_420:
	case RK_RGA_FORMAT_YUYV_422:
	case RK_RGA_FORMAT_YUYV_420:
	case RK_RGA_FORMAT_UYVY_422:
	case RK_RGA_FORMAT_UYVY_420:
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCBCR_422_P:
	case RK_RGA_FORMAT_YCRCB_422_P:
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_SP:
	case RK_RGA_FORMAT_YCBCR_420_P:
	case RK_RGA_FORMAT_YCRCB_420_P:
	case RK_RGA_FORMAT_YCBCR_444_SP:
	case RK_RGA_FORMAT_YCRCB_444_SP:
	case RK_RGA_FORMAT_YCBCR_400:
		return rk_rga2_format_info(format, true, &profile->dst_fmt);
	default:
		return -EOPNOTSUPP;
	}
}

static int rk_rga3_hw_rd_mode(u32 user_mode, u32 *hw_mode)
{
	if (!user_mode || user_mode == RK_RGA_RASTER_MODE) {
		*hw_mode = 0;
		return 0;
	}
	if (user_mode == RK_RGA_FBC_MODE) {
		*hw_mode = 1;
		return 0;
	}
	if (user_mode == RK_RGA_TILE_MODE) {
		*hw_mode = 2;
		return 0;
	}

	return -EOPNOTSUPP;
}

static int rk_rga3_pack_pair(u32 low, u32 high, u32 *value)
{
	if (low > RK_RGA3_SIZE_MASK || high > RK_RGA3_SIZE_MASK)
		return -EINVAL;

	*value = low | (high << 16);

	return 0;
}

static int rk_rga3_stride(u32 width, u8 pixel_width, u32 *stride)
{
	u32 bytes;

	if (check_mul_overflow(width, (u32)pixel_width, &bytes))
		return -EOVERFLOW;

	*stride = ALIGN(bytes, 16) >> 2;

	return 0;
}

static int rk_rga3_tile_stride(u32 width, u8 pixel_width, u32 *stride)
{
	u32 bytes;

	if (check_mul_overflow(width, (u32)pixel_width * 8, &bytes))
		return -EOVERFLOW;

	*stride = ALIGN(bytes, 16) >> 2;

	return 0;
}

static int rk_rga3_read_strides(const struct rga_img_info_t *img,
				const struct rk_rga3_format_info *fmt,
				u32 rd_mode, u32 *stride, u32 *uv_stride)
{
	int ret;

	if (rd_mode == 1) {
		*stride = ALIGN((u32)img->vir_w, 16) >> 2;
		*uv_stride = *stride;
		return 0;
	}
	if (rd_mode == 2) {
		ret = rk_rga3_tile_stride(img->vir_w, fmt->pixel_width,
					  stride);
		if (ret)
			return ret;
		if (fmt->yuv420_sp)
			*uv_stride = ALIGN((u32)img->vir_w * 8, 16) >> 3;
		else
			*uv_stride = *stride;
		return 0;
	}

	if (rd_mode)
		return -EOPNOTSUPP;

	ret = rk_rga3_stride(img->vir_w, fmt->pixel_width, stride);
	if (ret)
		return ret;

	*uv_stride = fmt->yuv420_sp ? ALIGN((u32)img->vir_w, 16) >> 2 :
		     *stride;

	return 0;
}

static int rk_rga3_scale_axis(u32 src, u32 dst, u32 *factor, bool *up,
			      bool *bypass)
{
	u64 scaled;

	if (!src || !dst)
		return -EINVAL;

	if (src == dst) {
		*factor = 0;
		*up = false;
		*bypass = true;
		return 0;
	}

	if (src == 1 || dst == 1)
		return -EOPNOTSUPP;

	*bypass = false;
	if (src < dst) {
		u64 rem;

		scaled = (u64)RK_RGA3_FACTOR_MAX * (src - 1);
		*factor = div64_u64_rem(scaled, dst - 1, &rem);
		if (!rem)
			(*factor)--;
		*up = true;
	} else {
		scaled = (u64)RK_RGA3_FACTOR_MAX * (dst - 1);
		*factor = div_u64(scaled, src - 1) + 1;
		*up = false;
	}

	return 0;
}

/*
 * RGA3's scaler covers 1/8x..8x per axis (BSP rga_hw_config.c rga3_data
 * max_upscale_factor / max_downscale_factor = 3); RGA2E covers 1/16x..16x.
 * Mirror the BSP rga_check_scale() policy gate so out-of-range requests drop
 * the RGA3 bit from the eligible type mask and fall back to an RGA2 core
 * instead of being programmed into WIN0/WIN1 SCL_FAC.  The comparisons are
 * strict so an exact 8x ratio stays on RGA3, matching the BSP.
 */
static int rk_rga3_check_scale_axis(u32 src, u32 dst)
{
	if (src > dst && (src >> 3) > dst)
		return -EOPNOTSUPP;
	if (dst > src && (src << 3) < dst)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga3_check_scale(const struct rga_req *task,
			       const struct rk_rga3_bitblt_profile *profile)
{
	u32 src_w = task->src.act_w;
	u32 src_h = task->src.act_h;
	u32 dst_w = task->dst.act_w;
	u32 dst_h = task->dst.act_h;
	int ret;

	/*
	 * Match the pairing rk_rga3_emit_read_window() uses: ROT_90 swaps the
	 * source window, and swaps the destination too except for the
	 * pattern-blend source window (rotate_dst_size == false).  The WIN0
	 * background/pattern window is always 1:1 because validation already
	 * pins pat.act_* to dst.act_*, so only the source needs checking.
	 */
	if (profile->rotate_flags & RK_RGA3_ROT_BIT_ROT_90) {
		u32 tmp = src_w;

		src_w = src_h;
		src_h = tmp;

		if (!profile->pattern_blend) {
			tmp = dst_w;
			dst_w = dst_h;
			dst_h = tmp;
		}
	}

	ret = rk_rga3_check_scale_axis(src_w, dst_w);
	if (ret)
		return ret;

	return rk_rga3_check_scale_axis(src_h, dst_h);
}

static u32 rk_rga3_y2r_mode(u8 yuv2rgb_mode)
{
	switch (yuv2rgb_mode) {
	case 1:
		return 0;
	case 2:
		return 2;
	case 3:
		return 1;
	default:
		return 0;
	}
}

static u32 rk_rga3_r2y_mode(u8 yuv2rgb_mode)
{
	switch (yuv2rgb_mode >> 2) {
	case 2:
		return 0;
	case 1:
		return 2;
	case 3:
		return 1;
	default:
		return 0;
	}
}

static int rk_rga3_rotate_flags(const struct rga_req *task, u32 *rotate_flags)
{
	u32 flags = 0;

	if (task->src.rotate_mode || task->dst.rotate_mode)
		return -EOPNOTSUPP;

	switch (task->rotate_mode & 0x0f) {
	case 0:
		break;
	case 1:
		if (task->sina == 65536 && task->cosa == 0) {
			flags = RK_RGA3_ROT_BIT_ROT_90;
		} else if (task->sina == 0 && task->cosa == -65536) {
			flags = RK_RGA3_ROT_BIT_X_MIRROR |
				RK_RGA3_ROT_BIT_Y_MIRROR;
		} else if (task->sina == -65536 && task->cosa == 0) {
			flags = RK_RGA3_ROT_BIT_ROT_90 |
				RK_RGA3_ROT_BIT_X_MIRROR |
				RK_RGA3_ROT_BIT_Y_MIRROR;
		} else if (task->sina == 0 && task->cosa == 65536) {
			flags = 0;
		} else {
			flags = 0;
		}
		break;
	case 2:
		flags = RK_RGA3_ROT_BIT_X_MIRROR;
		break;
	case 3:
		flags = RK_RGA3_ROT_BIT_Y_MIRROR;
		break;
	case 4:
		flags = RK_RGA3_ROT_BIT_X_MIRROR |
			RK_RGA3_ROT_BIT_Y_MIRROR;
		break;
	default:
		flags = 0;
		break;
	}

	switch ((task->rotate_mode & 0xf0) >> 4) {
	case 0:
		break;
	case 2:
		flags ^= RK_RGA3_ROT_BIT_X_MIRROR;
		break;
	case 3:
		flags ^= RK_RGA3_ROT_BIT_Y_MIRROR;
		break;
	case 4:
		flags ^= RK_RGA3_ROT_BIT_X_MIRROR |
			 RK_RGA3_ROT_BIT_Y_MIRROR;
		break;
	default:
		break;
	}

	*rotate_flags = flags;
	return 0;
}

static void rk_rga_cmd_write(struct rk_rga_job *job, u32 offset, u32 value)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	u32 *cmd = exec->cmd_vaddr;

	cmd[offset / sizeof(*cmd)] = value;
}

static int rk_rga3_validate_raster_strides(const struct rga_img_info_t *img)
{
	struct rk_rga_img_layout layout;
	size_t y_stride;
	size_t uv_stride = 0;
	u32 aligned_w;
	int ret;

	if (img->rd_mode && img->rd_mode != RK_RGA_RASTER_MODE)
		return 0;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	aligned_w = ALIGN((u32)img->vir_w, 16);
	if (rk_rga_format_is_yuv10(img->format)) {
		/*
		 * RASTER 10-bit vir_w is the BYTE stride (legacy BSP ABI),
		 * and the register writer programs it literally with a
		 * 16-byte hardware row alignment.
		 */
		y_stride = aligned_w;
		uv_stride = y_stride;
	} else {
		y_stride = ALIGN(layout.yrgb_stride, 16);
		if (layout.uv_stride)
			uv_stride = aligned_w;
	}

	/*
	 * For 8-bit formats the ABI carries a virtual width, not a byte
	 * stride; for 10-bit rasters it carries the byte stride itself.
	 * Either way, accept raster images only when their tightly packed
	 * rows already satisfy RGA3's physical row alignment; otherwise its
	 * implicit padding would cross the next row or plane in a tightly
	 * sized import.
	 */
	if (layout.yrgb_stride != y_stride)
		return -EINVAL;
	if (layout.uv_stride && layout.uv_stride != uv_stride)
		return -EINVAL;
	if (layout.v_stride && layout.v_stride != uv_stride)
		return -EINVAL;

	return 0;
}

static int rk_rga3_validate_image(const struct rga_img_info_t *img, bool write)
{
	u32 max_size = write ? RK_RGA3_OUTPUT_MAX_SIZE :
			      RK_RGA3_INPUT_MAX_SIZE;
	u32 width;
	u32 height;
	int ret;

	if (!img->act_w || !img->act_h || !img->vir_w || !img->vir_h)
		return -EINVAL;

	/*
	 * RGA3 declares a 68x2 minimum active window (BSP rga_hw_config.c
	 * rga3_data input_range/output_range).  Report it as unsupported
	 * rather than invalid so small windows fall back to RGA2 (min 2x2)
	 * instead of failing the ioctl.  Only the active size needs the test:
	 * the offsets are unsigned and only add, so the post-offset extent
	 * cannot drop below a minimum the active size already cleared.
	 */
	if (img->act_w < RK_RGA3_MIN_WIDTH || img->act_h < RK_RGA3_MIN_HEIGHT)
		return -EOPNOTSUPP;

	if (check_add_overflow((u32)img->x_offset, (u32)img->act_w, &width) ||
	    check_add_overflow((u32)img->y_offset, (u32)img->act_h, &height))
		return -EOVERFLOW;

	if (width > img->vir_w || height > img->vir_h)
		return -EINVAL;
	if (width > max_size || height > max_size)
		return -EINVAL;
	if (width > RK_RGA3_SIZE_MASK || height > RK_RGA3_SIZE_MASK)
		return -EINVAL;
	if (ALIGN(width, 16) > RK_RGA3_SIZE_MASK ||
	    ALIGN(height, 16) > RK_RGA3_SIZE_MASK)
		return -EINVAL;

	ret = rk_rga_validate_virtual_row_strides(img);
	if (ret)
		return ret;

	ret = rk_rga3_validate_raster_strides(img);
	if (ret)
		return ret;

	return 0;
}

static int rk_rga3_validate_tile_image(const struct rga_img_info_t *img,
				       bool input)
{
	if (img->rd_mode != RK_RGA_TILE_MODE)
		return 0;

	/*
	 * TILE8x8 stores complete 8-line blocks. The librga contract requires
	 * active width/height and both virtual strides to be 8-aligned.
	 */
	if ((img->act_w | img->act_h | img->vir_w | img->vir_h) & 0x7)
		return -EINVAL;

	/*
	 * The librga TILE8x8 contract additionally requires input-channel
	 * width/height strides to be 16-aligned. This also contains RGA3's
	 * 16-aligned SRC_SIZE within the tightly sized import.
	 */
	if (input && ((img->vir_w | img->vir_h) & 0xf))
		return -EINVAL;

	/* RGA3's non-raster encoding has no incompact TILE representation. */
	if (rk_rga_format_is_yuv10(img->format) &&
	    !rk_rga_img_yuv10_compact(img))
		return -EOPNOTSUPP;

	/*
	 * The semiplanar tile contract requires a 16-byte width stride,
	 * matching RGA3's byte_stride_align. 10-bit vir_w is already a byte
	 * stride (see rk_rga_yuv10_plane_layout()), so one rule covers both
	 * depths. librga's own rga_check_align() only ever emits 10-bit
	 * strides whose byte form is a multiple of 80, so this accepts
	 * everything current userspace can produce.
	 */
	if (img->vir_w & 0xf)
		return -EINVAL;

	return 0;
}

static int
rk_rga3_validate_yuv_geometry(const struct rga_img_info_t *img,
				     const struct rk_rga3_format_info *fmt)
{
	u32 height_alignment;
	u32 width_alignment;

	if (!fmt->yuv)
		return 0;

	/*
	 * Horizontal crop and width alignment follows the packed pixel depth.
	 * Vertical alignment follows chroma subsampling: 4:2:0 keeps the
	 * librga crop rule and even heights, while 4:2:2 permits any scanline.
	 * This matters for P210 fields and slices whose y offset is odd.
	 */
	width_alignment = fmt->yuv10 ? 4 : 2;
	height_alignment = fmt->yuv420_sp ? width_alignment : 1;
	if ((img->x_offset % width_alignment) ||
	    (img->y_offset % height_alignment) ||
	    (img->act_w % width_alignment) ||
	    (img->vir_w % width_alignment) ||
	    (fmt->yuv420_sp && ((img->act_h & 1) || (img->vir_h & 1))))
		return -EINVAL;

	return 0;
}

static bool rk_rga_img_has_addr(const struct rga_img_info_t *img)
{
	return img->yrgb_addr || img->uv_addr || img->v_addr;
}

static bool rk_rga_format_is_565(u32 format)
{
	return format == RK_RGA_FORMAT_RGB_565 ||
	       format == RK_RGA_FORMAT_BGR_565;
}

/*
 * librga sets the dither-down bit on every RGB565/BGR565 destination,
 * whatever else the request asks for.  RGA2 programs it for any 565 output and
 * RGA3 has no such control, so it is never a feature request by itself: take
 * it out before a feature check looks at the flag word.
 */
static u16 rk_rga_feature_flags(const struct rga_req *task)
{
	u16 flags = task->alpha_rop_flag;

	if (rk_rga_format_is_565(task->dst.format))
		flags &= ~RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;

	return flags;
}

static bool rk_rga3_task_uses_alpha_blend(const struct rga_req *task)
{
	return task->alpha_rop_flag & BIT(0);
}

static bool rk_rga3_task_uses_color_key(const struct rga_req *task)
{
	return task->color_key_min || task->color_key_max;
}

static int rk_rga3_validate_alpha_blend(const struct rga_req *task)
{
	if (!rk_rga3_task_uses_alpha_blend(task))
		return 0;
	if (!(task->alpha_rop_flag & BIT(3)))
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(task) & ~RK_RGA3_ALPHA_SUPPORTED_FLAGS)
		return -EOPNOTSUPP;

	switch (task->PD_mode) {
	case RK_RGA_ALPHA_BLEND_SRC:
	case RK_RGA_ALPHA_BLEND_DST:
	case RK_RGA_ALPHA_BLEND_SRC_OVER:
	case RK_RGA_ALPHA_BLEND_DST_OVER:
	case RK_RGA_ALPHA_BLEND_SRC_IN:
	case RK_RGA_ALPHA_BLEND_DST_IN:
	case RK_RGA_ALPHA_BLEND_SRC_OUT:
	case RK_RGA_ALPHA_BLEND_DST_OUT:
	case RK_RGA_ALPHA_BLEND_SRC_ATOP:
	case RK_RGA_ALPHA_BLEND_DST_ATOP:
	case RK_RGA_ALPHA_BLEND_XOR:
	case RK_RGA_ALPHA_BLEND_CLEAR:
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int rk_rga3_validate_color_key(const struct rga_req *task, bool has_pat)
{
	if (!rk_rga3_task_uses_color_key(task))
		return 0;
	if (has_pat)
		return -EOPNOTSUPP;
	if (!rk_rga3_task_uses_alpha_blend(task))
		return -EOPNOTSUPP;
	if (task->src_trans_mode != 0x1e && task->src_trans_mode != 0x1f)
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x11)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_SRC)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_validate_full_csc(const struct rga_req *task)
{
	if (!task->full_csc.flag)
		return 0;
	if (task->full_csc.flag & ~RK_RGA_FULL_CSC_ENABLE)
		return -EOPNOTSUPP;
	if (!task->feature.full_csc_clip_en)
		return 0;
	if (task->full_csc_clip.y.max > 0xff ||
	    task->full_csc_clip.y.min > 0xff ||
	    task->full_csc_clip.uv.max > 0xff ||
	    task->full_csc_clip.uv.min > 0xff)
		return -EINVAL;

	return 0;
}

static int rk_rga2_decode_transform(const struct rga_req *task,
				    struct rk_rga2_transform *transform)
{
	u8 rot = 0;
	u8 mir = 0;
	bool base_mirror;

	memset(transform, 0, sizeof(*transform));

	if (task->src.rotate_mode || task->dst.rotate_mode)
		return -EOPNOTSUPP;

	switch (task->rotate_mode & 0x0f) {
	case 0:
		break;
	case 1:
		if (task->sina == 0 && task->cosa == 65536) {
			rot = 0;
		} else if (task->sina == 65536 && task->cosa == 0) {
			rot = 1;
		} else if (task->sina == 0 && task->cosa == -65536) {
			rot = 2;
		} else if (task->sina == -65536 && task->cosa == 0) {
			rot = 3;
		} else {
			rot = 0;
		}
		break;
	case 2:
		mir |= 1;
		break;
	case 3:
		mir |= 2;
		break;
	case 4:
		mir |= 3;
		break;
	default:
		break;
	}

	switch ((task->rotate_mode & 0xf0) >> 4) {
	case 0:
		break;
	case 2:
		mir |= 1;
		break;
	case 3:
		mir |= 2;
		break;
	case 4:
		mir |= 3;
		break;
	default:
		break;
	}

	transform->src_rot_mode = rot;
	transform->src_mir_mode = mir;
	transform->rot_90 = rot & 1;
	transform->dst_act_w = transform->rot_90 ? task->dst.act_h :
			       task->dst.act_w;
	transform->dst_act_h = transform->rot_90 ? task->dst.act_w :
			       task->dst.act_h;
	if (!transform->dst_act_w || !transform->dst_act_h)
		return -EINVAL;

	base_mirror = rot > 1;
	transform->x_mirror = (base_mirror + (mir & 1)) & 1;
	transform->y_mirror = (base_mirror + ((mir >> 1) & 1)) & 1;

	return 0;
}

static void rk_rga2_normalized_dst(const struct rga_req *task,
				   const struct rk_rga2_transform *transform,
				   struct rga_img_info_t *dst)
{
	*dst = task->dst;
	dst->act_w = transform->dst_act_w;
	dst->act_h = transform->dst_act_h;
}

static bool rk_rga_img_rects_disjoint(const struct rga_img_info_t *a,
				      const struct rga_img_info_t *b)
{
	u32 a_right;
	u32 a_bottom;
	u32 b_right;
	u32 b_bottom;

	if (check_add_overflow((u32)a->x_offset, (u32)a->act_w, &a_right) ||
	    check_add_overflow((u32)a->y_offset, (u32)a->act_h, &a_bottom) ||
	    check_add_overflow((u32)b->x_offset, (u32)b->act_w, &b_right) ||
	    check_add_overflow((u32)b->y_offset, (u32)b->act_h, &b_bottom))
		return false;

	return a_right <= b->x_offset || b_right <= a->x_offset ||
	       a_bottom <= b->y_offset || b_bottom <= a->y_offset;
}

static bool rk_rga_mirror_only_rotate_mode(u16 rotate_mode)
{
	u16 low = rotate_mode & 0x0f;
	u16 high = (rotate_mode >> 4) & 0x0f;

	if (rotate_mode & ~0xff)
		return false;

	switch (low) {
	case 0:
	case 2:
	case 3:
	case 4:
		break;
	default:
		return false;
	}

	switch (high) {
	case 0:
	case 2:
	case 3:
	case 4:
		return true;
	default:
		return false;
	}
}

/*
 * Raw rotation fields cannot answer this: librga leaves cosa at 1.0 (65536) in
 * a request that does not rotate.
 */
static bool rk_rga2_transform_is_identity(const struct rga_req *task)
{
	struct rk_rga2_transform transform;

	return !rk_rga2_decode_transform(task, &transform) &&
	       !transform.src_rot_mode && !transform.src_mir_mode;
}

/*
 * Source and destination windows of equal size on one raster surface: the
 * precondition every in-place operation shares.  Each caller adds only what
 * its own operation needs on top.
 */
static bool rk_rga_same_surface_and_size(const struct rga_img_info_t *src,
					 const struct rga_img_info_t *dst)
{
	return src->yrgb_addr && src->yrgb_addr == dst->yrgb_addr &&
	       src->uv_addr == dst->uv_addr && src->v_addr == dst->v_addr &&
	       src->format == dst->format && src->rd_mode == dst->rd_mode &&
	       (!src->rd_mode || src->rd_mode == RK_RGA_RASTER_MODE) &&
	       src->vir_w == dst->vir_w && src->vir_h == dst->vir_h &&
	       src->act_w == dst->act_w && src->act_h == dst->act_h;
}

static bool rk_rga_same_window(const struct rga_img_info_t *src,
			       const struct rga_img_info_t *dst)
{
	return rk_rga_same_surface_and_size(src, dst) &&
	       src->x_offset == dst->x_offset && src->y_offset == dst->y_offset;
}

static bool rk_rga_in_place_bitblt_allowed(const struct rga_req *task)
{
	if (!task->src.yrgb_addr)
		return false;
	if (task->src.yrgb_addr != task->dst.yrgb_addr)
		return true;
	if (!rk_rga_same_surface_and_size(&task->src, &task->dst))
		return false;
	if (task->src.rotate_mode || task->dst.rotate_mode)
		return false;
	if (!rk_rga_mirror_only_rotate_mode(task->rotate_mode))
		return false;
	if (rk_rga_feature_flags(task) || task->PD_mode ||
	    task->feature.global_alpha_en)
		return false;
	if (task->bsfilter_flag || rk_rga_img_has_addr(&task->pat))
		return false;
	if (task->full_csc.flag || task->yuv2rgb_mode)
		return false;

	return rk_rga_img_rects_disjoint(&task->src, &task->dst);
}

static bool rk_rga2_in_place_mosaic_allowed(const struct rga_req *task)
{
	if (!task->mosaic_info.enable)
		return false;
	if (task->mosaic_info.mode > 4)
		return false;
	if (!rk_rga_same_window(&task->src, &task->dst))
		return false;
	if (!rk_rga2_transform_is_identity(task))
		return false;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return false;

	return true;
}

static bool rk_rga2_task_uses_y4_lut_dst(const struct rga_req *task)
{
	return task->dst.format == RK_RGA_FORMAT_Y4 ||
	       task->dst.format == RK_RGA_FORMAT_Y8;
}

static bool rk_rga2_dither_flags_allowed(const struct rga_req *task)
{
	u16 flags = task->alpha_rop_flag;

	if (rk_rga_format_is_565(task->dst.format))
		return !(flags & ~RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN);
	if (!rk_rga2_task_uses_y4_lut_dst(task))
		return !flags;
	if (flags & ~(RK_RGA2_ALPHA_FLAG_ENABLE |
		      RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN))
		return false;

	return !(flags & RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN) ||
	       (flags & RK_RGA2_ALPHA_FLAG_ENABLE);
}

static bool rk_rga2_task_uses_rop(const struct rga_req *task)
{
	return task->rop_code ||
	       (!rk_rga2_dither_flags_allowed(task) &&
		(rk_rga_feature_flags(task) & ~BIT(8))) ||
	       task->alpha_rop_mode;
}

static bool rk_rga2_task_uses_color_key(const struct rga_req *task)
{
	return task->color_key_min || task->color_key_max;
}

static bool rk_rga2_task_uses_quantize(const struct rga_req *task)
{
	return task->alpha_rop_flag & BIT(8);
}

static bool rk_rga2_task_uses_alpha_bitmap(const struct rga_req *task)
{
	return task->rgba5551_alpha.flags & BIT(0);
}

static bool rk_rga2_alpha_bitmap_format(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_RGBA_5551:
	case RK_RGA_FORMAT_BGRA_5551:
	case RK_RGA_FORMAT_ARGB_5551:
	case RK_RGA_FORMAT_ABGR_5551:
		return true;
	default:
		return false;
	}
}

static bool rk_rga2_rop_bitblt_allowed(const struct rga_req *task)
{
	struct rk_rga2_transform transform;
	struct rga_img_info_t dst;

	if (!task->src.yrgb_addr)
		return false;
	if (task->src.yrgb_addr != task->dst.yrgb_addr)
		return true;
	if (!rk_rga_same_surface_and_size(&task->src, &task->dst))
		return false;

	/* The request carries a 90/270 window pre-swapped; test what is written. */
	if (rk_rga2_decode_transform(task, &transform))
		return false;
	rk_rga2_normalized_dst(task, &transform, &dst);

	return rk_rga_img_rects_disjoint(&task->src, &dst);
}

static int rk_rga2_rop_ctrl(u16 rop_code, u32 *rop_ctrl)
{
	switch (rop_code) {
	case RK_RGA_ROP_AND:
		*rop_ctrl = 0x00000070;
		return 0;
	case RK_RGA_ROP_OR:
		*rop_ctrl = 0x00000050;
		return 0;
	case RK_RGA_ROP_NOT_DST:
		*rop_ctrl = 0x00800004;
		return 0;
	case RK_RGA_ROP_NOT_SRC:
		*rop_ctrl = 0x00800006;
		return 0;
	case RK_RGA_ROP_XOR:
		*rop_ctrl = 0x008004b0;
		return 0;
	case RK_RGA_ROP_NOT_XOR:
		*rop_ctrl = 0x00004830;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int rk_rga2_validate_rop(const struct rga_req *task)
{
	u32 rop_ctrl;

	if (!rk_rga2_task_uses_rop(task))
		return 0;
	if (rk_rga_feature_flags(task) != (BIT(0) | BIT(1)))
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x1)
		return -EOPNOTSUPP;
	if (task->PD_mode || task->feature.global_alpha_en)
		return -EOPNOTSUPP;
	if (task->src.format != task->dst.format)
		return -EOPNOTSUPP;
	if ((task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE) ||
	    (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE))
		return -EOPNOTSUPP;
	if (task->src.act_w != task->dst.act_w ||
	    task->src.act_h != task->dst.act_h)
		return -EOPNOTSUPP;
	/*
	 * The common bitblt path decodes the global rotate_mode/sina/cosa
	 * transform and emits it independently of the ROP controls.  In
	 * particular, librga leaves cosa at 1.0 (65536) for an identity imrop,
	 * so the raw trigonometric fields cannot be used as a transform gate.
	 */
	if (task->src.rotate_mode || task->dst.rotate_mode)
		return -EOPNOTSUPP;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;

	return rk_rga2_rop_ctrl(task->rop_code, &rop_ctrl);
}

static int rk_rga2_validate_color_key(const struct rga_req *task)
{
	u16 supported_flags = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;

	if (!rk_rga2_task_uses_color_key(task))
		return 0;
	if (task->alpha_rop_flag != supported_flags)
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x11)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_SRC)
		return -EOPNOTSUPP;
	if (task->src_trans_mode != 0x1e && task->src_trans_mode != 0x1f)
		return -EOPNOTSUPP;
	if (task->feature.global_alpha_en &&
	    (task->fg_global_alpha != 0xff || task->bg_global_alpha != 0xff))
		return -EOPNOTSUPP;
	if (task->rop_code || task->rgba5551_alpha.flags ||
	    task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	if ((task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE) ||
	    (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE))
		return -EOPNOTSUPP;

	return 0;
}

static bool rk_rga2_task_uses_gauss(const struct rga_req *task)
{
	return task->gauss_config.size;
}

static int rk_rga2_validate_quantize_value(__s16 value, bool scale)
{
	if (scale && value < 0)
		return -EINVAL;
	if (value < -255 || value > 0x3ff)
		return -EINVAL;

	return 0;
}

static int rk_rga2_validate_quantize(const struct rga_req *task)
{
	if (!rk_rga2_task_uses_quantize(task))
		return 0;
	if (rk_rga_feature_flags(task) != BIT(8))
		return -EOPNOTSUPP;
	if (task->PD_mode || task->feature.global_alpha_en ||
	    task->rop_code || task->alpha_rop_mode)
		return -EOPNOTSUPP;
	/*
	 * Quantize precedes color-key in rk_rga2_validate_bitblt()'s validator
	 * chain, so without this the color-key registers would be emitted from
	 * a src_trans_mode no validator ever looked at. The sibling validators
	 * carry the same exclusion.
	 */
	if (task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	if (task->src.format != task->dst.format)
		return -EOPNOTSUPP;
	if ((task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE) ||
	    (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE))
		return -EOPNOTSUPP;
	if (task->src.act_w != task->dst.act_w ||
	    task->src.act_h != task->dst.act_h)
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->interp.horiz || task->interp.verti)
		return -EOPNOTSUPP;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	if (rk_rga2_validate_quantize_value(task->gr_color.gr_x_r, true) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_x_g, true) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_x_b, true) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_y_r, false) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_y_g, false) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_y_b, false))
		return -EINVAL;

	return 0;
}

static int rk_rga2_validate_alpha_bitmap(const struct rga_req *task)
{
	u16 supported_flags = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;

	if (!rk_rga2_task_uses_alpha_bitmap(task))
		return 0;
	if (task->rgba5551_alpha.flags != 1)
		return -EOPNOTSUPP;
	if (!rk_rga_img_has_addr(&task->pat))
		return -EINVAL;
	if (task->bsfilter_flag != 1)
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(task) != supported_flags)
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x1)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_DST_OVER)
		return -EOPNOTSUPP;
	if (task->feature.global_alpha_en &&
	    (task->fg_global_alpha != 0xff || task->bg_global_alpha != 0xff))
		return -EOPNOTSUPP;
	if (task->rop_code || task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	/*
	 * Alpha-bitmap precedes OSD in the validator chain and both consume
	 * task->pat, so accepting the pair would emit the OSD registers with
	 * rk_rga2_validate_osd() skipped. Reject it the way the gauss and
	 * color-key validators already reject OSD.
	 */
	if (task->osd_info.enable)
		return -EOPNOTSUPP;
	if (task->src.yrgb_addr == task->dst.yrgb_addr)
		return -EOPNOTSUPP;
	if (task->src.format != task->dst.format)
		return -EOPNOTSUPP;
	if ((task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE) ||
	    (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE) ||
	    (task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE))
		return -EOPNOTSUPP;
	if (task->src.act_w != task->dst.act_w ||
	    task->src.act_h != task->dst.act_h ||
	    task->pat.act_w != task->dst.act_w ||
	    task->pat.act_h != task->dst.act_h)
		return -EOPNOTSUPP;
	if (task->pat.rotate_mode || !rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->interp.horiz || task->interp.verti)
		return -EOPNOTSUPP;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	if (!rk_rga2_alpha_bitmap_format(task->pat.format))
		return -EOPNOTSUPP;

	return 0;
}

static bool rk_rga2_task_uses_osd(const struct rga_req *task)
{
	return task->osd_info.enable;
}

static bool rk_rga2_osd_format(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
		return true;
	default:
		return false;
	}
}

static bool rk_rga2_osd_in_place_allowed(const struct rga_req *task)
{
	return rk_rga_same_window(&task->src, &task->dst);
}

static int rk_rga2_validate_osd_info(const struct rga_osd_info *osd)
{
	const struct rga_osd_mode_ctrl *mode = &osd->mode_ctrl;
	u16 fix_width;

	if (!osd->enable)
		return -EOPNOTSUPP;
	if (mode->mode > 3 || mode->direction_mode > 1 ||
	    mode->width_mode != 0 || mode->color_mode > 1 ||
	    mode->invert_flags_mode > 1 || mode->default_color_sel > 1 ||
	    mode->invert_enable > 7 || mode->invert_mode > 1)
		return -EOPNOTSUPP;
	if (!mode->block_num || mode->block_num > 32)
		return -EINVAL;
	if (mode->block_fix_width < 2 || mode->block_fix_width % 2)
		return -EINVAL;

	fix_width = mode->block_fix_width / 2 - 1;
	if (fix_width > 0x3ff || mode->flags_index > 0x3ff ||
	    mode->unfix_index > 0xf)
		return -EINVAL;

	return 0;
}

static int rk_rga2_validate_osd(const struct rga_req *task)
{
	if (!rk_rga2_task_uses_osd(task))
		return 0;
	if (!rk_rga_img_has_addr(&task->pat))
		return -EINVAL;
	if (task->bsfilter_flag != 1)
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(task) != (RK_RGA2_ALPHA_FLAG_ENABLE |
					    RK_RGA2_ALPHA_FLAG_PD_ENABLE |
					    RK_RGA2_ALPHA_FLAG_CAL_MODE))
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x1)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_DST_OVER)
		return -EOPNOTSUPP;
	if (!task->feature.global_alpha_en ||
	    task->fg_global_alpha != 0xff || task->bg_global_alpha != 0xff)
		return -EOPNOTSUPP;
	if (task->rop_code || task->color_key_min || task->color_key_max ||
	    task->rgba5551_alpha.flags)
		return -EOPNOTSUPP;
	if (task->pat.rotate_mode || !rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->interp.horiz || task->interp.verti)
		return -EOPNOTSUPP;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->gauss_config.size)
		return -EOPNOTSUPP;
	if (!rk_rga2_osd_in_place_allowed(task))
		return -EOPNOTSUPP;
	if ((task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE) ||
	    task->pat.x_offset || task->pat.y_offset)
		return -EOPNOTSUPP;
	if (task->pat.act_w != task->src.act_w ||
	    task->pat.act_h != task->src.act_h)
		return -EOPNOTSUPP;
	if (!rk_rga2_osd_format(task->src.format) ||
	    !rk_rga2_osd_format(task->pat.format))
		return -EOPNOTSUPP;

	return rk_rga2_validate_osd_info(&task->osd_info);
}

static int rk_rga2_validate_gauss(const struct rga_req *task)
{
	if (!rk_rga2_task_uses_gauss(task))
		return 0;
	if (task->gauss_config.size != 3 || !task->gauss_config.coe_ptr)
		return -EINVAL;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->rop_code || task->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (task->src.format != task->dst.format)
		return -EOPNOTSUPP;
	if ((task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE) ||
	    (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE))
		return -EOPNOTSUPP;
	if (task->src.act_w != task->dst.act_w ||
	    task->src.act_h != task->dst.act_h)
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->interp.horiz || task->interp.verti)
		return -EOPNOTSUPP;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable)
		return -EOPNOTSUPP;

	return 0;
}

#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
static irqreturn_t rk_rga_irq_thread(int irq, void *data);
static void rk_rga_task_plan_free(struct rk_rga_task_plan *plan);

static int rk_rga_kunit_advance_task(struct rk_rga_job *job, int result)
{
	struct rk_rga_task_exec *exec;
	void *cmd_vaddr;
	size_t cmd_size;
	int ret;

	if (!job->current_exec)
		rk_rga_job_init_first_exec(job);
	exec = job->current_exec;
	cmd_vaddr = exec->cmd_vaddr;
	cmd_size = exec->cmd_size;
	if (exec->state == RK_RGA_TASK_EXEC_UNINSTALLED)
		exec->state = RK_RGA_TASK_EXEC_RETIRED;
	ret = rk_rga_job_advance_task(job, result);
	if (ret > 0) {
		job->current_exec->cmd_vaddr = cmd_vaddr;
		job->current_exec->cmd_size = cmd_size;
	}

	return ret;
}

/*
 * A multi-task emitter fixture advances a stack job and never tears it down.
 * Free the successor executions rk_rga_job_advance_task() allocated for it.
 */
static void rk_rga_kunit_free_execs(struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec, *tmp;

	if (!job->current_exec)
		return;
	WRITE_ONCE(job->current_exec, NULL);
	list_for_each_entry_safe(exec, tmp, &job->executions, job_link) {
		list_del_init(&exec->job_link);
		rk_rga_task_plan_free(exec->plan);
		exec->plan = NULL;
		if (exec != &job->exec_storage)
			kfree(exec);
	}
}

static int rk_rga2_select_dst_addresses(const struct rga_img_info_t *dst,
					const struct rk_rga2_format_info *fmt,
					const struct rk_rga2_transform *transform,
					u32 stride, u32 uv_stride,
					__u64 y_lt, __u64 u_lt, __u64 v_lt,
					__u64 *y_addr, __u64 *u_addr,
					__u64 *v_addr);
static int __maybe_unused rk_rga_job_hw_type(struct rk_rga_job *job,
					     enum rk_rga_hw_type *type);
static int rk_rga_job_hw_type_mask(struct rk_rga_job *job, u32 *type_mask);
static int rk_rga_job_sched_hw_type_mask(struct rk_rga_job *job,
					 u32 *type_mask);
static int rk_rga_task_plan_build(struct rk_rga_job *job,
				  enum rk_rga_hw_type hw_type);
static int rk_rga_job_emit_cmd(struct rk_rga_hw *hw, struct rk_rga_job *job);
static void rk_rga2_emit_mmu(struct rk_rga_job *job);
static int rk_rga2_emit_simple_bitblt(struct rk_rga_job *job);
static int rk_rga2_emit_color_fill(struct rk_rga_job *job);
static int rk_rga2_emit_color_palette(struct rk_rga_job *job);
static int rk_rga2_emit_update_palette(struct rk_rga_job *job);
static u32 rk_rga2_alpha_bitmap_ctrl1(void);
static u32 rk_rga2_osd_alpha_ctrl1(void);
static u32 rk_rga2_pack_nn_quantize(__s16 r, __s16 g, __s16 b);
static int rk_rga3_emit_simple_bitblt(struct rk_rga_job *job);
static int rk_rga3_alpha_factors(u8 pd_mode, u32 *top_factor,
				 u32 *bottom_factor);
static int rk_rga2_validate_bitblt(const struct rga_req *task,
				   struct rk_rga2_bitblt_profile *profile);
static int rk_rga3_validate_bitblt(const struct rga_req *task,
				   struct rk_rga3_bitblt_profile *profile);
static int rk_rga_request_check(const struct rga_user_request *user);
static int rk_rga_request_ioctl_ret(int ret);
static int rk_rga_request_config(struct rk_rga_session *session,
				 const struct rga_user_request *user,
				 struct rk_rga_job **job_out);
static int rk_rga_import_one(struct rk_rga_session *session,
			     struct rga_external_buffer *buffer,
			     struct rk_rga_import **import_out);
static struct rk_rga_hw *
rk_rga_find_best_hw_for_job(struct list_head *hw_list, struct rk_rga_job *job,
			    u32 type_mask, u32 rr_start);
static u32 rk_rga_find_free_core_mask(struct list_head *hw_list,
				      enum rk_rga_hw_type type);
static void rk_rga_hw_enqueue_job_locked(struct rk_rga_hw *hw,
					 struct rk_rga_job *job);
static bool rk_rga_hw_abort_session_jobs(struct rk_rga_hw *hw,
					 struct rk_rga_session *session,
					 int result, int *stop_ret);
static struct rk_rga_hw *
rk_rga_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev);

/*
 * The register of the window that reads the source: WIN0, or its WIN1 twin
 * when the overlay unit places the result over the destination.
 */
static u32 rk_rga3_kunit_src_win(const u32 *cmd, u32 win0_offset)
{
	u32 win1 = RK_RGA3_WIN1_RD_CTRL_OFFSET;

	if (cmd[win1 / 4] & RK_RGA3_WIN0_ENABLE)
		win0_offset += win1 - RK_RGA3_WIN0_RD_CTRL_OFFSET;

	return cmd[win0_offset / 4];
}

/* The write base is the surface's; only the overlay offset moves the window. */
static void rk_rga3_kunit_expect_placed(struct kunit *test, const u32 *cmd,
					const struct rga_img_info_t *dst)
{
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(dst->yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			dst->x_offset | ((u32)dst->y_offset << 16));
}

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
	struct rk_rga2_transform transform;

	KUNIT_EXPECT_EQ(test, rk_rga2_decode_transform(&task, &transform), 0);
	KUNIT_EXPECT_EQ(test, transform.src_rot_mode, rot);
	KUNIT_EXPECT_EQ(test, transform.src_mir_mode, mir);
	KUNIT_EXPECT_EQ(test, transform.rot_90, !!(rot & 1));
	KUNIT_EXPECT_EQ(test, transform.x_mirror, x_mirror);
	KUNIT_EXPECT_EQ(test, transform.y_mirror, y_mirror);
	KUNIT_EXPECT_EQ(test, transform.dst_act_w, dst_w);
	KUNIT_EXPECT_EQ(test, transform.dst_act_h, dst_h);
}

static void rk_rga2_decode_transform_kunit(struct kunit *test)
{
	struct rk_rga2_transform transform;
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

	KUNIT_EXPECT_EQ(test, rk_rga2_decode_transform(&bad, &transform), 0);
	KUNIT_EXPECT_EQ(test, transform.src_rot_mode, 0);
	KUNIT_EXPECT_EQ(test, transform.src_mir_mode, 0);
	KUNIT_EXPECT_FALSE(test, transform.rot_90);
	KUNIT_EXPECT_EQ(test, transform.dst_act_w, 640);
	KUNIT_EXPECT_EQ(test, transform.dst_act_h, 480);
	bad.sina = 0;
	bad.cosa = 65536;
	bad.src.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga2_decode_transform(&bad, &transform),
			-EOPNOTSUPP);
}

static void rk_rga3_rotate_flags_kunit(struct kunit *test)
{
	struct rga_req task = {};
	u32 flags = U32_MAX;

	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga3_rotate_flags(&task, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags, RK_RGA3_ROT_BIT_ROT_90);

	task.rotate_mode = 1;
	task.sina = 0;
	task.cosa = -65536;
	flags = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga3_rotate_flags(&task, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags,
			RK_RGA3_ROT_BIT_X_MIRROR |
			RK_RGA3_ROT_BIT_Y_MIRROR);

	task.rotate_mode = 1;
	task.sina = -65536;
	task.cosa = 0;
	flags = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga3_rotate_flags(&task, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags,
			RK_RGA3_ROT_BIT_ROT_90 |
			RK_RGA3_ROT_BIT_X_MIRROR |
			RK_RGA3_ROT_BIT_Y_MIRROR);

	task.rotate_mode = 1 | (2 << 4);
	task.sina = -65536;
	task.cosa = 0;
	flags = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga3_rotate_flags(&task, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags,
			RK_RGA3_ROT_BIT_ROT_90 | RK_RGA3_ROT_BIT_Y_MIRROR);

	task.rotate_mode = 0x5;
	task.sina = 0;
	task.cosa = 0;
	flags = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga3_rotate_flags(&task, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags, 0);

	task.rotate_mode = 0xf0;
	flags = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga3_rotate_flags(&task, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags, 0);

	task.src.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_rotate_flags(&task, &flags),
			-EOPNOTSUPP);
}

static void rk_rga2_dst_corner_expect(struct kunit *test,
				      const struct rk_rga2_transform *transform,
				      u64 expected)
{
	struct rga_img_info_t dst = {
		.yrgb_addr = 0x1000,
		.act_w = 4,
		.act_h = 3,
	};
	struct rk_rga2_format_info fmt = {
		.pixel_width = 4,
		.x_div = 1,
		.y_div = 1,
	};
	u64 y_addr;
	u64 u_addr;
	u64 v_addr;

	KUNIT_EXPECT_EQ(test,
			rk_rga2_select_dst_addresses(&dst, &fmt, transform,
						     32, 0, dst.yrgb_addr,
						     0, 0, &y_addr,
						     &u_addr, &v_addr),
			0);
	KUNIT_EXPECT_EQ(test, y_addr, expected);
	KUNIT_EXPECT_EQ(test, u_addr, 0);
	KUNIT_EXPECT_EQ(test, v_addr, 0);
}

static void rk_rga2_dst_corner_kunit(struct kunit *test)
{
	struct rk_rga2_transform identity = { };
	struct rk_rga2_transform x_mirror = {
		.src_mir_mode = 1,
		.x_mirror = true,
	};
	struct rk_rga2_transform y_mirror = {
		.src_mir_mode = 2,
		.y_mirror = true,
	};
	struct rk_rga2_transform rot_180 = {
		.src_rot_mode = 2,
		.x_mirror = true,
		.y_mirror = true,
	};
	struct rk_rga2_transform rot_90 = {
		.src_rot_mode = 1,
		.rot_90 = true,
	};
	struct rk_rga2_transform rot_270 = {
		.src_rot_mode = 3,
		.rot_90 = true,
		.x_mirror = true,
		.y_mirror = true,
	};

	rk_rga2_dst_corner_expect(test, &identity, 0x1000);
	rk_rga2_dst_corner_expect(test, &x_mirror, 0x100c);
	rk_rga2_dst_corner_expect(test, &y_mirror, 0x1040);
	rk_rga2_dst_corner_expect(test, &rot_180, 0x104c);
	rk_rga2_dst_corner_expect(test, &rot_90, 0x100c);
	rk_rga2_dst_corner_expect(test, &rot_270, 0x1040);
}

static struct rga_req rk_rga_fill_task(u32 core)
{
	return (struct rga_req) {
		.render_mode = RK_RGA_RENDER_COLOR_FILL,
		.core = core,
		.dst = {
			.act_w = 64,
			.act_h = 32,
			.vir_w = 64,
			.vir_h = 32,
			.format = RK_RGA_FORMAT_RGBA_8888,
		},
	};
}

static DEFINE_SPINLOCK(rk_rga_kunit_fence_lock);

static long rk_rga_ioctl_get_version(struct rk_rga_service *rga,
				      unsigned long arg);
static long rk_rga_ioctl_get_rga2_version(struct rk_rga_service *rga,
					   unsigned long arg);
static long rk_rga_ioctl_get_hw_versions(struct rk_rga_service *rga,
					  unsigned long arg);
static long rk_rga_ioctl_get_driver_version(unsigned long arg);
static long rk_rga_ioctl_blit(unsigned long arg, struct rk_rga_session *session,
			      __u32 sync_mode);
static long rk_rga_ioctl_request_create(unsigned long arg,
					struct rk_rga_session *session);
static long rk_rga_ioctl_request_cancel(unsigned long arg,
					struct rk_rga_session *session);
static long rk_rga_ioctl_request_submit(unsigned long arg,
					struct rk_rga_session *session,
					bool run);
static long rk_rga_ioctl_import_buffer(unsigned long arg,
				       struct rk_rga_session *session);
static long rk_rga_ioctl_release_buffer(unsigned long arg,
					struct rk_rga_session *session);
static long rk_rga_ioctl(struct file *file, unsigned int cmd, unsigned long arg);

struct rk_rga_kunit_sync_ioctl {
	struct work_struct work;
	struct completion completed;
	struct rk_rga_session *session;
	void __user *task_user;
	long ret;
	bool done;
};

static void rk_rga_kunit_sync_ioctl_work(struct work_struct *work)
{
	struct rk_rga_kunit_sync_ioctl *ioctl =
		container_of(work, struct rk_rga_kunit_sync_ioctl, work);

	ioctl->ret = rk_rga_ioctl_blit((unsigned long)ioctl->task_user,
				       ioctl->session, RGA_BLIT_SYNC);
	WRITE_ONCE(ioctl->done, true);
	complete(&ioctl->completed);
}

struct rk_rga_kunit_sync_cleanup {
	struct rk_rga_kunit_sync_ioctl *ioctl;
	struct rk_rga_session *session;
	struct rk_rga_hw *hw;
};

static void rk_rga_kunit_sync_cleanup(void *data)
{
	struct rk_rga_kunit_sync_cleanup *cleanup = data;
	unsigned long flags;

	spin_lock_irqsave(&cleanup->hw->job_lock, flags);
	cleanup->hw->removing = true;
	spin_unlock_irqrestore(&cleanup->hw->job_lock, flags);
	rk_rga_hw_abort_session_jobs(cleanup->hw, cleanup->session,
				     -ECANCELED, NULL);
	cancel_work_sync(&cleanup->ioctl->work);
	cancel_delayed_work_sync(&cleanup->hw->timeout_work);
}

static struct rk_rga_service *
rk_rga_kunit_alloc_service(struct kunit *test)
{
	struct rk_rga_service *rga;

	rga = kunit_kzalloc(test, sizeof(*rga), GFP_KERNEL);
	if (!rga)
		return NULL;
	rk_rga_service_state_init(rga);

	return rga;
}

static struct rk_rga_service *
rk_rga_kunit_session_init(struct kunit *test,
			   struct rk_rga_session *session)
{
	struct rk_rga_service *rga = rk_rga_kunit_alloc_service(test);

	if (!rga)
		return NULL;
	rk_rga_session_init(session, rga);

	return rga;
}

static struct rk_rga_import *rk_rga_kunit_import(struct kunit *test);

static void __user *rk_rga_kunit_user_buffer(struct kunit *test, size_t size)
{
	unsigned long useraddr;

	useraddr = kunit_vm_mmap(test, NULL, 0, PAGE_ALIGN(size ? size : 1),
				 PROT_READ | PROT_WRITE,
				 MAP_ANONYMOUS | MAP_PRIVATE, 0);
	if (!useraddr || useraddr >= TASK_SIZE) {
		KUNIT_FAIL(test, "failed to allocate userspace buffer");
		return NULL;
	}

	return (void __user *)useraddr;
}

static void rk_rga_kunit_fence_put(void *data)
{
	dma_fence_put(data);
}

static void rk_rga_kunit_close_fd(void *data)
{
	close_fd((int)(unsigned long)data - 1);
}

static void rk_rga_kunit_fput(void *data)
{
	__fput_sync(data);
}

static void rk_rga_kunit_device_release(struct device *dev)
{
}

static void rk_rga_kunit_release_file(void *data)
{
	struct file *file = data;

	if (file->private_data)
		rk_rga_release(NULL, file);
}

static void rk_rga_kunit_cancel_work(void *data)
{
	cancel_work_sync(data);
}

static void rk_rga_kunit_cancel_delayed_work(void *data)
{
	cancel_delayed_work_sync(data);
}

static int rk_rga_kunit_track_fd(struct kunit *test, int fd)
{
	if (fd < 0)
		return fd;
	return kunit_add_action_or_reset(test, rk_rga_kunit_close_fd,
					 (void *)(unsigned long)(fd + 1));
}

static void rk_rga_kunit_release_fd(struct kunit *test, int fd)
{
	kunit_release_action(test, rk_rga_kunit_close_fd,
			     (void *)(unsigned long)(fd + 1));
}

static int rk_rga_kunit_track_fence(struct kunit *test,
				     struct dma_fence *fence)
{
	if (!fence)
		return 0;
	return kunit_add_action_or_reset(test, rk_rga_kunit_fence_put, fence);
}

static struct dma_fence *rk_rga_kunit_get_fence(struct kunit *test, int fd)
{
	struct dma_fence *fence = sync_file_get_fence(fd);

	if (rk_rga_kunit_track_fence(test, fence))
		return NULL;
	return fence;
}

struct rk_rga_kunit_reserved_fd {
	struct sync_file *sync_file;
	int fd;
	bool installed;
};

static void rk_rga_kunit_cleanup_reserved_fd(void *data)
{
	struct rk_rga_kunit_reserved_fd *reserved = data;

	if (reserved->installed)
		close_fd(reserved->fd);
	else
		rk_rga_fence_abort_fd(reserved->fd, reserved->sync_file);
}

static struct rk_rga_kunit_reserved_fd *
rk_rga_kunit_track_reserved_fd(struct kunit *test, int fd,
				struct sync_file *sync_file)
{
	struct rk_rga_kunit_reserved_fd *reserved;
	int ret;

	if (fd < 0)
		return NULL;
	reserved = kunit_kzalloc(test, sizeof(*reserved), GFP_KERNEL);
	if (!reserved) {
		rk_rga_fence_abort_fd(fd, sync_file);
		return NULL;
	}
	reserved->fd = fd;
	reserved->sync_file = sync_file;
	ret = kunit_add_action_or_reset(test,
					rk_rga_kunit_cleanup_reserved_fd,
					reserved);
	if (ret)
		return NULL;

	return reserved;
}

static struct dma_fence *rk_rga_kunit_alloc_fence(struct kunit *test)
{
	struct dma_fence *fence;

	fence = kzalloc_obj(*fence, GFP_KERNEL);
	if (!fence)
		return NULL;

	dma_fence_init(fence, &rk_rga_fence_ops, &rk_rga_kunit_fence_lock,
		       dma_fence_context_alloc(1), 1);
	if (rk_rga_kunit_track_fence(test, fence))
		return NULL;

	return fence;
}

static int rk_rga_kunit_install_fence_fd(struct kunit *test,
					  struct dma_fence *fence)
{
	struct sync_file *sync_file;
	int reserved_fd;
	int fd;
	int ret;

	/*
	 * A case runs in a fresh kthread whose file table starts empty, so the
	 * lowest descriptor handed out here would be zero.  A process never
	 * submits descriptor zero as an acquire fence -- there it is stdin --
	 * which is why the legacy BLIT ABI reads in_fence_fd == 0 as "no
	 * fence".  A fixture that installs its sync-file there hands over a
	 * fence the ABI is required to ignore, which un-gates the jobs the
	 * pending-acquire cases need to stay blocked.  Burn the low descriptor
	 * first, the way the MPP suite does for its dma-buf descriptors, so
	 * this one is positive like a process's.
	 */
	reserved_fd = get_unused_fd_flags(O_CLOEXEC);
	if (reserved_fd < 0)
		return reserved_fd;

	fd = rk_rga_fence_create_fd(fence, &sync_file);
	put_unused_fd(reserved_fd);
	if (fd < 0)
		return fd;

	rk_rga_fence_install_fd(fd, sync_file);
	ret = rk_rga_kunit_track_fd(test, fd);
	if (ret)
		return ret;

	return fd;
}

static struct rga_img_info_t rk_rga_kunit_img(u64 addr, u32 format,
					      u16 width, u16 height)
{
	return (struct rga_img_info_t) {
		.yrgb_addr = addr,
		.uv_addr = rk_rga_format_is_yuv(format) ? addr + 0x100000 : 0,
		.format = format,
		.act_w = width,
		.act_h = height,
		.vir_w = width,
		.vir_h = height,
	};
}

/*
 * Convert a pixel-width test image to the raster 10-bit byte-stride ABI
 * (compact rows pack 10 bits/pixel, incompact rows 2 bytes/pixel).  Call
 * after rk_rga_kunit_img() for every RASTER 10-bit image; TILE/FBC 10-bit
 * images keep the pixel convention.
 */
static void rk_rga_kunit_img_10b_stride(struct rga_img_info_t *img)
{
	img->vir_w = img->compact_mode == RK_RGA_10BIT_INCOMPACT ?
		     img->vir_w * 2 :
		     DIV_ROUND_UP((u32)img->vir_w * 10, 8);
}

static struct rga_req rk_rga_ffmpeg_bitblt_task(u32 src_format,
						u32 dst_format)
{
	return (struct rga_req) {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000, src_format, 1920, 1080),
		.dst = rk_rga_kunit_img(0x20000000, dst_format, 1280, 720),
		.yuv2rgb_mode = 1,
		.in_fence_fd = -1,
	};
}

static struct rga_req rk_rga_librga_splice_task(u64 src_addr, u32 dst_x)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(src_addr, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_RGBA_8888, 2560, 720),
	};

	task.dst.x_offset = dst_x;
	task.dst.act_w = 1280;

	return task;
}

static struct rga_req rk_rga_librga_side_border_task(u16 src_x, u16 dst_x,
						    u16 width, bool reflect,
						    u32 core)
{
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				  width, 48);
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = core,
		.rotate_mode = reflect ? 2 : 0,
	};

	img.vir_w = 320;
	task.src = img;
	task.dst = img;
	task.src.x_offset = src_x;
	task.dst.x_offset = dst_x;

	return task;
}

static struct rga_req rk_rga_librga_padding_task(u16 src_y, u16 dst_y,
						 u16 height, bool reflect)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    2048, 912);
	task.src.y_offset = src_y;
	task.src.act_h = height;
	task.dst.x_offset = 256;
	task.dst.y_offset = dst_y;
	task.dst.act_w = 1280;
	task.dst.act_h = height;
	task.rotate_mode = reflect ? 3 : 0;
	task.yuv2rgb_mode = 0;

	return task;
}

static void rk_rga2_line_irq_ack_kunit(struct kunit *test)
{
	const u32 enables = RK_RGA2_INT_ENABLE_MASK | RK_RGA2_INT_LINE_RD_EN |
			    RK_RGA2_INT_LINE_WR_EN;
	const u32 line_clear = RK_RGA2_INT_LINE_RD_CLEAR |
			       RK_RGA2_INT_LINE_WR_CLEAR;
	const u32 flags = RK_RGA2_INT_DONE_MASK | RK_RGA2_INT_ERROR_MASK |
			  RK_RGA2_INT_LINE_MASK;

	/* A line-only acknowledge keeps the enables and strobes line clears. */
	KUNIT_EXPECT_EQ(test,
			rk_rga2_line_irq_ack(enables | RK_RGA2_INT_LINE_MASK),
			enables | line_clear);
	/*
	 * A completion or error that latched after the handler's snapshot is
	 * neither written back nor acknowledged, whatever the register reads.
	 */
	KUNIT_EXPECT_EQ(test, rk_rga2_line_irq_ack(enables | flags),
			enables | line_clear);
	KUNIT_EXPECT_EQ(test,
			rk_rga2_line_irq_ack(enables | flags |
					     RK_RGA2_INT_CLEAR_MASK),
			enables | line_clear);
	KUNIT_EXPECT_EQ(test,
			rk_rga2_line_irq_ack(U32_MAX) &
			(RK_RGA2_INT_CLEAR_MASK | flags), line_clear);
	KUNIT_EXPECT_EQ(test, rk_rga2_line_irq_ack(0), line_clear);
}

static void rk_rga2_pre_intr_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	struct rga_req task = rk_rga_fill_task(BIT(2));
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 1,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	struct rga_pre_intr_info intr = {
		.enable = 1,
		.read_intr_en = 1,
		.write_intr_en = 1,
		.read_hold_en = 1,
		.read_threshold = 0x0345,
		.write_start = 0x1234,
		.write_step = 0x1456,
	};

	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_read_line(&intr),
			FIELD_PREP(RK_RGA2_LINE_RD_THRESHOLD,
				   intr.read_threshold));
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_write_line(&intr),
			FIELD_PREP(RK_RGA2_LINE_WR_START,
				   intr.write_start) |
			FIELD_PREP(RK_RGA2_LINE_WR_STEP, intr.write_step));
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_int_enable(&intr),
			RK_RGA2_INT_LINE_RD_EN | RK_RGA2_INT_LINE_WR_EN);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_sys_ctrl(&intr),
			RK_RGA2_SYS_CTRL_HOLD_MODE_EN);

	intr.enable = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_read_line(&intr), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_write_line(&intr), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_int_enable(&intr), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_sys_ctrl(&intr), 0U);

	intr.enable = 1;
	task.pre_intr_info = intr;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	memset(cmd, 0, sizeof(cmd));
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_RGBA_8888);
	task.core = BIT(2);
	task.pre_intr_info = intr;
	job.tasks = &task;
	job.import_count = 2;
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
}

static void rk_rga2_fill_yuv_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	struct rga_req task = rk_rga_fill_task(BIT(2));
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 1,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 y_stride_bytes;
	u32 uv_stride_bytes;
	u32 expected_base;
	u32 expected_dst_info;

	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    128, 64);
	task.dst.vir_w = 256;
	task.dst.vir_h = 128;
	task.dst.x_offset = 16;
	task.dst.y_offset = 8;
	task.yuv2rgb_mode = 2 << 2;
	task.fg_color = 0xff00ff00;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	y_stride_bytes = ALIGN((u32)task.dst.vir_w, 4);
	uv_stride_bytes = ALIGN((u32)task.dst.vir_w, 4);
	expected_base = lower_32_bits(task.dst.yrgb_addr +
				      (u64)task.dst.y_offset *
				      y_stride_bytes +
				      task.dst.x_offset);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_base);
	expected_base = lower_32_bits(task.dst.uv_addr +
				      (u64)(task.dst.y_offset / 2) *
				      uv_stride_bytes +
				      task.dst.x_offset);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE1_OFFSET / 4],
			expected_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			y_stride_bytes >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			((u32)task.dst.act_w - 1) |
			(((u32)task.dst.act_h - 1) << 16));
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xa) |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
			task.fg_color);

	memset(cmd, 0, sizeof(cmd));
	task.dst.x_offset = 1;
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), -EINVAL);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.dst.x_offset = 16;
	task.yuv2rgb_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), -EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	/* librga asks for BT.709 through full CSC, with or without a mode. */
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			  RK_RGA2_DST_FULL_CSC_EN);
	task.yuv2rgb_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	task.full_csc.flag = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), -EOPNOTSUPP);
}

static void rk_rga2_fill_packed_yuv_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	struct rga_req task = rk_rga_fill_task(BIT(2));
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 1,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	struct rk_rga2_format_info info;
	u32 stride_bytes;
	u32 expected_base;
	u32 expected_dst_info;

	/* Reading swaps YVYU's chroma twice over; writing leaves it in order. */
	KUNIT_ASSERT_EQ(test, rk_rga2_format_info(RK_RGA_FORMAT_YVYU_422,
						  false, &info), 0);
	KUNIT_EXPECT_TRUE(test, info.uv_swap);
	KUNIT_EXPECT_TRUE(test, info.rb_swap);
	KUNIT_ASSERT_EQ(test, rk_rga2_format_info(RK_RGA_FORMAT_YVYU_422,
						  true, &info), 0);
	KUNIT_EXPECT_FALSE(test, info.uv_swap);
	KUNIT_EXPECT_FALSE(test, info.rb_swap);

	/* The alpha-last 16-bit formats can be written but not read. */
	KUNIT_EXPECT_EQ(test, rk_rga2_format_info(RK_RGA_FORMAT_RGBA_5551,
						  true, &info), 0);
	KUNIT_EXPECT_EQ(test, rk_rga2_format_info(RK_RGA_FORMAT_RGBA_5551,
						  false, &info), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga2_format_info(RK_RGA_FORMAT_ARGB_5551,
						  false, &info), 0);

	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YUYV_422,
				    128, 64);
	task.dst.vir_w = 256;
	task.dst.vir_h = 128;
	task.dst.x_offset = 16;
	task.dst.y_offset = 8;
	task.yuv2rgb_mode = 2 << 2;
	task.fg_color = 0xff00ff00;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	stride_bytes = ALIGN((u32)task.dst.vir_w * 2, 4);
	expected_base = lower_32_bits(task.dst.yrgb_addr +
				      (u64)task.dst.y_offset *
				      stride_bytes +
				      (u64)task.dst.x_offset * 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE1_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE2_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			stride_bytes >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			((u32)task.dst.act_w - 1) |
			(((u32)task.dst.act_h - 1) << 16));
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xe) |
			    RK_RGA2_DST_UV_SWAP |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
			task.fg_color);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.format = RK_RGA_FORMAT_UYVY_422;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xc) |
			    RK_RGA2_DST_UV_SWAP |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.format = RK_RGA_FORMAT_YUYV_420;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xf) |
			    RK_RGA2_DST_UV_SWAP |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_base);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.format = RK_RGA_FORMAT_YVYU_420;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xf) |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_base);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.format = RK_RGA_FORMAT_VYUY_420;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xd) |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_base);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.format = RK_RGA_FORMAT_UYVY_420;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xd) |
			    RK_RGA2_DST_UV_SWAP |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_base);
}

static void rk_rga2_rectangle_task_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = {};
	static const struct {
		u16 x;
		u16 y;
		u16 w;
		u16 h;
	} rects[] = {
		{ 100, 200, 300, 4 },
		{ 100, 292, 300, 4 },
		{ 100, 204, 4, 88 },
		{ 396, 204, 4, 88 },
	};
	struct rga_req *tasks;
	struct rk_rga_job job = {
		.task_count = ARRAY_SIZE(rects),
		.import_count = 1,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 stride_bytes;

	tasks = kunit_kcalloc(test, job.task_count, sizeof(*tasks), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job.tasks = tasks;

	for (u32 i = 0; i < job.task_count; i++) {
		tasks[i] = rk_rga_fill_task(BIT(2));
		tasks[i].dst = rk_rga_kunit_img(0x20000000,
						 RK_RGA_FORMAT_RGBA_8888,
						 rects[i].w, rects[i].h);
		tasks[i].dst.vir_w = 640;
		tasks[i].dst.vir_h = 480;
		tasks[i].dst.x_offset = rects[i].x;
		tasks[i].dst.y_offset = rects[i].y;
		tasks[i].fg_color = 0xff00ff00;
	}

	stride_bytes = ALIGN((u32)tasks[0].dst.vir_w * 4, 4);
	for (u32 i = 0; i < job.task_count; i++) {
		enum rk_rga_hw_type type = 0;
		u32 expected_base;

		memset(cmd, 0, sizeof(cmd));
		rk_rga_job_current_exec(&job)->cmd_ready = false;

		KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
		KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
		KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_fill(&job), 0);
		KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);

		expected_base = lower_32_bits(tasks[i].dst.yrgb_addr +
					      (u64)rects[i].y *
					      stride_bytes +
					      (u64)rects[i].x * 4);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
				expected_base);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
				stride_bytes >> 2);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
				((u32)rects[i].w - 1) |
				(((u32)rects[i].h - 1) << 16));
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
				tasks[i].fg_color);

		if (i + 1 < job.task_count)
			KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job,
									0));
		else
			KUNIT_EXPECT_FALSE(test, rk_rga_kunit_advance_task(&job,
									 0));
	}

	rk_rga_kunit_free_execs(&job);
}

static void rk_rga2_mosaic_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				 1280, 720);
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	img.act_w = 300;
	img.act_h = 200;
	task.src = img;
	task.dst = img;
	task.yuv2rgb_mode = 0;
	task.mosaic_info.enable = 1;
	task.mosaic_info.mode = 2;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_MOSAIC_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MOSAIC_MODE_OFFSET / 4], 2U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(img.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(img.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			299U | (199U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			299U | (199U << 16));

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.mosaic_info.mode = 5;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.mosaic_info.mode = 2;
	task.dst.x_offset = 4;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);
}

static void rk_rga2_mosaic_task_array_emit_kunit(struct kunit *test)
{
	static const struct {
		u16 x;
		u16 y;
		u16 w;
		u16 h;
		u8 mode;
	} rects[] = {
		{ 32, 16, 96, 48, 1 },
		{ 320, 180, 160, 90, 3 },
	};
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	struct rga_req *tasks;
	struct rk_rga_job job = {
		.task_count = ARRAY_SIZE(rects),
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 stride_bytes;

	tasks = kunit_kcalloc(test, job.task_count, sizeof(*tasks), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job.tasks = tasks;

	for (u32 i = 0; i < job.task_count; i++) {
		struct rga_img_info_t img =
			rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					 rects[i].w, rects[i].h);

		tasks[i] = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
						     RK_RGA_FORMAT_RGBA_8888);
		img.vir_w = 640;
		img.vir_h = 480;
		img.x_offset = rects[i].x;
		img.y_offset = rects[i].y;
		tasks[i].src = img;
		tasks[i].dst = img;
		tasks[i].core = RK_RGA_CORE_RGA2_MASK;
		tasks[i].yuv2rgb_mode = 0;
		tasks[i].mosaic_info.enable = 1;
		tasks[i].mosaic_info.mode = rects[i].mode;
	}

	stride_bytes = ALIGN((u32)tasks[0].src.vir_w * 4, 4);
	for (u32 i = 0; i < job.task_count; i++) {
		enum rk_rga_hw_type type = 0;
		u32 expected_base;

		memset(cmd, 0, sizeof(cmd));
		rk_rga_job_current_exec(&job)->cmd_ready = false;

		KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
		KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
		KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
		KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);

		expected_base = lower_32_bits(tasks[i].src.yrgb_addr +
					      (u64)rects[i].y *
					      stride_bytes +
					      (u64)rects[i].x * 4);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
				expected_base);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
				expected_base);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
				((u32)rects[i].w - 1) |
				(((u32)rects[i].h - 1) << 16));
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
				((u32)rects[i].w - 1) |
				(((u32)rects[i].h - 1) << 16));
		KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
				  RK_RGA2_MODE_MOSAIC_EN);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MOSAIC_MODE_OFFSET / 4],
				(u32)rects[i].mode);

		if (i + 1 < job.task_count)
			KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job,
									0));
		else
			KUNIT_EXPECT_FALSE(test, rk_rga_kunit_advance_task(&job,
									 0));
	}

	rk_rga_kunit_free_execs(&job);
}

static void rk_rga2_rop_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = BIT(0) | BIT(1);
	task.alpha_rop_mode = 0x1;
	task.rop_code = RK_RGA_ROP_AND;
	/* Exact librga imrop identity tuple: rotate_mode=0, sina=0, cosa=1.0. */
	task.cosa = 65536;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 | RK_RGA2_ALPHA_ROP_SEL |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ROP_CTRL0_OFFSET / 4],
			0x00000070U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ROP_CTRL1_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test,
			cmd[RK_RGA2_SRC_INFO_OFFSET / 4] &
			RK_RGA2_SRC_ROT_MODE,
			0U);
	KUNIT_EXPECT_EQ(test,
			cmd[RK_RGA2_SRC_INFO_OFFSET / 4] &
			RK_RGA2_SRC_MIR_MODE,
			0U);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.rop_code = 0x12;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.rop_code = RK_RGA_ROP_AND;
	task.dst.act_w = 640;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    64, 32);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    32, 64);
	/* librga submits a 90-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test,
			cmd[RK_RGA2_SRC_INFO_OFFSET / 4] &
			RK_RGA2_SRC_ROT_MODE,
			FIELD_PREP(RK_RGA2_SRC_ROT_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			31U | (63U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 | RK_RGA2_ALPHA_ROP_SEL |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ROP_CTRL0_OFFSET / 4],
			0x00000070U);

	/*
	 * In place, the engine writes the canvas window, not the pre-swapped
	 * one on the wire: here only the canvas window touches the source...
	 */
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    256, 256);
	task.src.x_offset = 64;
	task.src.y_offset = 64;
	task.src.act_w = 64;
	task.src.act_h = 32;
	task.dst = task.src;
	task.dst.y_offset = 32;
	KUNIT_EXPECT_FALSE(test, rk_rga2_rop_bitblt_allowed(&task));

	/* ... and here only the wire window does. */
	task.dst = task.src;
	task.dst.x_offset = 32;
	KUNIT_EXPECT_TRUE(test, rk_rga2_rop_bitblt_allowed(&task));
}

static void rk_rga2_colorkey_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 src_info;
	u32 expected_trans;
	u32 expected_ctrl1;

	task.core = BIT(2);
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    320, 240);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    320, 240);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;
	task.alpha_rop_mode = 0x11;
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.src_trans_mode = 0x1e;
	task.color_key_min = 0x00112233;
	task.color_key_max = 0x00445566;
	expected_ctrl1 =
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_COLOR_M0,
			   RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_COLOR_M0,
			   RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M0,
			   RK_RGA2_ALPHA_ONE) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M0,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M0,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M1,
			   RK_RGA2_ALPHA_ONE) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M1,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M1,
			   RK_RGA2_ALPHA_PER_PIXEL);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	expected_trans =
		FIELD_PREP(RK_RGA2_SRC_TRANS_MODE, task.src_trans_mode) |
		FIELD_PREP(RK_RGA2_SRC_TRANS_ENABLE,
			   task.src_trans_mode >> 1);
	KUNIT_EXPECT_EQ(test, src_info & (RK_RGA2_SRC_TRANS_MODE |
					 RK_RGA2_SRC_TRANS_ENABLE),
			expected_trans);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_TR_COLOR0_OFFSET / 4],
			task.color_key_min);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_TR_COLOR1_OFFSET / 4],
			task.color_key_max);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4],
			expected_ctrl1);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.src_trans_mode = 0x1f;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	expected_trans =
		FIELD_PREP(RK_RGA2_SRC_TRANS_MODE, task.src_trans_mode) |
		FIELD_PREP(RK_RGA2_SRC_TRANS_ENABLE,
			   task.src_trans_mode >> 1);
	KUNIT_EXPECT_EQ(test, src_info & (RK_RGA2_SRC_TRANS_MODE |
					 RK_RGA2_SRC_TRANS_ENABLE),
			expected_trans);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.src_trans_mode = 0x1d;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.src_trans_mode = 0x1e;
	task.src.format = RK_RGA_FORMAT_RGB_888;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
}

static void rk_rga2_gauss_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	u32 gauss_coeffs[] = {
		FIELD_PREP(RK_RGA2_GAUSS_COE0, 1) |
		FIELD_PREP(RK_RGA2_GAUSS_COE1, 2) |
		FIELD_PREP(RK_RGA2_GAUSS_COE2, 3),
	};
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.gauss_coeffs = gauss_coeffs,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xfe;
	task.gauss_config.size = 3;
	task.gauss_config.coe_ptr = 0x1000;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_SRC_GAUSS_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_GAUSS_COE_OFFSET / 4],
			gauss_coeffs[0]);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			FIELD_PREP(RK_RGA2_ALPHA_SRC_GLOBAL, 0xfe));

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.act_w = 640;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.dst.act_w = task.src.act_w;
	task.gauss_config.size = 5;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EINVAL);
}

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
	KUNIT_EXPECT_FALSE(test, profile.color_key);

	/* Quantize carrying a color key must be rejected, not silently
	 * promoted to a color-key emission with an unvalidated
	 * src_trans_mode.
	 */
	task.color_key_min = 1;
	task.src_trans_mode = 0x07;	/* neither 0x1e nor 0x1f */
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, profile.color_key);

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
	KUNIT_EXPECT_FALSE(test, profile.osd);
}

static void rk_rga2_quantize_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_scale;
	u32 expected_offset;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = BIT(8);
	task.cosa = 65536; /* librga's value for no rotation */
	task.gr_color.gr_x_r = 0x100;
	task.gr_color.gr_x_g = 0x080;
	task.gr_color.gr_x_b = 0x3ff;
	task.gr_color.gr_y_r = -1;
	task.gr_color.gr_y_g = 0x020;
	task.gr_color.gr_y_b = 0x100;
	expected_scale = rk_rga2_pack_nn_quantize(0x100, 0x080, 0x3ff);
	expected_offset = rk_rga2_pack_nn_quantize(-1, 0x020, 0x100);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			  RK_RGA2_DST_NN_QUANTIZE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_QUANTIZE_SCALE_OFFSET / 4],
			expected_scale);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_QUANTIZE_OFFSET_OFFSET / 4],
			expected_offset);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4], 0U);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.gr_color.gr_x_g = 0x400;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), -EINVAL);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.gr_color.gr_x_g = 0x080;
	task.alpha_rop_flag = BIT(8) | BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job),
			-EOPNOTSUPP);
}

static void rk_rga2_alpha_bitmap_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_img_info_t src =
		rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				 1920, 1080);
	struct rga_img_info_t dst =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				 1920, 1080);
	struct rga_img_info_t pat =
		rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_ARGB_5551,
				 1280, 720);
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_ctrl0;
	u32 expected_dst_info;
	u32 expected_dst_vir_info;

	src.x_offset = 100;
	src.y_offset = 200;
	src.act_w = 1280;
	src.act_h = 720;
	dst.x_offset = 100;
	dst.y_offset = 200;
	dst.act_w = 1280;
	dst.act_h = 720;
	task.src = src;
	task.dst = dst;
	task.pat = pat;
	task.yuv2rgb_mode = 0;
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;
	task.alpha_rop_mode = 0x1;
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.rgba5551_alpha.flags = 1;
	task.rgba5551_alpha.alpha0 = 0x20;
	task.rgba5551_alpha.alpha1 = 0xe0;
	expected_ctrl0 = FIELD_PREP(RK_RGA2_ALPHA_ROP_0,
				    task.alpha_rop_flag & 0x1) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL,
				    (task.alpha_rop_flag >> 1) & 0x1) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE,
				    task.alpha_rop_mode);
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0x0) |
			    FIELD_PREP(RK_RGA2_DST_SRC1_FORMAT, 0x5) |
			    RK_RGA2_DST_SRC1_A1555_ALPHA_EN;
	expected_dst_vir_info = (1920U * 4 / 4) |
				((1280U * 2 / 4) << 16);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_BITBLT_MODE);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			expected_dst_vir_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE3_OFFSET / 4],
			lower_32_bits(pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BG_COLOR_OFFSET / 4],
			0x20000000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
			0xe0000000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			expected_ctrl0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4],
			rk_rga2_alpha_bitmap_ctrl1());

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.pat.format = RK_RGA_FORMAT_RGB_565;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.pat.format = RK_RGA_FORMAT_ARGB_5551;
	task.alpha_rop_flag &= ~RK_RGA2_ALPHA_FLAG_REAL_COLOR;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job),
			-EOPNOTSUPP);
}

static void rk_rga2_osd_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_img_info_t bg =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				 1280, 720);
	struct rga_img_info_t osd =
		rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				 64, 576);
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_ctrl0 = FIELD_PREP(RK_RGA2_OSD_CTRL0_MODE, 3) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_DIRECTION, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_BLOCK_COUNT, 5) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_FLAGS_INDEX, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_FIX_WIDTH, 47);
	u32 expected_ctrl1 = FIELD_PREP(RK_RGA2_OSD_CTRL1_FLAGS_MODE, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_MODE, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_DEFAULT_COLOR, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_THRESH, 40) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_Y, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_C, 1);
	u32 expected_dst_vir_info = (1280U * 4 / 4) |
				    ((64U * 4 / 4) << 16);
	u32 expected_cal0 = (211U << 24) | (17U << 16) |
			    (201U << 8) | 9U;
	u32 expected_cal1 = (231U << 8) | 23U;

	bg.x_offset = 100;
	bg.y_offset = 100;
	bg.act_w = 64;
	bg.act_h = 576;
	task.src = bg;
	task.dst = bg;
	task.pat = osd;
	task.yuv2rgb_mode = 0;
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE;
	task.alpha_rop_mode = 0x1;
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.osd_info.enable = 1;
	task.osd_info.mode_ctrl.mode = 3;
	task.osd_info.mode_ctrl.direction_mode = 1;
	task.osd_info.mode_ctrl.block_fix_width = 96;
	task.osd_info.mode_ctrl.block_num = 6;
	task.osd_info.mode_ctrl.invert_flags_mode = 1;
	task.osd_info.mode_ctrl.flags_index = 1;
	task.osd_info.mode_ctrl.default_color_sel = 1;
	task.osd_info.mode_ctrl.invert_enable = 0x6;
	task.osd_info.mode_ctrl.invert_mode = 1;
	task.osd_info.mode_ctrl.invert_thresh = 40;
	task.osd_info.cal_factor.yg_min = 9;
	task.osd_info.cal_factor.yg_max = 201;
	task.osd_info.cal_factor.crb_min = 17;
	task.osd_info.cal_factor.crb_max = 211;
	task.osd_info.cal_factor.alpha_min = 23;
	task.osd_info.cal_factor.alpha_max = 231;
	task.osd_info.last_flags0 = 0x2a;
	task.osd_info.last_flags1 = 0x01020304;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_BITBLT_MODE);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_OSD_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			   RK_RGA2_DST_SRC1_A1555_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			expected_dst_vir_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE3_OFFSET / 4],
			lower_32_bits(osd.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4],
			rk_rga2_osd_alpha_ctrl1());
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_CTRL0_OFFSET / 4],
			expected_ctrl0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_CTRL1_OFFSET / 4],
			expected_ctrl1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_INVERSION_CAL0_OFFSET / 4],
			expected_cal0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_INVERSION_CAL1_OFFSET / 4],
			expected_cal1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_LAST_FLAGS0_OFFSET / 4],
			0x2aU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_LAST_FLAGS1_OFFSET / 4],
			0x01020304U);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	type = 0;
	task.pat.vir_w = task.pat.act_w - 1;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), -EINVAL);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.pat.vir_w = osd.vir_w;
	task.pat.vir_h = task.pat.act_h - 1;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), -EINVAL);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.pat.vir_h = osd.vir_h;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.osd_info.mode_ctrl.color_mode = 1;
	task.osd_info.bpp2_info.color0.value = 0xff336699;
	task.osd_info.bpp2_info.color1.value = 0x80123456;
	expected_ctrl1 |= FIELD_PREP(RK_RGA2_OSD_CTRL1_COLOR_MODE, 1);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_CTRL1_OFFSET / 4],
			expected_ctrl1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_COLOR0_OFFSET / 4],
			0x336699U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_COLOR1_OFFSET / 4],
			0x123456U);

	task.osd_info.mode_ctrl.color_mode = 0;
	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.pat.format = RK_RGA_FORMAT_RGB_565;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.pat.format = RK_RGA_FORMAT_RGBA_8888;
	task.osd_info.mode_ctrl.block_fix_width = 95;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), -EINVAL);
}

static void rk_rga2_palette_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_img_info_t lut =
		rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				 16, 16);
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_COLOR_PALETTE,
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.pat = lut,
		.palette_mode = 3,
		.endian_mode = 1,
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 stride = ALIGN((u32)task.src.vir_w, 4);
	u32 expected_src_info = FIELD_PREP(RK_RGA2_SRC_FORMAT, 0xf) |
				RK_RGA2_SRC_CP_ENDIAN;

	task.src.x_offset = 3;
	task.src.y_offset = 5;
	task.src.act_w = 1270;
	task.src.act_h = 710;
	task.dst.act_w = task.src.act_w;
	task.dst.act_h = task.src.act_h;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_palette(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				   RK_RGA_RENDER_COLOR_PALETTE) |
			RK_RGA2_MODE_INTR_CF_E);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr +
				      (u64)task.src.y_offset * stride +
				      task.src.x_offset));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_INFO_OFFSET / 4],
			expected_src_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			stride >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			((u32)task.src.act_w - 1) |
			(((u32)task.src.act_h - 1) << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.src.format = RK_RGA_FORMAT_BPP4;
	task.palette_mode = 2;
	task.endian_mode = 0;
	task.src.x_offset = 6;
	task.src.y_offset = 7;
	stride = ALIGN((u32)task.src.vir_w >> 1, 4);
	expected_src_info = FIELD_PREP(RK_RGA2_SRC_FORMAT, 0xe);

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_palette(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr +
				      (u64)task.src.y_offset * stride +
				      (task.src.x_offset >> 1)));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_INFO_OFFSET / 4],
			expected_src_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			stride >> 2);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.palette_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_color_palette(&job), -EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);
}

static void rk_rga2_update_palette_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_UPDATE_PALETTE,
		.pat = rk_rga_kunit_img(0x30000000,
					RK_RGA_FORMAT_RGBA_8888, 16, 16),
		.palette_mode = 3,
		.fading = {
			.g = 0xff,
		},
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 1,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_update_palette(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				   RK_RGA2_HW_RENDER_UPDATE_PALETTE) |
			RK_RGA2_MODE_INTR_CF_E);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_PAT_CON_OFFSET / 4], 0x0f0fU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_FADING_CTRL_OFFSET / 4],
			0xff00U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MASK_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.palette_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_update_palette(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MASK_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.palette_mode = 4;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_update_palette(&job),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.palette_mode = 3;
	task.pat.act_w = 8;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_update_palette(&job),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);
}

static void rk_rga_request_check_kunit(struct kunit *test)
{
	struct rga_user_request user = {
		.task_ptr = 0x1000,
		.task_num = 1,
		.id = 1,
		.sync_mode = RGA_BLIT_SYNC,
	};

	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), 0);

	user.id = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);

	user.id = 1;
	user.task_ptr = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);

	user.task_ptr = 0x1000;
	user.task_num = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);

	user.task_num = RGA_TASK_NUM_MAX + 1;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EFBIG);

	user.task_num = RGA_TASK_NUM_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), 0);

	user.sync_mode = RGA_BLIT_ASYNC;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), 0);

	user.sync_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);
	user.sync_mode = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);
}

static void rk_rga_debug_event_ring_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	u32 i;

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	rga->debug_events = kunit_kcalloc(test, RK_RGA_DEBUG_EVENT_COUNT,
					  sizeof(*rga->debug_events),
					  GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga->debug_events);

	/* The default mask records rejections and terminal/rerouted jobs. */
	rk_rga_debug_record(rga, RK_RGA_DEBUG_REJECT_VALIDATE, NULL, 3,
			    -EOPNOTSUPP, -EINVAL, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count, 1U);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].result, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].rga3_result, -EINVAL);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].rga2_result, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].task_index, 3U);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].seq, 1ULL);

	rk_rga_debug_record(rga, RK_RGA_DEBUG_JOB_FAIL, NULL, 0, -EIO, 0, 0);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count, 2U);

	rga->debug_trace_mask |= RK_RGA_DEBUG_TRACE_JOB;
	rk_rga_debug_record(rga, RK_RGA_DEBUG_JOB_FAIL, NULL, 0, -EIO, 0, 0);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count, 3U);

	/* A full ring wraps and keeps the newest entries. */
	for (i = 0; i < RK_RGA_DEBUG_EVENT_COUNT; i++)
		rk_rga_debug_record(rga, RK_RGA_DEBUG_REJECT_CONFIG, NULL, i,
				    -EINVAL, 0, 0);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count,
			(u32)RK_RGA_DEBUG_EVENT_COUNT);
	KUNIT_EXPECT_EQ(test, rga->debug_event_next_seq,
			(u64)RK_RGA_DEBUG_EVENT_COUNT + 3);

	/* A NULL ring is tolerated rather than dereferenced. */
	rga->debug_events = NULL;
	rk_rga_debug_record(rga, RK_RGA_DEBUG_REJECT_CONFIG, NULL, 0, -EINVAL,
			    0, 0);
}

static void rk_rga_request_ioctl_ret_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_rga_request_ioctl_ret(0), 0);
	KUNIT_EXPECT_EQ(test, rk_rga_request_ioctl_ret(-EINVAL), -EFAULT);
	KUNIT_EXPECT_EQ(test, rk_rga_request_ioctl_ret(-ENOMEM), -EFAULT);
}

static void rk_rga_request_create_cancel_ioctl_kunit(struct kunit *test)
{
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	void __user *user;
	unsigned long uncopied;
	__u32 value = 0x55;
	__u32 id = 0;

	user = rk_rga_kunit_user_buffer(test, sizeof(value));
	KUNIT_ASSERT_NOT_NULL(test, user);
	uncopied = copy_to_user(user, &value, sizeof(value));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_request_create((unsigned long)user,
						    &session),
			0L);
	uncopied = copy_from_user(&id, user, sizeof(id));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_NE(test, id, 0U);
	request = idr_find(&session.requests, id);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_EXPECT_EQ(test, request->flags, 0x55U);

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_request_cancel((unsigned long)user,
						    &session),
			0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, id), NULL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_request_cancel((unsigned long)user,
						    &session),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_request_create(TASK_SIZE, &session),
			-EFAULT);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_request_cancel(TASK_SIZE, &session),
			-EFAULT);

	idr_destroy(&session.requests);
}

static void rk_rga_request_config_handles_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 7,
		.sync_mode = RGA_BLIT_ASYNC,
		.mpi_config_flags = 0x5a,
		/* This is imendJob()'s public absent-fence default. */
		.acquire_fence_fd = 0,
	};
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct rk_rga_job *job = NULL;
	void __user *task_user;
	unsigned long uncopied;
	int ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);

	task.handle_flag = 1;
	task.src.yrgb_addr = 11;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 12;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	user.task_ptr = (uintptr_t)task_user;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	request = kzalloc_obj(*request, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, request);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);

	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, request, 7, 8,
				  GFP_KERNEL),
			7);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 11, 12,
				  GFP_KERNEL),
			11);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 12, 13,
				  GFP_KERNEL),
			12);

	ret = rk_rga_request_config(&session, &user, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, 7), request);
	KUNIT_EXPECT_TRUE(test, request->configured);
	KUNIT_EXPECT_EQ(test, request->task_count, 1U);
	KUNIT_EXPECT_EQ(test, request->sync_mode, (u32)RGA_BLIT_ASYNC);
	KUNIT_EXPECT_EQ(test, request->mpi_config_flags, 0x5aU);
	KUNIT_EXPECT_EQ(test, request->acquire_fence_fd, 0);
	KUNIT_EXPECT_EQ(test, request->acquire_fence_count, 0U);
	KUNIT_EXPECT_EQ(test, request->release_fence_fd, -1);
	KUNIT_EXPECT_EQ(test, request->import_count, 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);
	KUNIT_EXPECT_EQ(test, request->tasks[0].handle_flag & 1, 0U);
	KUNIT_EXPECT_EQ(test, request->tasks[0].src.yrgb_addr,
			src_import->iova);
	KUNIT_EXPECT_EQ(test, request->tasks[0].dst.yrgb_addr,
			dst_import->iova);

	ret = rk_rga_request_config(&session, &user, &job);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, job);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, 7), NULL);
	KUNIT_EXPECT_EQ(test, job->task_count, 1U);
	KUNIT_EXPECT_EQ(test, job->sync_mode, (u32)RGA_BLIT_ASYNC);
	KUNIT_EXPECT_EQ(test, job->release_fence_fd, -1);
	KUNIT_EXPECT_EQ(test, job->import_count, 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);
	KUNIT_EXPECT_EQ(test, job->tasks[0].src.yrgb_addr,
			src_import->iova);
	KUNIT_EXPECT_EQ(test, job->tasks[0].dst.yrgb_addr,
			dst_import->iova);

	rk_rga_job_put(job);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	/* The consumed id may be reused without a late submit deleting it. */
	request = kunit_kzalloc(test, sizeof(*request), GFP_KERNEL);
	KUNIT_EXPECT_NOT_NULL(test, request);
	if (request) {
		ret = idr_alloc(&session.requests, request, 7, 8, GFP_KERNEL);
		KUNIT_EXPECT_EQ(test, ret, 7);
		if (ret == 7) {
			KUNIT_EXPECT_PTR_EQ(test,
					    idr_find(&session.requests, 7),
					    request);
			KUNIT_EXPECT_PTR_EQ(test,
					    idr_remove(&session.requests, 7),
					    request);
		}
	}
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 11),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 12),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
}

static void rk_rga_direct_img_mem_type_kunit(struct kunit *test)
{
	struct rga_req task = {};

	task.src.yrgb_addr = 5;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.src),
			RK_RGA_DIRECT_IMG_UNSUPPORTED_PHYS);

	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.src),
			RK_RGA_DIRECT_IMG_DMABUF);

	task.src.yrgb_addr = 0;
	task.src.uv_addr = 0x1000;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.src),
			RK_RGA_DIRECT_IMG_USERPTR);

	task.src.yrgb_addr = (u64)INT_MAX + 1;
	task.src.uv_addr = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.src),
			RK_RGA_DIRECT_IMG_USERPTR);

	task.src.yrgb_addr = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.src),
			RK_RGA_DIRECT_IMG_INVALID);

	task.mmu_info.mmu_flag = RK_RGA_MMU_DST;
	task.dst.yrgb_addr = 7;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.dst),
			RK_RGA_DIRECT_IMG_DMABUF);

	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC1;
	task.pat.yrgb_addr = 9;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.pat),
			RK_RGA_DIRECT_IMG_DMABUF);

	task.mmu_info.mmu_flag = RK_RGA_MMU_ELSE;
	task.pat.yrgb_addr = 0;
	task.pat.uv_addr = 0x2000;
	KUNIT_EXPECT_EQ(test, rk_rga_classify_direct_img(&task, &task.pat),
			RK_RGA_DIRECT_IMG_USERPTR);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_RGBA_8888);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src.yrgb_addr = (u64)INT_MAX + 1;
	task.dst.yrgb_addr = (u64)INT_MAX + PAGE_SIZE + 1;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
	task.src.vir_w = U16_MAX;
	task.src.vir_h = U16_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);

	/* 8K P010: vir_w is a 15360-byte stride, not a pixel count. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src = rk_rga_kunit_img(5, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    7680, 4320);
	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(6, RK_RGA_FORMAT_YCBCR_420_SP, 3840, 2160);
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE + 16;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	/* The active window is still bounded by the 8192-pixel canvas. */
	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE;
	task.src.act_w = 8194;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
}

static void rk_rga_request_config_direct_phys_reject_kunit(struct kunit *test)
{
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888),
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888),
	};
	struct rga_user_request user = {
		.task_num = ARRAY_SIZE(tasks),
		.id = 8,
		.acquire_fence_fd = -1,
	};
	struct rk_rga_session *session;
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *fd_fence;
	void __user *task_user;
	unsigned long uncopied;
	int acquire_fd;
	int ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(tasks));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);

	/* user_close_fence is 0, so the driver owns and must close this fd. */
	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);
	tasks[1].in_fence_fd = acquire_fd;

	tasks[0].handle_flag = 1;
	tasks[0].src.yrgb_addr = 81;
	tasks[0].src.uv_addr = 0;
	tasks[0].src.v_addr = 0;
	tasks[0].dst.yrgb_addr = 82;
	tasks[0].dst.uv_addr = 0;
	tasks[0].dst.v_addr = 0;
	tasks[1].handle_flag = 0;
	tasks[1].mmu_info.mmu_flag = 0;
	tasks[1].src.yrgb_addr = 0x10000000;
	tasks[1].src.uv_addr = 0;
	tasks[1].src.v_addr = 0;
	tasks[1].dst.yrgb_addr = 0x20000000;
	tasks[1].dst.uv_addr = 0;
	tasks[1].dst.v_addr = 0;
	user.task_ptr = (uintptr_t)task_user;

	uncopied = copy_to_user(task_user, tasks, sizeof(tasks));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));

	request = kzalloc_obj(*request, GFP_KERNEL);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->requests, request, 8, 9,
				  GFP_KERNEL),
			8);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, src_import, 81, 82,
				  GFP_KERNEL),
			81);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, dst_import, 82, 83,
				  GFP_KERNEL),
			82);

	ret = rk_rga_request_config(session, &user, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EOPNOTSUPP);
	fd_fence = sync_file_get_fence(acquire_fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence)
		dma_fence_put(fd_fence);
	else
		kunit_remove_action(test, rk_rga_kunit_close_fd,
				    (void *)(unsigned long)(acquire_fd + 1));
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session->requests, 8), request);
	KUNIT_EXPECT_FALSE(test, request->configured);
	KUNIT_EXPECT_PTR_EQ(test, request->tasks, NULL);
	KUNIT_EXPECT_PTR_EQ(test, request->imports, NULL);
	KUNIT_EXPECT_EQ(test, request->import_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	KUNIT_EXPECT_TRUE(test, rk_rga_request_remove_free(session, 8));
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session->imports, 81),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session->imports, 82),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	idr_destroy(&session->requests);
	idr_destroy(&session->imports);
}

static void rk_rga_request_reconfig_resources_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 9,
		.acquire_fence_fd = -1,
	};
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	struct rk_rga_import *old_src;
	struct rk_rga_import *old_dst;
	struct rk_rga_import *new_src;
	struct rk_rga_import *new_dst;
	void __user *task_user;
	unsigned long uncopied;
	int ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	user.task_ptr = (uintptr_t)task_user;

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	request = kzalloc_obj(*request, GFP_KERNEL);
	old_src = rk_rga_kunit_import(test);
	old_dst = rk_rga_kunit_import(test);
	new_src = rk_rga_kunit_import(test);
	new_dst = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, old_src);
	KUNIT_ASSERT_NOT_NULL(test, old_dst);
	KUNIT_ASSERT_NOT_NULL(test, new_src);
	KUNIT_ASSERT_NOT_NULL(test, new_dst);

	old_src->iova = 0x10000000;
	old_src->size = (size_t)1920 * 1080 * 4;
	old_dst->iova = 0x20000000;
	old_dst->size = (size_t)1280 * 720 * 4;
	new_src->iova = 0x30000000;
	new_src->size = (size_t)1920 * 1080 * 4;
	new_dst->iova = 0x40000000;
	new_dst->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, request, 9, 10,
				  GFP_KERNEL),
			9);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, old_src, 21, 22,
				  GFP_KERNEL),
			21);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, old_dst, 22, 23,
				  GFP_KERNEL),
			22);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, new_src, 23, 24,
				  GFP_KERNEL),
			23);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, new_dst, 24, 25,
				  GFP_KERNEL),
			24);

	task.handle_flag = 1;
	task.src.yrgb_addr = 21;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 22;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_request_config(&session, &user, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, request->import_count, 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&old_src->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&old_dst->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&new_src->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&new_dst->refs), 1);
	KUNIT_EXPECT_EQ(test, request->tasks[0].src.yrgb_addr,
			old_src->iova);
	KUNIT_EXPECT_EQ(test, request->tasks[0].dst.yrgb_addr,
			old_dst->iova);

	task.src.yrgb_addr = 23;
	task.dst.yrgb_addr = 24;
	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_request_config(&session, &user, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, request->import_count, 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&old_src->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&old_dst->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&new_src->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&new_dst->refs), 2);
	KUNIT_EXPECT_EQ(test, request->tasks[0].src.yrgb_addr,
			new_src->iova);
	KUNIT_EXPECT_EQ(test, request->tasks[0].dst.yrgb_addr,
			new_dst->iova);

	KUNIT_EXPECT_TRUE(test, rk_rga_request_remove_free(&session, 9));
	KUNIT_EXPECT_EQ(test, refcount_read(&new_src->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&new_dst->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 21), old_src);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 22), old_dst);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 23), new_src);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 24), new_dst);
	rk_rga_import_put(old_src);
	rk_rga_import_put(old_dst);
	rk_rga_import_put(new_src);
	rk_rga_import_put(new_dst);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
}

static void rk_rga_request_reconfig_fences_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 10,
	};
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *old_fence;
	struct dma_fence *new_fence;
	void __user *task_user;
	unsigned int old_base_refs;
	unsigned int new_base_refs;
	unsigned long uncopied;
	int old_fd;
	int new_fd;
	int ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	user.task_ptr = (uintptr_t)task_user;

	old_fence = rk_rga_kunit_alloc_fence(test);
	new_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, old_fence);
	KUNIT_ASSERT_NOT_NULL(test, new_fence);
	old_fd = rk_rga_kunit_install_fence_fd(test, old_fence);
	new_fd = rk_rga_kunit_install_fence_fd(test, new_fence);
	KUNIT_ASSERT_GE(test, old_fd, 0);
	KUNIT_ASSERT_GE(test, new_fd, 0);
	old_base_refs = kref_read(&old_fence->refcount);
	new_base_refs = kref_read(&new_fence->refcount);

	task.handle_flag = 1;
	task.feature.user_close_fence = 1;
	task.in_fence_fd = -1;
	task.src.yrgb_addr = 31;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 32;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	request = kzalloc_obj(*request, GFP_KERNEL);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, request, 10, 11,
				  GFP_KERNEL),
			10);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 31, 32,
				  GFP_KERNEL),
			31);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 32, 33,
				  GFP_KERNEL),
			32);

	user.acquire_fence_fd = old_fd;
	ret = rk_rga_request_config(&session, &user, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, request->acquire_fence_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, request->acquire_fences[0], old_fence);
	KUNIT_EXPECT_EQ(test, kref_read(&old_fence->refcount),
			old_base_refs + 1);
	KUNIT_EXPECT_EQ(test, kref_read(&new_fence->refcount),
			new_base_refs);

	user.acquire_fence_fd = new_fd;
	ret = rk_rga_request_config(&session, &user, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, request->acquire_fence_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, request->acquire_fences[0], new_fence);
	KUNIT_EXPECT_EQ(test, kref_read(&old_fence->refcount),
			old_base_refs);
	KUNIT_EXPECT_EQ(test, kref_read(&new_fence->refcount),
			new_base_refs + 1);

	KUNIT_EXPECT_TRUE(test, rk_rga_request_remove_free(&session, 10));
	KUNIT_EXPECT_EQ(test, kref_read(&new_fence->refcount), new_base_refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 31),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 32),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
	rk_rga_kunit_release_fd(test, old_fd);
	rk_rga_kunit_release_fd(test, new_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, old_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, new_fence);
}

static void rk_rga_request_config_ioctl_acquire_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 12,
		.sync_mode = RGA_BLIT_ASYNC,
		.release_fence_fd = 0x12345678,
	};
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *fd_fence;
	struct file *acquire_file;
	void __user *task_user;
	void __user *request_user;
	unsigned long uncopied;
	int acquire_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	request_user = rk_rga_kunit_user_buffer(test, sizeof(user));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, request_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	acquire_file = fget(acquire_fd);
	KUNIT_ASSERT_NOT_NULL(test, acquire_file);
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_fput,
					acquire_file);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	task.handle_flag = 1;
	task.src.yrgb_addr = 51;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 52;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	user.task_ptr = (uintptr_t)task_user;
	user.acquire_fence_fd = acquire_fd;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(request_user, &user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	request = kzalloc_obj(*request, GFP_KERNEL);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, request, 12, 13,
				  GFP_KERNEL),
			12);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 51, 52,
				  GFP_KERNEL),
			51);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 52, 53,
				  GFP_KERNEL),
			52);

	ret = rk_rga_ioctl_request_submit((unsigned long)request_user,
					  &session, false);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, 12), request);
	KUNIT_EXPECT_TRUE(test, request->configured);
	KUNIT_EXPECT_EQ(test, request->release_fence_fd, -1);
	KUNIT_EXPECT_EQ(test, request->acquire_fence_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, request->acquire_fences[0], acquire_fence);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);

	uncopied = copy_from_user(&user, request_user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, user.release_fence_fd, 0x12345678U);

	fd_fence = sync_file_get_fence(acquire_fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence) {
		KUNIT_ASSERT_EQ(test,
				rk_rga_kunit_track_fence(test, fd_fence), 0);
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);
	}
	/*
	 * The config ioctl consumed and closed acquire_fd (user_close_fence
	 * is 0), so the tracked close action must be canceled without
	 * running: at teardown the number may already belong to a reused fd.
	 */
	kunit_remove_action(test, rk_rga_kunit_close_fd,
			    (void *)(unsigned long)(acquire_fd + 1));

	KUNIT_EXPECT_TRUE(test, rk_rga_request_remove_free(&session, 12));
	kunit_release_action(test, rk_rga_kunit_fput, acquire_file);
	KUNIT_EXPECT_EQ(test, kref_read(&acquire_fence->refcount), 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 51),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 52),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
}

static void rk_rga_request_cancel_configured_ioctl_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	u32 coeffs[3] = { 7, 8, 9 };
	struct rga_user_request user = {
		.task_num = 1,
		.id = 13,
		.sync_mode = RGA_BLIT_ASYNC,
	};
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	void __user *task_user;
	void __user *request_user;
	void __user *cancel_user;
	void __user *coeff_user;
	unsigned int acquire_base_refs;
	unsigned long uncopied;
	__u32 cancel_id = 13;
	int acquire_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	request_user = rk_rga_kunit_user_buffer(test, sizeof(user));
	cancel_user = rk_rga_kunit_user_buffer(test, sizeof(cancel_id));
	coeff_user = rk_rga_kunit_user_buffer(test, sizeof(coeffs));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, request_user);
	KUNIT_ASSERT_NOT_NULL(test, cancel_user);
	KUNIT_ASSERT_NOT_NULL(test, coeff_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);
	acquire_base_refs = kref_read(&acquire_fence->refcount);

	task.handle_flag = 1;
	task.feature.user_close_fence = 1;
	task.src.yrgb_addr = 61;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 62;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xfe;
	task.gauss_config.size = 3;
	task.gauss_config.coe_ptr = (uintptr_t)coeff_user;
	user.task_ptr = (uintptr_t)task_user;
	user.acquire_fence_fd = acquire_fd;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(request_user, &user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(cancel_user, &cancel_id, sizeof(cancel_id));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(coeff_user, coeffs, sizeof(coeffs));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	request = kzalloc_obj(*request, GFP_KERNEL);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, request, 13, 14,
				  GFP_KERNEL),
			13);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 61, 62,
				  GFP_KERNEL),
			61);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 62, 63,
				  GFP_KERNEL),
			62);

	ret = rk_rga_ioctl_request_submit((unsigned long)request_user,
					  &session, false);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_TRUE(test, request->configured);
	KUNIT_EXPECT_NOT_NULL(test, request->gauss_coeffs);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);
	KUNIT_EXPECT_EQ(test, kref_read(&acquire_fence->refcount),
			acquire_base_refs + 1);

	ret = rk_rga_ioctl_request_cancel((unsigned long)cancel_user,
					  &session);
	KUNIT_EXPECT_EQ(test, ret, 0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, 13), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	KUNIT_EXPECT_EQ(test, kref_read(&acquire_fence->refcount),
			acquire_base_refs);

	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 61),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 62),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
}

static void rk_rga_release_configured_request_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 14,
		.sync_mode = RGA_BLIT_ASYNC,
	};
	struct rk_rga_session *session;
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct file file = {};
	void __user *task_user;
	void __user *request_user;
	unsigned int acquire_base_refs;
	unsigned long uncopied;
	int acquire_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	request_user = rk_rga_kunit_user_buffer(test, sizeof(user));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, request_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);
	acquire_base_refs = kref_read(&acquire_fence->refcount);

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	file.private_data = session;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_release_file,
					&file);
	KUNIT_ASSERT_EQ(test, ret, 0L);

	request = kzalloc_obj(*request, GFP_KERNEL);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	refcount_inc(&src_import->refs);
	refcount_inc(&dst_import->refs);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->requests, request, 14, 15,
				  GFP_KERNEL),
			14);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, src_import, 71, 72,
				  GFP_KERNEL),
			71);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, dst_import, 72, 73,
				  GFP_KERNEL),
			72);

	task.handle_flag = 1;
	task.feature.user_close_fence = 1;
	task.src.yrgb_addr = 71;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 72;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	user.task_ptr = (uintptr_t)task_user;
	user.acquire_fence_fd = acquire_fd;
	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(request_user, &user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_ioctl_request_submit((unsigned long)request_user,
					  session, false);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 3);
	KUNIT_EXPECT_EQ(test, kref_read(&acquire_fence->refcount),
			acquire_base_refs + 1);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	KUNIT_EXPECT_EQ(test, kref_read(&acquire_fence->refcount),
			acquire_base_refs);

	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
}

/* Wait for an asynchronous owner to drop its reference; false on timeout. */
static bool rk_rga_kunit_wait_refs(refcount_t *refs, unsigned int want)
{
	unsigned int i;

	for (i = 0; i < 1000; i++) {
		if (refcount_read(refs) == want)
			return true;
		usleep_range(1000, 2000);
	}

	return refcount_read(refs) == want;
}

static void rk_rga_release_pending_acquire_job_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_session *session;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *release_fence;
	struct file file = {};
	struct rk_rga_hw *hw;
	void __user *task_user;
	unsigned long uncopied;
	int acquire_fd;
	int release_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	file.private_data = session;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_release_file,
					&file);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);

	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	refcount_inc(&src_import->refs);
	refcount_inc(&dst_import->refs);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, src_import, 81, 82,
				  GFP_KERNEL),
			81);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, dst_import, 82, 83,
				  GFP_KERNEL),
			82);

	hw->rga = session->rga;
	hw->type = RK_RGA_HW_RGA3;
	hw->core_mask = BIT(0);
	INIT_LIST_HEAD(&hw->node);
	INIT_LIST_HEAD(&hw->job_queue);
	spin_lock_init(&hw->job_lock);
	mutex_init(&hw->run_lock);
	init_waitqueue_head(&hw->idle);
	refcount_set(&hw->refs, 1);
	list_add_tail(&hw->node, &session->rga->hw_list);

	task.handle_flag = 1;
	task.feature.user_close_fence = 1;
	task.in_fence_fd = acquire_fd;
	task.src.yrgb_addr = 81;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 82;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	task.out_fence_fd = -1;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_ioctl_blit((unsigned long)task_user, session,
				RGA_BLIT_ASYNC);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 3);

	uncopied = copy_from_user(&task, task_user, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	release_fd = task.out_fence_fd;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_track_fd(test, release_fd), 0);

	release_fence = rk_rga_kunit_get_fence(test, release_fd);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), 0);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EFAULT);
	/* The acquire worker drops the job, and its imports, after completion. */
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&src_import->refs, 1));
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&dst_import->refs, 1));
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	list_del_init(&hw->node);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EFAULT);

	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	rk_rga_kunit_release_fd(test, release_fd);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
}

static void rk_rga_last_hw_remove_pending_acquire_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_session *session;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *release_fence;
	struct file file = {};
	struct rk_rga_hw *hw;
	void __user *task_user;
	unsigned long uncopied;
	int acquire_fd;
	int release_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	file.private_data = session;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_release_file,
					&file);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);

	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	refcount_inc(&src_import->refs);
	refcount_inc(&dst_import->refs);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, src_import, 81, 82,
				  GFP_KERNEL),
			81);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->imports, dst_import, 82, 83,
				  GFP_KERNEL),
			82);

	hw->rga = session->rga;
	hw->type = RK_RGA_HW_RGA3;
	hw->core_mask = BIT(0);
	INIT_LIST_HEAD(&hw->node);
	INIT_LIST_HEAD(&hw->job_queue);
	spin_lock_init(&hw->job_lock);
	mutex_init(&hw->run_lock);
	init_waitqueue_head(&hw->idle);
	refcount_set(&hw->refs, 1);
	list_add_tail(&hw->node, &session->rga->hw_list);
	rk_rga_session_link(session);

	task.handle_flag = 1;
	task.feature.user_close_fence = 1;
	task.in_fence_fd = acquire_fd;
	task.src.yrgb_addr = 81;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 82;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	task.out_fence_fd = -1;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_ioctl_blit((unsigned long)task_user, session,
				RGA_BLIT_ASYNC);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 3);

	uncopied = copy_from_user(&task, task_user, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	release_fd = task.out_fence_fd;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_track_fd(test, release_fd), 0);

	release_fence = rk_rga_kunit_get_fence(test, release_fd);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), 0);

	list_del_init(&hw->node);
	rk_rga_abort_incompatible_pending_acquire_jobs(session->rga,
						       -ENODEV);
	KUNIT_EXPECT_GT(test,
			dma_fence_wait_timeout(release_fence, false,
					       msecs_to_jiffies(1000)),
			0L);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);
	/* The acquire worker drops the job, and its imports, after completion. */
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&src_import->refs, 2));
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&dst_import->refs, 2));
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);

	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	rk_rga_kunit_release_fd(test, release_fd);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
}

static void
rk_rga_incompatible_hw_pending_acquire_kunit(struct kunit *test)
{
	struct rk_rga_hw rga3 = {
		.type = RK_RGA_HW_RGA3,
		.core_mask = BIT(0),
	};
	struct rk_rga_session *session;
	struct rk_rga_import *import;
	struct dma_fence *acquire_fence;
	struct dma_fence *release_fence;
	struct rk_rga_job *job;

	INIT_LIST_HEAD(&rga3.node);

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	rga3.rga = session->rga;
	list_add_tail(&rga3.node, &session->rga->hw_list);
	rk_rga_session_link(session);

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	job->tasks = kcalloc(1, sizeof(*job->tasks), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->tasks);
	job->tasks[0] = rk_rga_fill_task(BIT(2));
	job->task_count = 1;
	job->sync_mode = RGA_BLIT_ASYNC;

	import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, import);
	job->imports = kcalloc(1, sizeof(*job->imports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->imports);
	job->imports[0] = import;
	job->import_count = 1;

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	dma_fence_get(acquire_fence);
	job->acquires.fences = kcalloc(1, sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.fences);
	job->acquires.fences[0] = acquire_fence;
	job->acquires.count = 1;

	release_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	dma_fence_get(release_fence);
	job->release_fence = release_fence;

	KUNIT_ASSERT_EQ(test, rk_rga_session_track_job(session, job), 0);
	rk_rga_job_get(job);
	KUNIT_ASSERT_EQ(test, rk_rga_job_arm_acquire_callbacks(job), 0);
	KUNIT_ASSERT_TRUE(test, job->acquires.waiting);
	KUNIT_ASSERT_EQ(test, dma_fence_get_status(release_fence), 0);

	/* An RGA3 remains, but the RGA2/core2-only job cannot use it. */
	rk_rga_abort_incompatible_pending_acquire_jobs(session->rga,
						       -ENODEV);
	flush_work(&job->acquires.work);

	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -ENODEV);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);

	list_del_init(&rga3.node);
	rk_rga_session_unlink(session);
	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
	kfree(session);
}

static void
rk_rga_incompatible_pending_acquire_oom_fallback_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct rk_rga_job *compatible;
	struct rk_rga_job *incompatible;
	struct rga_req compatible_task = rk_rga_fill_task(BIT(2));
	struct rga_req incompatible_task = rk_rga_fill_task(BIT(3));
	struct rk_rga_job *job;
	int ret;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	compatible = kunit_kzalloc(test, sizeof(*compatible), GFP_KERNEL);
	incompatible = kunit_kzalloc(test, sizeof(*incompatible), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test, compatible);
	KUNIT_ASSERT_NOT_NULL(test, incompatible);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	rk_rga_job_init(compatible);
	rk_rga_job_init(incompatible);
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_cancel_work,
					&compatible->acquires.work);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_cancel_work,
					&incompatible->acquires.work);
	KUNIT_ASSERT_EQ(test, ret, 0);

	compatible->tasks = &compatible_task;
	compatible->task_count = 1;
	compatible->import_count = 1;
	compatible->acquires.waiting = true;
	compatible->session = session;
	compatible->rga = session->rga;
	compatible->session_linked = true;

	incompatible->tasks = &incompatible_task;
	incompatible->task_count = 1;
	incompatible->import_count = 1;
	incompatible->acquires.waiting = true;
	incompatible->session = session;
	incompatible->rga = session->rga;
	incompatible->session_linked = true;

	list_add_tail(&compatible->session_node, &session->jobs);
	list_add_tail(&incompatible->session_node, &session->jobs);

	job = rk_rga_session_take_incompatible_pending_acquire_job(
		session, BIT(2), -ENODEV);
	KUNIT_ASSERT_PTR_EQ(test, job, incompatible);
	KUNIT_EXPECT_FALSE(test, incompatible->acquires.waiting);
	KUNIT_EXPECT_EQ(test, incompatible->acquires.result, -ENODEV);
	KUNIT_EXPECT_TRUE(test, compatible->acquires.waiting);
	KUNIT_EXPECT_EQ(test, compatible->acquires.result, 0);
	rk_rga_job_put(job);

	KUNIT_EXPECT_PTR_EQ(
		test,
		rk_rga_session_take_incompatible_pending_acquire_job(
			session, BIT(2), -ENODEV),
		NULL);

	list_del_init(&compatible->session_node);
	list_del_init(&incompatible->session_node);
	kunit_release_action(test, rk_rga_kunit_cancel_work,
			     &compatible->acquires.work);
	kunit_release_action(test, rk_rga_kunit_cancel_work,
			     &incompatible->acquires.work);
	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
}

static void rk_rga_release_queued_job_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct rk_rga_job *job;
	struct dma_fence *release_fence;
	struct file file = {};
	struct rk_rga_hw *hw;
	int ret;

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	file.private_data = session;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_release_file,
					&file);
	KUNIT_ASSERT_EQ(test, ret, 0);
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	KUNIT_ASSERT_EQ(test, rk_rga_session_track_job(session, job), 0);

	release_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	dma_fence_get(release_fence);
	job->release_fence = release_fence;

	mutex_init(&hw->run_lock);
	spin_lock_init(&hw->job_lock);
	init_waitqueue_head(&hw->idle);
	INIT_LIST_HEAD(&hw->node);
	INIT_LIST_HEAD(&hw->job_queue);
	refcount_set(&hw->refs, 2);

	job->current_exec->hw = hw;
	rk_rga_job_get(job);
	job->queued = true;
	list_add_tail(&job->node, &hw->job_queue);
	hw->queued_jobs = 1;

	hw->rga = session->rga;
	list_add_tail(&hw->node, &session->rga->hw_list);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job->queued);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EFAULT);
	KUNIT_EXPECT_PTR_EQ(test, job->session, NULL);
	KUNIT_EXPECT_FALSE(test, job->session_linked);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EFAULT);

	list_del_init(&hw->node);
	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
}

static void rk_rga_request_reconfig_gauss_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	u32 coeffs[3] = { 1, 2, 3 };
	u32 expected_old =
		FIELD_PREP(RK_RGA2_GAUSS_COE0, 1) |
		FIELD_PREP(RK_RGA2_GAUSS_COE1, 2) |
		FIELD_PREP(RK_RGA2_GAUSS_COE2, 3);
	u32 expected_new =
		FIELD_PREP(RK_RGA2_GAUSS_COE0, 4) |
		FIELD_PREP(RK_RGA2_GAUSS_COE1, 5) |
		FIELD_PREP(RK_RGA2_GAUSS_COE2, 6);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 11,
		.acquire_fence_fd = -1,
	};
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct rk_rga_job *job = NULL;
	void __user *task_user;
	void __user *coeff_user;
	unsigned long uncopied;
	int ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	coeff_user = rk_rga_kunit_user_buffer(test, sizeof(coeffs));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, coeff_user);

	task.handle_flag = 1;
	task.src.yrgb_addr = 41;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 42;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xfe;
	task.gauss_config.size = 3;
	task.gauss_config.coe_ptr = (uintptr_t)coeff_user;
	user.task_ptr = (uintptr_t)task_user;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(coeff_user, coeffs, sizeof(coeffs));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	request = kzalloc_obj(*request, GFP_KERNEL);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, request, 11, 12,
				  GFP_KERNEL),
			11);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 41, 42,
				  GFP_KERNEL),
			41);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 42, 43,
				  GFP_KERNEL),
			42);

	ret = rk_rga_request_config(&session, &user, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, request->gauss_coeffs);
	KUNIT_EXPECT_EQ(test, request->gauss_coeffs[0], expected_old);

	coeffs[0] = 4;
	coeffs[1] = 5;
	coeffs[2] = 6;
	uncopied = copy_to_user(coeff_user, coeffs, sizeof(coeffs));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_request_config(&session, &user, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, request->gauss_coeffs);
	KUNIT_EXPECT_EQ(test, request->gauss_coeffs[0], expected_new);

	ret = rk_rga_job_clone_request_locked(request, &job);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, job);
	KUNIT_ASSERT_NOT_NULL(test, job->gauss_coeffs);
	KUNIT_EXPECT_PTR_NE(test, job->gauss_coeffs, request->gauss_coeffs);
	KUNIT_EXPECT_EQ(test, job->gauss_coeffs[0], expected_new);
	rk_rga_job_put(job);

	KUNIT_EXPECT_TRUE(test, rk_rga_request_remove_free(&session, 11));
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 41),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 42),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
}

static void rk_rga_legacy_blit_sync_wait_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_req *user_task;
	struct rk_rga_session session = {};
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct rk_rga_hw *hw;
	struct rk_rga_job *active;
	struct rk_rga_kunit_sync_ioctl *ioctl;
	struct rk_rga_kunit_sync_cleanup *cleanup;
	struct completion job_queued;
	void __user *task_user;
	unsigned long uncopied;
	unsigned long completed;
	unsigned long queued;
	int ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	user_task = kunit_kzalloc(test, sizeof(*user_task), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, user_task);

	task.handle_flag = 1;
	task.src.yrgb_addr = 11;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 12;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	/* Legacy librga leaves an absent acquire fence at zero. */
	task.in_fence_fd = 0;
	task.out_fence_fd = -1;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	ioctl = kunit_kzalloc(test, sizeof(*ioctl), GFP_KERNEL);
	cleanup = kunit_kzalloc(test, sizeof(*cleanup), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	KUNIT_ASSERT_NOT_NULL(test, active);
	KUNIT_ASSERT_NOT_NULL(test, ioctl);
	KUNIT_ASSERT_NOT_NULL(test, cleanup);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 11, 12,
				  GFP_KERNEL),
			11);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 12, 13,
				  GFP_KERNEL),
			12);

	mutex_init(&hw->run_lock);
	spin_lock_init(&hw->job_lock);
	init_waitqueue_head(&hw->idle);
	INIT_LIST_HEAD(&hw->node);
	INIT_LIST_HEAD(&hw->job_queue);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_rga_hw_timeout_work);
	refcount_set(&hw->refs, 1);
	hw->type = RK_RGA_HW_RGA3;
	hw->core_mask = BIT(0);
	rk_rga_job_init(active);
	active->current_exec->generation = 1;
	active->current_exec->state = RK_RGA_TASK_EXEC_SLOTTED;
	hw->active_ref.exec = active->current_exec;
	hw->active_ref.generation = 1;
	hw->rga = session.rga;
	init_completion(&job_queued);
	hw->kunit_job_queued = &job_queued;
	list_add_tail(&hw->node, &session.rga->hw_list);

	ioctl->session = &session;
	ioctl->task_user = task_user;
	ioctl->ret = -EINVAL;
	init_completion(&ioctl->completed);
	INIT_WORK(&ioctl->work, rk_rga_kunit_sync_ioctl_work);
	cleanup->ioctl = ioctl;
	cleanup->session = &session;
	cleanup->hw = hw;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_sync_cleanup,
					cleanup);
	KUNIT_ASSERT_EQ(test, ret, 0);
	schedule_work(&ioctl->work);

	queued = wait_for_completion_timeout(&job_queued,
					      msecs_to_jiffies(1000));

	if (queued) {
		KUNIT_EXPECT_FALSE(test, READ_ONCE(ioctl->done));
		KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
		KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);
		/* The queued job's, plus the dispatcher's until it returns. */
		KUNIT_EXPECT_GE(test, refcount_read(&hw->refs), 2);
		KUNIT_EXPECT_TRUE(test,
			  rk_rga_hw_abort_session_jobs(hw, &session,
						       0, NULL));
	} else {
		unsigned long flags;

		KUNIT_FAIL(test, "sync legacy blit did not queue before returning");
		spin_lock_irqsave(&hw->job_lock, flags);
		hw->removing = true;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_hw_abort_session_jobs(hw, &session, -ETIMEDOUT, NULL);
	}

	completed = wait_for_completion_timeout(&ioctl->completed,
						msecs_to_jiffies(1000));
	KUNIT_EXPECT_GT(test, completed, 0UL);
	if (!completed) {
		unsigned long drain_flags;

		/*
		 * The worker still owns the on-stack session and the queued
		 * completion.  Force it out before the teardown below frees
		 * anything it can reach; blocking here turns a would-be
		 * use-after-free into a plain test failure.
		 */
		spin_lock_irqsave(&hw->job_lock, drain_flags);
		hw->removing = true;
		spin_unlock_irqrestore(&hw->job_lock, drain_flags);
		rk_rga_hw_abort_session_jobs(hw, &session, -ETIMEDOUT, NULL);
		cancel_work_sync(&ioctl->work);
	}
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ioctl->done));
	KUNIT_EXPECT_EQ(test, ioctl->ret, 0L);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	uncopied = copy_from_user(user_task, task_user, sizeof(*user_task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, user_task->handle_flag & 1, 1U);
	KUNIT_EXPECT_EQ(test, user_task->src.yrgb_addr, 11ULL);
	KUNIT_EXPECT_EQ(test, user_task->dst.yrgb_addr, 12ULL);
	KUNIT_EXPECT_EQ(test, user_task->in_fence_fd, 0);
	KUNIT_EXPECT_EQ(test, user_task->out_fence_fd, -1);

	/* Storage is released only once retirement has been proved. */
	memset(&hw->active_ref, 0, sizeof(hw->active_ref));
	active->current_exec->state = RK_RGA_TASK_EXEC_RETIRED;
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(active));
	list_del_init(&hw->node);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 11),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 12),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
	kunit_remove_action(test, rk_rga_kunit_sync_cleanup, cleanup);
}

static void rk_rga_legacy_blit_async_acquire_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_session session = {};
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *release_fence;
	struct dma_fence *fd_fence;
	void __user *task_user;
	unsigned long uncopied;
	unsigned long deadline;
	int acquire_fd;
	int release_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	task.handle_flag = 1;
	task.feature.user_close_fence = 1;
	task.in_fence_fd = acquire_fd;
	task.src.yrgb_addr = 11;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 12;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	task.out_fence_fd = -1;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 11, 12,
				  GFP_KERNEL),
			11);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 12, 13,
				  GFP_KERNEL),
			12);

	ret = rk_rga_ioctl_blit((unsigned long)task_user, &session,
				RGA_BLIT_ASYNC);
	KUNIT_ASSERT_EQ(test, ret, 0L);

	uncopied = copy_from_user(&task, task_user, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	/*
	 * The async reply is the caller's own request with only out_fence_fd
	 * filled in: handle_flag and the handle-shaped addresses come back
	 * exactly as submitted, and no kernel-resolved IOVA is disclosed.
	 */
	KUNIT_EXPECT_EQ(test, task.handle_flag & 1, 1U);
	KUNIT_EXPECT_EQ(test, task.src.yrgb_addr, 11ULL);
	KUNIT_EXPECT_EQ(test, task.dst.yrgb_addr, 12ULL);
	release_fd = task.out_fence_fd;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_track_fd(test, release_fd), 0);

	fd_fence = rk_rga_kunit_get_fence(test, acquire_fd);
	KUNIT_ASSERT_NOT_NULL(test, fd_fence);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, acquire_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);

	release_fence = rk_rga_kunit_get_fence(test, release_fd);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	KUNIT_EXPECT_GT(test,
			dma_fence_wait_timeout(release_fence, false,
					       msecs_to_jiffies(1000)),
			0L);
	/*
	 * The release fence signals before acquire_work unlinks the job from
	 * this on-stack session and drops its import references.  Reuse the
	 * rk_rga_release() drain so the worker can never touch the session
	 * after this function returns, then give its final import puts the
	 * same 1 s budget the fence wait got so the refcount reads below are
	 * deterministic.
	 */
	wait_event(session.job_wait, rk_rga_session_jobs_empty(&session));
	deadline = jiffies + msecs_to_jiffies(1000);
	while ((refcount_read(&src_import->refs) > 1 ||
		refcount_read(&dst_import->refs) > 1) &&
	       time_before(jiffies, deadline))
		usleep_range(50, 200);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);

	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	rk_rga_kunit_release_fd(test, release_fd);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 11),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 12),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
}

static void rk_rga_request_submit_async_acquire_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 7,
		.sync_mode = RGA_BLIT_ASYNC,
	};
	struct rk_rga_session session = {};
	struct rk_rga_request *request;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *release_fence;
	struct dma_fence *fd_fence;
	void __user *task_user;
	void __user *request_user;
	unsigned long uncopied;
	unsigned long deadline;
	int acquire_fd = -1;
	int release_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	request_user = rk_rga_kunit_user_buffer(test, sizeof(user));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, request_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	task.handle_flag = 1;
	task.feature.user_close_fence = 1;
	task.src.yrgb_addr = 11;
	task.src.uv_addr = 0;
	task.src.v_addr = 0;
	task.dst.yrgb_addr = 12;
	task.dst.uv_addr = 0;
	task.dst.v_addr = 0;
	user.task_ptr = (uintptr_t)task_user;
	user.acquire_fence_fd = acquire_fd;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(request_user, &user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));
	request = kzalloc_obj(*request, GFP_KERNEL);
	src_import = rk_rga_kunit_import(test);
	dst_import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, request);
	KUNIT_ASSERT_NOT_NULL(test, src_import);
	KUNIT_ASSERT_NOT_NULL(test, dst_import);
	src_import->iova = 0x10000000;
	src_import->size = (size_t)1920 * 1080 * 4;
	dst_import->iova = 0x20000000;
	dst_import->size = (size_t)1280 * 720 * 4;

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, request, 7, 8,
				  GFP_KERNEL),
			7);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, src_import, 11, 12,
				  GFP_KERNEL),
			11);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, dst_import, 12, 13,
				  GFP_KERNEL),
			12);

	ret = rk_rga_ioctl_request_submit((unsigned long)request_user,
					  &session, true);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, 7), NULL);

	uncopied = copy_from_user(&user, request_user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	release_fd = (int)user.release_fence_fd;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_track_fd(test, release_fd), 0);

	fd_fence = rk_rga_kunit_get_fence(test, acquire_fd);
	KUNIT_ASSERT_NOT_NULL(test, fd_fence);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, acquire_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);

	release_fence = rk_rga_kunit_get_fence(test, release_fd);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	KUNIT_EXPECT_GT(test,
			dma_fence_wait_timeout(release_fence, false,
					       msecs_to_jiffies(1000)),
			0L);
	/*
	 * The release fence signals before acquire_work unlinks the job from
	 * this on-stack session and drops its import references.  Reuse the
	 * rk_rga_release() drain so the worker can never touch the session
	 * after this function returns, then give its final import puts the
	 * same 1 s budget the fence wait got so the refcount reads below are
	 * deterministic.
	 */
	wait_event(session.job_wait, rk_rga_session_jobs_empty(&session));
	deadline = jiffies + msecs_to_jiffies(1000);
	while ((refcount_read(&src_import->refs) > 1 ||
		refcount_read(&dst_import->refs) > 1) &&
	       time_before(jiffies, deadline))
		usleep_range(50, 200);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);

	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	rk_rga_kunit_release_fd(test, release_fd);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 11),
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session.imports, 12),
			    dst_import);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	idr_destroy(&session.requests);
	idr_destroy(&session.imports);
}

static void rk_rga_version_queries_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	const struct rk_rga_hw_match rga3_match = {
		.type = RK_RGA_HW_RGA3,
		.name = "rga3",
		.version_major = 3,
		.version_minor = 0,
		.version_revision = 0x76831,
	};
	const struct rk_rga_hw_match rga2_match = {
		.type = RK_RGA_HW_RGA2,
		.name = "rga2",
		.version_major = 3,
		.version_minor = 2,
		.version_revision = 0x63318,
	};
	struct rk_rga_hw *rga3;
	struct rk_rga_hw *rga2;
	struct rga_hw_versions_t hw_versions = {};
	struct rga_version_t driver_version = {};
	char legacy_version[RGA_VERSION_SIZE] = {};
	char rga2_version[RGA_VERSION_SIZE] = {};
	void __user *legacy_user;
	void __user *rga2_user;
	void __user *hw_user;
	void __user *driver_user;
	unsigned long uncopied;

	legacy_user = rk_rga_kunit_user_buffer(test, sizeof(legacy_version));
	rga2_user = rk_rga_kunit_user_buffer(test, sizeof(rga2_version));
	hw_user = rk_rga_kunit_user_buffer(test, sizeof(hw_versions));
	driver_user = rk_rga_kunit_user_buffer(test, sizeof(driver_version));
	KUNIT_ASSERT_NOT_NULL(test, legacy_user);
	KUNIT_ASSERT_NOT_NULL(test, rga2_user);
	KUNIT_ASSERT_NOT_NULL(test, hw_user);
	KUNIT_ASSERT_NOT_NULL(test, driver_user);

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	rga3 = kunit_kzalloc(test, sizeof(*rga3), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga3);
	rga2 = kunit_kzalloc(test, sizeof(*rga2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga2);
	rga3->type = RK_RGA_HW_RGA3;
	rga3->match = &rga3_match;
	rga3->version.major = 3;
	rga3->version.minor = 0;
	rga3->version.revision = 0x76831;
	rga3->rga = rga;
	rga2->type = RK_RGA_HW_RGA2;
	rga2->match = &rga2_match;
	rga2->version.major = 3;
	rga2->version.minor = 2;
	rga2->version.revision = 0x63318;
	rga2->rga = rga;
	INIT_LIST_HEAD(&rga3->node);
	INIT_LIST_HEAD(&rga2->node);
	list_add_tail(&rga3->node, &rga->hw_list);
	list_add_tail(&rga2->node, &rga->hw_list);
	rk_rga_refresh_hw_versions(rga);

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_get_version(rga,
						 (unsigned long)legacy_user),
			0L);
	uncopied = copy_from_user(legacy_version, legacy_user,
				  sizeof(legacy_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_STREQ(test, legacy_version, "3.00");

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_get_rga2_version(
				rga, (unsigned long)rga2_user),
			1L);
	uncopied = copy_from_user(rga2_version, rga2_user,
				  sizeof(rga2_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_STREQ(test, rga2_version, "3.2.63318");

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_get_hw_versions(rga,
						    (unsigned long)hw_user),
			1L);
	uncopied = copy_from_user(&hw_versions, hw_user, sizeof(hw_versions));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, hw_versions.size, 2U);
	KUNIT_EXPECT_STREQ(test, hw_versions.version[0].str, "3.0.76831");
	KUNIT_EXPECT_STREQ(test, hw_versions.version[1].str, "3.2.63318");

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_get_driver_version((unsigned long)driver_user),
			1L);
	uncopied = copy_from_user(&driver_version, driver_user,
				  sizeof(driver_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, driver_version.major, 1U);
	KUNIT_EXPECT_EQ(test, driver_version.minor, 3U);
	KUNIT_EXPECT_EQ(test, driver_version.revision, 11U);
	KUNIT_EXPECT_STREQ(test, driver_version.str, DRIVER_VERSION);

	strscpy(rga2_version, "unchanged", sizeof(rga2_version));
	uncopied = copy_to_user(rga2_user, rga2_version,
				sizeof(rga2_version));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	list_del_init(&rga2->node);
	rk_rga_refresh_hw_versions(rga);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_get_rga2_version(
				rga, (unsigned long)rga2_user),
			-EFAULT);
	memset(rga2_version, 0, sizeof(rga2_version));
	uncopied = copy_from_user(rga2_version, rga2_user,
				  sizeof(rga2_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_STREQ(test, rga2_version, "unchanged");

	list_del_init(&rga3->node);
	rk_rga_refresh_hw_versions(rga);
}

static void rk_rga_legacy_noop_ioctls_kunit(struct kunit *test)
{
	static const unsigned int cmds[] = {
		RGA_CACHE_FLUSH,
		RGA_FLUSH,
		RGA2_FLUSH,
		RGA_GET_RESULT,
		RGA2_GET_RESULT,
	};
	struct rk_rga_session session = {};
	struct file file = {
		.private_data = &session,
	};
	int base_count;
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));
	base_count = atomic_read(&session.rga->ioctl_count);

	for (i = 0; i < ARRAY_SIZE(cmds); i++) {
		KUNIT_EXPECT_EQ(test, rk_rga_ioctl(&file, cmds[i], 0), 0L);
		KUNIT_EXPECT_EQ(test, atomic_read(&session.rga->ioctl_count),
				base_count + (int)i + 1);
	}

	file.private_data = NULL;
	KUNIT_EXPECT_EQ(test, rk_rga_ioctl(&file, RGA_FLUSH, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&session.rga->ioctl_count),
			base_count + (int)ARRAY_SIZE(cmds));
	idr_destroy(&session.imports);
	idr_destroy(&session.requests);
}

static void rk_rga_import_buffer_size_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	struct rga_external_buffer buffer = {
		.type = RGA_VIRTUAL_ADDRESS,
		.memory = 0x100000,
		.memory_parm = {
			.size = 4096,
		},
	};
	unsigned long pin_limit;
	size_t size = 0;

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	pin_limit = rk_rga_userptr_pin_limit_pages();
	KUNIT_ASSERT_GT(test, pin_limit, 0UL);
	atomic_long_set(&rga->pinned_userptr_pages, pin_limit - 1);
	KUNIT_EXPECT_TRUE(test, rk_rga_charge_userptr_pages(rga, 1));
	KUNIT_EXPECT_FALSE(test, rk_rga_charge_userptr_pages(rga, 1));
	rk_rga_uncharge_userptr_pages(rga, 1);
	KUNIT_EXPECT_EQ(test,
			atomic_long_read(&rga->pinned_userptr_pages),
			(long)pin_limit - 1);
	if (pin_limit < LONG_MAX) {
		atomic_long_set(&rga->pinned_userptr_pages, pin_limit + 1);
		KUNIT_EXPECT_FALSE(test, rk_rga_charge_userptr_pages(rga, 1));
	}
	atomic_long_set(&rga->pinned_userptr_pages, 0);
	KUNIT_EXPECT_FALSE(test, rk_rga_charge_userptr_pages(rga, 0));

	KUNIT_EXPECT_EQ(test, rk_rga_import_buffer_size(&buffer, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (size_t)4096);

	buffer.memory_parm = (struct rga_memory_parm) {
		.width = 64,
		.height = 32,
		.format = RK_RGA_FORMAT_RGBA_8888,
	};
	size = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_import_buffer_size(&buffer, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (size_t)(64 * 32 * 4));

	buffer.memory_parm.format = RK_RGA_FORMAT_YCBCR_420_SP;
	size = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_import_buffer_size(&buffer, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (size_t)(64 * 32 * 3 / 2));

	buffer.memory_parm.width = 6;
	buffer.memory_parm.height = 5;
	buffer.memory_parm.format = RK_RGA_FORMAT_BPP4;
	size = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_import_buffer_size(&buffer, &size), 0);
	KUNIT_EXPECT_EQ(test, size, (size_t)(ALIGN(6U >> 1, 4) * 5));

	buffer.type = RGA_PHYSICAL_ADDRESS;
	buffer.memory_parm.size = 4096;
	KUNIT_EXPECT_EQ(test, rk_rga_import_one(NULL, &buffer, NULL),
			-EOPNOTSUPP);
}

static void rk_rga_iova_span_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_rga_check_iova_span(0, 1, "test", false), 0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span(U32_MAX, 1, "test", false), 0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span(0, 0, "test", false), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span(U32_MAX, 2, "test", false),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span((dma_addr_t)U32_MAX + 1, 1,
					       "test", false),
			-EOVERFLOW);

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

static void rk_rga2_mmu_sgt_kunit(struct kunit *test)
{
	struct scatterlist sgl[2];
	struct sg_table sgt = {
		.sgl = sgl,
		.nents = ARRAY_SIZE(sgl),
		.orig_nents = ARRAY_SIZE(sgl),
	};
	dma_addr_t iova;
	u32 page_table[3] = {};
	u32 page_count = 0;
	u32 head_offset = 0;

	KUNIT_EXPECT_EQ(test,
			rk_rga_hw_min_dma_align_mask(RK_RGA_HW_RGA2),
			(unsigned int)PAGE_SIZE - 1);
	KUNIT_EXPECT_EQ(test,
			rk_rga_hw_min_dma_align_mask(RK_RGA_HW_RGA3), 0U);

	sg_init_table(sgl, ARRAY_SIZE(sgl));
	sg_dma_address(&sgl[0]) = 0x1003;
	sg_dma_len(&sgl[0]) = PAGE_SIZE - 3;
	sg_dma_address(&sgl[1]) = 0x9000;
	sg_dma_len(&sgl[1]) = PAGE_SIZE;
	KUNIT_ASSERT_EQ(test,
			rk_rga2_mmu_append_sgt(&sgt, 0,
					       2 * PAGE_SIZE - 3,
					       page_table,
					       ARRAY_SIZE(page_table),
					       &page_count, &head_offset),
			0);
	KUNIT_EXPECT_EQ(test, head_offset, 3U);
	KUNIT_EXPECT_EQ(test, page_count, 2U);
	KUNIT_EXPECT_EQ(test, page_table[0], 0x1000U);
	KUNIT_EXPECT_EQ(test, page_table[1], 0x9000U);

	/* Multiple adjacent DMA entries remain one direct-address span. */
	sg_dma_address(&sgl[0]) = 0x1000;
	sg_dma_len(&sgl[0]) = PAGE_SIZE;
	sg_dma_address(&sgl[1]) = 0x2000;
	sg_dma_len(&sgl[1]) = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_dma_sgt(&sgt, "test", 2 * PAGE_SIZE,
					     &iova, false),
			0);
	KUNIT_EXPECT_EQ(test, iova, (dma_addr_t)0x1000);

	/* A real gap is representable only at an RGA2 page boundary. */
	sg_dma_address(&sgl[0]) = 0x1003;
	sg_dma_len(&sgl[0]) = 100;
	sg_dma_address(&sgl[1]) = 0x2000;
	sg_dma_len(&sgl[1]) = 100;
	page_count = 0;
	KUNIT_EXPECT_EQ(test,
			rk_rga2_mmu_append_sgt(&sgt, 0, 200, page_table,
					       ARRAY_SIZE(page_table),
					       &page_count, &head_offset),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_dma_sgt(&sgt, "test", 200, &iova, false),
			-EOPNOTSUPP);

	sgt.nents = 1;
	sgt.orig_nents = 1;
	sg_init_table(sgl, 1);
	sg_dma_address(&sgl[0]) = (dma_addr_t)U32_MAX + 1;
	sg_dma_len(&sgl[0]) = PAGE_SIZE;
	page_count = 0;
	KUNIT_EXPECT_EQ(test,
			rk_rga2_mmu_append_sgt(&sgt, 0, PAGE_SIZE, page_table,
					       ARRAY_SIZE(page_table),
					       &page_count, &head_offset),
			-EOPNOTSUPP);
}

static void rk_rga2_mmu_plane_layout_kunit(struct kunit *test)
{
	struct scatterlist y_sg;
	struct scatterlist uv_sg;
	struct sg_table y_sgt = {
		.sgl = &y_sg,
		.nents = 1,
		.orig_nents = 1,
	};
	struct sg_table uv_sgt = {
		.sgl = &uv_sg,
		.nents = 1,
		.orig_nents = 1,
	};
	struct rk_rga_import y = { .size = PAGE_SIZE };
	struct rk_rga_import uv = { .size = PAGE_SIZE / 2 };
	struct rk_rga_hw *hw;
	struct rk_rga_job_mapping mappings[] = {
		{ .import = &y, .sgt = &y_sgt },
		{ .import = &uv, .sgt = &uv_sgt },
	};
	struct rk_rga_job *job;
	struct rk_rga_img_imports imports = {
		.yrgb = &y,
		.uv = &uv,
	};
	struct rk_rga_img_layout layout = {
		.yrgb_size = PAGE_SIZE,
		.uv_size = PAGE_SIZE / 2,
		.total_size = PAGE_SIZE + PAGE_SIZE / 2,
	};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.rd_mode = RK_RGA_RASTER_MODE,
	};
	u32 page_table[3] = {};
	u32 page_count = 0;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	hw->type = RK_RGA_HW_RGA2;
	mappings[0].hw = hw;
	mappings[1].hw = hw;
	job->exec_storage.mappings = mappings;
	job->exec_storage.mapping_count = ARRAY_SIZE(mappings);

	sg_init_table(&y_sg, 1);
	sg_dma_address(&y_sg) = 0x1003;
	sg_dma_len(&y_sg) = PAGE_SIZE;
	sg_init_table(&uv_sg, 1);
	sg_dma_address(&uv_sg) = 0x8005;
	sg_dma_len(&uv_sg) = PAGE_SIZE / 2;

	KUNIT_ASSERT_EQ(test,
			rk_rga2_mmu_fill_img(job, &img, &imports, &layout,
					     hw, page_table,
					     ARRAY_SIZE(page_table),
					     &page_count),
			0);
	KUNIT_EXPECT_EQ(test, page_count, 3U);
	KUNIT_EXPECT_EQ(test, page_table[0], 0x1000U);
	KUNIT_EXPECT_EQ(test, page_table[1], 0x2000U);
	KUNIT_EXPECT_EQ(test, page_table[2], 0x8000U);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)3);
	KUNIT_EXPECT_EQ(test, img.uv_addr, (__u64)(2 * PAGE_SIZE + 5));
	KUNIT_EXPECT_EQ(test, img.v_addr, (__u64)0);
}

static void rk_rga2_mmu_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = {};
	struct rga_req task = {
		.alpha_rop_flag = BIT(0),
	};
	struct rk_rga2_mmu_table tables[RK_RGA2_MMU_CHANNEL_COUNT] = {
		[RK_RGA2_MMU_SRC0] = {
			.vaddr = (void *)1,
			.dma = 0x10000,
		},
		[RK_RGA2_MMU_DST] = {
			.vaddr = (void *)1,
			.dma = 0x20000,
		},
	};
	struct rk_rga_task_plan *plan;
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.exec_storage.rga2_mmu = tables,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	/* The emitter reads the alpha routing from the published plan. */
	plan = kunit_kzalloc(test, sizeof(*plan), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, plan);
	plan->hw_type = RK_RGA_HW_RGA2;
	plan->alpha_rop_flag = task.alpha_rop_flag;
	job.exec_storage.plan = plan;

	rk_rga2_emit_mmu(&job);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_CTRL1_OFFSET / 4],
			BIT(0) | BIT(4) | BIT(8));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_SRC_BASE_OFFSET / 4],
			0x1000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_SRC1_BASE_OFFSET / 4],
			0x2000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_DST_BASE_OFFSET / 4],
			0x2000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_ELS_BASE_OFFSET / 4], 0U);
}

static void rk_rga_clock_count_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_rga_validate_clock_count(-EPROBE_DEFER),
			-EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, rk_rga_validate_clock_count(0), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga_validate_clock_count(3), 3);
}

static void rk_rga_mmio_size_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA2_MIN_REG_SIZE,
						  RK_RGA2_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA2_MIN_REG_SIZE,
						  RK_RGA2_MIN_REG_SIZE),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA3_MIN_REG_SIZE,
						  RK_RGA3_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA3_MIN_REG_SIZE,
						  RK_RGA3_MIN_REG_SIZE),
			0);
}

static void rk_rga_hw_version_kunit(struct kunit *test)
{
	const struct rk_rga_hw_match rga2_match = {
		.type = RK_RGA_HW_RGA2,
		.version_major = 3,
		.version_minor = 2,
		.version_revision = 0x63318,
	};
	const struct rk_rga_hw_match rga3_match = {
		.type = RK_RGA_HW_RGA3,
		.version_major = 3,
		.version_minor = 0,
		.version_revision = 0x76831,
	};
	struct rga_version_t version = {};

	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga2_match, 0x03263318,
						   &version),
			0);
	KUNIT_EXPECT_STREQ(test, version.str, "3.2.63318");
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga3_match, 0x30076831,
						   &version),
			0);
	KUNIT_EXPECT_STREQ(test, version.str, "3.0.76831");

	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga2_match, 0x03363318,
						   &version),
			-ENODEV);
	KUNIT_EXPECT_STREQ(test, version.str, "3.3.63318");
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga3_match, 0x30176831,
						   &version),
			-ENODEV);
	KUNIT_EXPECT_STREQ(test, version.str, "3.1.76831");
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga2_match, 0, &version),
			-ENODEV);
}

static void rk_rga_import_dmabuf_fd_kunit(struct kunit *test)
{
	struct rga_external_buffer buffer = {};
	int fd = -1;

	KUNIT_EXPECT_EQ(test, rk_rga_import_dmabuf_fd(&buffer, &fd), 0);
	KUNIT_EXPECT_EQ(test, fd, 0);

	buffer.memory = INT_MAX;
	fd = -1;
	KUNIT_EXPECT_EQ(test, rk_rga_import_dmabuf_fd(&buffer, &fd), 0);
	KUNIT_EXPECT_EQ(test, fd, INT_MAX);

	buffer.memory = (u64)INT_MAX + 1;
	fd = -1;
	KUNIT_EXPECT_EQ(test, rk_rga_import_dmabuf_fd(&buffer, &fd), -EINVAL);
	KUNIT_EXPECT_EQ(test, fd, -1);

	buffer.memory = U64_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_import_dmabuf_fd(&buffer, &fd), -EINVAL);
	KUNIT_EXPECT_EQ(test, fd, -1);
}

static void rk_rga_import_buffer_ioctl_errors_kunit(struct kunit *test)
{
	struct rga_external_buffer buffer = {
		.type = RGA_PHYSICAL_ADDRESS,
		.memory = 0x100000,
		.memory_parm = {
			.size = 4096,
		},
	};
	struct rga_buffer_pool pool = {
		.size = 1,
	};
	struct rk_rga_session session = {};
	void __user *pool_user;
	void __user *buffer_user;
	unsigned long uncopied;

	pool_user = rk_rga_kunit_user_buffer(test, sizeof(pool));
	buffer_user = rk_rga_kunit_user_buffer(test, sizeof(buffer));
	KUNIT_ASSERT_NOT_NULL(test, pool_user);
	KUNIT_ASSERT_NOT_NULL(test, buffer_user);

	pool.buffers_ptr = (uintptr_t)buffer_user;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(buffer_user, &buffer, sizeof(buffer));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	mutex_init(&session.lock);
	idr_init(&session.imports);

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer((unsigned long)pool_user,
						   &session),
			-EOPNOTSUPP);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.imports, 1), NULL);

	buffer.type = RGA_DMA_BUFFER;
	buffer.memory = (u64)INT_MAX + 1;
	uncopied = copy_to_user(buffer_user, &buffer, sizeof(buffer));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer((unsigned long)pool_user,
						   &session),
			-EINVAL);
	KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.imports));

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer(TASK_SIZE, &session),
			-EFAULT);

	pool.size = RGA_BUFFER_POOL_SIZE_MAX + 1;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer((unsigned long)pool_user,
						   &session),
			-EFBIG);

	pool.size = 1;
	pool.buffers_ptr = 0;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer((unsigned long)pool_user,
						   &session),
			-EFAULT);

	pool.buffers_ptr = TASK_SIZE;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer((unsigned long)pool_user,
						   &session),
			-EFAULT);

	idr_destroy(&session.imports);
}

static struct rk_rga_import *rk_rga_kunit_import(struct kunit *test)
{
	struct rk_rga_import *import;
	struct rk_rga_service *rga;

	rga = rk_rga_kunit_alloc_service(test);
	if (!rga)
		return NULL;
	import = kzalloc_obj(*import, GFP_KERNEL);
	if (!import) {
		KUNIT_FAIL(test, "failed to allocate fake import");
		return NULL;
	}
	rk_rga_import_init(import, rga, RK_RGA_IMPORT_USERPTR);
	import->pages = kcalloc(1, sizeof(*import->pages), GFP_KERNEL);
	import->userptr_extents =
		kcalloc(1, sizeof(*import->userptr_extents), GFP_KERNEL);
	if (!import->pages || !import->userptr_extents) {
		kfree(import->userptr_extents);
		kfree(import->pages);
		kfree(import);
		KUNIT_FAIL(test, "failed to allocate fake import backing");
		return NULL;
	}

	import->pages[0] = (struct page *)import;
	import->userptr_extents[0].page = import->pages[0];
	import->userptr_extents[0].length = 1;
	import->page_count = 1;
	import->userptr_extent_count = 1;
	return import;
}

static void rk_rga_release_buffer_ioctl_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	struct rga_external_buffer buffers[2] = {
		{ .handle = 11 },
		{ .handle = 12 },
	};
	struct rga_buffer_pool pool = {
		.size = ARRAY_SIZE(buffers),
	};
	struct rk_rga_session session = {};
	struct rk_rga_import *import_a;
	struct rk_rga_import *import_b;
	void __user *pool_user;
	void __user *buffers_user;
	unsigned long uncopied;

	pool_user = rk_rga_kunit_user_buffer(test, sizeof(pool));
	buffers_user = rk_rga_kunit_user_buffer(test, sizeof(buffers));
	KUNIT_ASSERT_NOT_NULL(test, pool_user);
	KUNIT_ASSERT_NOT_NULL(test, buffers_user);

	pool.buffers_ptr = (uintptr_t)buffers_user;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(buffers_user, buffers, sizeof(buffers));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	mutex_init(&session.lock);
	idr_init(&session.imports);
	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	session.rga = rga;
	import_a = rk_rga_kunit_import(test);
	import_b = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, import_a);
	KUNIT_ASSERT_NOT_NULL(test, import_b);
	import_a->rga = rga;
	import_b->rga = rga;
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, import_a, 11, 12,
				  GFP_KERNEL),
			11);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, import_b, 12, 13,
				  GFP_KERNEL),
			12);
	import_a->counted = true;
	import_b->counted = true;
	atomic_set(&rga->import_count, 2);

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_release_buffer((unsigned long)pool_user,
						    &session),
			0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.imports, 11), NULL);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.imports, 12), NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->import_count), 0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_release_buffer((unsigned long)pool_user,
						    &session),
			-EINVAL);

	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_release_buffer(TASK_SIZE, &session),
			-EFAULT);

	pool.size = RGA_BUFFER_POOL_SIZE_MAX + 1;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_release_buffer((unsigned long)pool_user,
						    &session),
			-EFBIG);

	pool.size = 1;
	pool.buffers_ptr = 0;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_release_buffer((unsigned long)pool_user,
						    &session),
			-EFAULT);

	idr_destroy(&session.imports);
}

static void rk_rga_buffer_pool_zero_count_kunit(struct kunit *test)
{
	struct rga_external_buffer buffer = {};
	struct rga_buffer_pool pool = {};
	struct rk_rga_session session = {};
	void __user *pool_user;
	void __user *buffer_user;
	unsigned long uncopied;

	pool_user = rk_rga_kunit_user_buffer(test, sizeof(pool));
	buffer_user = rk_rga_kunit_user_buffer(test, sizeof(buffer));
	KUNIT_ASSERT_NOT_NULL(test, pool_user);
	KUNIT_ASSERT_NOT_NULL(test, buffer_user);

	mutex_init(&session.lock);
	idr_init(&session.imports);

	pool.size = 0;
	pool.buffers_ptr = (uintptr_t)buffer_user;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer((unsigned long)pool_user,
						   &session),
			0L);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_release_buffer((unsigned long)pool_user,
						    &session),
			0L);
	KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.imports));

	pool.buffers_ptr = 0;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_import_buffer((unsigned long)pool_user,
						   &session),
			-EFAULT);
	KUNIT_EXPECT_EQ(test,
			rk_rga_ioctl_release_buffer((unsigned long)pool_user,
						    &session),
			-EFAULT);
	KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.imports));

	idr_destroy(&session.imports);
}

static void rk_rga_acquire_fd_ownership_kunit(struct kunit *test)
{
	struct rk_rga_acquire_fd fds[2] = {};
	u32 count = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_record_acquire_fd(fds, &count,
						      ARRAY_SIZE(fds), 5, true),
			0);
	KUNIT_EXPECT_EQ(test, count, 1U);
	KUNIT_EXPECT_EQ(test, fds[0].fd, 5);
	KUNIT_EXPECT_TRUE(test, fds[0].kernel_close);

	KUNIT_EXPECT_TRUE(test, rk_rga_update_acquire_fd(fds, count, 5,
							 false));
	KUNIT_EXPECT_FALSE(test, fds[0].kernel_close);

	KUNIT_EXPECT_TRUE(test, rk_rga_update_acquire_fd(fds, count, 5,
							 true));
	KUNIT_EXPECT_FALSE(test, fds[0].kernel_close);
	KUNIT_EXPECT_FALSE(test, rk_rga_update_acquire_fd(fds, count, 7,
							  true));

	KUNIT_EXPECT_EQ(test, rk_rga_record_acquire_fd(fds, &count,
						      ARRAY_SIZE(fds), 6, true),
			0);
	KUNIT_EXPECT_EQ(test, count, 2U);
	KUNIT_EXPECT_EQ(test, rk_rga_record_acquire_fd(fds, &count,
						      ARRAY_SIZE(fds), 7, true),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test, count, 2U);
}

static void rk_rga_acquire_fence_status_kunit(struct kunit *test)
{
	struct dma_fence *fences[2];
	struct dma_fence *err_fence;
	struct rk_rga_job job = {
		.acquires = {
			.fences = fences,
			.count = ARRAY_SIZE(fences),
		},
	};
	bool pending = false;

	fences[0] = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fences[0]);
	fences[1] = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fences[1]);

	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(&job, &pending), 0);
	KUNIT_EXPECT_TRUE(test, pending);

	rk_rga_fence_signal(fences[0], 0);
	pending = false;
	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(&job, &pending), 0);
	KUNIT_EXPECT_TRUE(test, pending);

	rk_rga_fence_signal(fences[1], 0);
	pending = false;
	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(&job, &pending), 0);
	KUNIT_EXPECT_FALSE(test, pending);

	kunit_release_action(test, rk_rga_kunit_fence_put, fences[0]);
	kunit_release_action(test, rk_rga_kunit_fence_put, fences[1]);

	err_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, err_fence);
	rk_rga_fence_signal(err_fence, -EIO);
	job.acquires.fences = &err_fence;
	job.acquires.count = 1;
	pending = false;

	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(&job, &pending),
			-EIO);
	KUNIT_EXPECT_FALSE(test, pending);

	kunit_release_action(test, rk_rga_kunit_fence_put, err_fence);
}

static void rk_rga_acquire_callbacks_result_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	int ret;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	job->acquires.fences = kcalloc(2, sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	if (!job->acquires.fences) {
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate acquire fence array");
		return;
	}
	job->acquires.count = 2;

	job->acquires.fences[0] = rk_rga_kunit_alloc_fence(test);
	if (!job->acquires.fences[0]) {
		kfree(job->acquires.fences);
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate ready fence");
		return;
	}
	job->acquires.fences[1] = rk_rga_kunit_alloc_fence(test);
	if (!job->acquires.fences[1]) {
		kfree(job->acquires.fences);
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate pending fence");
		return;
	}
	kunit_remove_action(test, rk_rga_kunit_fence_put,
			    job->acquires.fences[0]);
	kunit_remove_action(test, rk_rga_kunit_fence_put,
			    job->acquires.fences[1]);

	rk_rga_fence_signal(job->acquires.fences[0], 0);
	rk_rga_job_get(job);
	ret = rk_rga_job_arm_acquire_callbacks(job);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret) {
		rk_rga_job_put(job);
		rk_rga_job_put(job);
		return;
	}

	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 1);
	KUNIT_EXPECT_TRUE(test, job->acquires.waiting);
	KUNIT_EXPECT_FALSE(test, job->done);

	rk_rga_fence_signal(job->acquires.fences[1], -EIO);
	flush_work(&job->acquires.work);

	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_FALSE(test, job->acquires.waiting);
	KUNIT_EXPECT_TRUE(test, job->done);

	rk_rga_job_put(job);
}

static void rk_rga_acquire_abort_during_arming_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	struct dma_fence *fences[2];
	int ret;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	job->acquires.fences = kcalloc(2, sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.fences);
	job->acquires.waiters = kcalloc(2, sizeof(*job->acquires.waiters),
				       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.waiters);
	job->acquires.count = 2;
	for (u32 i = 0; i < ARRAY_SIZE(fences); i++) {
		fences[i] = rk_rga_kunit_alloc_fence(test);
		KUNIT_ASSERT_NOT_NULL(test, fences[i]);
		job->acquires.fences[i] = fences[i];
		kunit_remove_action(test, rk_rga_kunit_fence_put, fences[i]);
	}

	atomic_set(&job->acquires.pending_count, 1);
	atomic_set(&job->acquires.work_queued, 0);
	WRITE_ONCE(job->acquires.result, 0);
	rk_rga_job_get(job);

	/*
	 * An early callback can retire while the next waiter is still uninitialized,
	 * but the sentinel prevents work from being queued and waiting_acquire is
	 * not visible to abort paths yet.
	 */
	atomic_inc(&job->acquires.pending_count);
	job->acquires.waiters[0].set = &job->acquires;
	ret = dma_fence_add_callback(fences[0],
				     &job->acquires.waiters[0].cb,
				     rk_rga_job_acquire_cb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rk_rga_fence_signal(fences[0], 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 1);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[0].set, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 0);
	KUNIT_EXPECT_FALSE(test, job->acquires.waiting);
	KUNIT_EXPECT_FALSE(test, job->done);

	atomic_inc(&job->acquires.pending_count);
	job->acquires.waiters[1].set = &job->acquires;
	ret = dma_fence_add_callback(fences[1],
				     &job->acquires.waiters[1].cb,
				     rk_rga_job_acquire_cb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rk_rga_job_publish_armed_acquire_callbacks(job);
	KUNIT_EXPECT_TRUE(test, job->acquires.waiting);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 0);

	/* Once published, every visible waiter has a valid registered callback. */
	rk_rga_job_abort_pending_acquire(job, -ECANCELED);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[1].set, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 1);
	flush_work(&job->acquires.work);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_fence_signal(fences[1], 0);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	rk_rga_job_put(job);
}

enum rk_rga_kunit_race_op {
	RK_RGA_KUNIT_RACE_SIGNAL,
	RK_RGA_KUNIT_RACE_ABORT,
};

struct rk_rga_kunit_race_thread {
	struct completion *start;
	struct completion done;
	struct rk_rga_job *job;
	struct dma_fence *fence;
	enum rk_rga_kunit_race_op op;
};

static int rk_rga_kunit_race_thread(void *data)
{
	struct rk_rga_kunit_race_thread *thread = data;

	wait_for_completion(thread->start);
	if (!kthread_should_stop()) {
		if (thread->op == RK_RGA_KUNIT_RACE_SIGNAL)
			rk_rga_fence_signal(thread->fence, 0);
		else
			rk_rga_job_abort_pending_acquire(thread->job,
							 -ECANCELED);
	}
	complete(&thread->done);

	/* The test always calls kthread_stop(), so stay until it does. */
	set_current_state(TASK_INTERRUPTIBLE);
	while (!kthread_should_stop()) {
		schedule();
		set_current_state(TASK_INTERRUPTIBLE);
	}
	__set_current_state(TASK_RUNNING);

	return 0;
}

/*
 * When a cancel decrements the last pending acquire callback, that cancel owns
 * the zero-crossing and must be the party that queues the acquire work.
 */
static void rk_rga_acquire_abort_queues_last_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	struct dma_fence *fences[2];
	struct rk_rga_kunit_race_thread signal_thread;
	struct rk_rga_kunit_race_thread abort_thread;
	struct task_struct *signal_task;
	struct task_struct *abort_task;
	struct completion start;
	int ret;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	job->acquires.fences = kcalloc(ARRAY_SIZE(fences),
				      sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.fences);
	job->acquires.waiters = kcalloc(ARRAY_SIZE(fences),
				       sizeof(*job->acquires.waiters),
				       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.waiters);
	job->acquires.count = ARRAY_SIZE(fences);
	for (u32 i = 0; i < ARRAY_SIZE(fences); i++) {
		fences[i] = rk_rga_kunit_alloc_fence(test);
		KUNIT_ASSERT_NOT_NULL(test, fences[i]);
		job->acquires.fences[i] = fences[i];
		kunit_remove_action(test, rk_rga_kunit_fence_put, fences[i]);
	}

	/* Two callbacks race, with the arming bias already dropped. */
	atomic_set(&job->acquires.pending_count, ARRAY_SIZE(fences));
	atomic_set(&job->acquires.work_queued, 0);
	WRITE_ONCE(job->acquires.result, 0);
	WRITE_ONCE(job->acquires.waiting, true);
	rk_rga_job_get(job);
	for (u32 i = 0; i < ARRAY_SIZE(fences); i++) {
		job->acquires.waiters[i].set = &job->acquires;
		ret = dma_fence_add_callback(fences[i],
					     &job->acquires.waiters[i].cb,
					     rk_rga_job_acquire_cb);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	init_completion(&start);
	signal_thread = (struct rk_rga_kunit_race_thread) {
		.start = &start,
		.job = job,
		.fence = fences[0],
		.op = RK_RGA_KUNIT_RACE_SIGNAL,
	};
	abort_thread = (struct rk_rga_kunit_race_thread) {
		.start = &start,
		.job = job,
		.op = RK_RGA_KUNIT_RACE_ABORT,
	};
	init_completion(&signal_thread.done);
	init_completion(&abort_thread.done);
	signal_task = kthread_run(rk_rga_kunit_race_thread, &signal_thread,
				  "rga-kunit-signal");
	if (IS_ERR(signal_task)) {
		rk_rga_job_abort_pending_acquire(job, -ECANCELED);
		flush_work(&job->acquires.work);
		rk_rga_job_put(job);
		KUNIT_FAIL_AND_ABORT(test, "failed to start signal thread");
	}
	abort_task = kthread_run(rk_rga_kunit_race_thread, &abort_thread,
				 "rga-kunit-abort");
	if (IS_ERR(abort_task)) {
		complete_all(&start);
		kthread_stop(signal_task);
		rk_rga_job_abort_pending_acquire(job, -ECANCELED);
		flush_work(&job->acquires.work);
		rk_rga_job_put(job);
		KUNIT_FAIL_AND_ABORT(test, "failed to start abort thread");
	}
	complete_all(&start);
	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&signal_thread.done,
						    msecs_to_jiffies(1000)),
			0UL);
	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&abort_thread.done,
						    msecs_to_jiffies(1000)),
			0UL);
	kthread_stop(signal_task);
	kthread_stop(abort_task);

	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 1);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[0].set, NULL);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[1].set, NULL);

	flush_work(&job->acquires.work);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_fence_signal(fences[1], 0);
	rk_rga_job_put(job);
}

/*
 * 10-bit semi-planar Y/UV plane sizes are byte-literal: incompact rows carry
 * 16-bit containers (2 bytes/pixel), compact rows pack 10 bits/pixel. A
 * 1 byte/pixel Y size would drop the UV plane inside the Y plane.
 */
static void rk_rga_layout_yuv10_kunit(struct kunit *test)
{
	struct rga_img_info_t img = {};
	struct rk_rga_img_layout layout;
	size_t pixels = (size_t)64 * 64;

	/*
	 * RASTER 10-bit vir_w is the byte stride (legacy BSP ABI): the
	 * layout reports it literally regardless of compact_mode.
	 */
	img.vir_w = 128; /* 64 incompact pixels = 128 bytes */
	img.vir_h = 64;

	img.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	img.compact_mode = RK_RGA_10BIT_INCOMPACT;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)128);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)128);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, pixels * 2);
	KUNIT_EXPECT_EQ(test, layout.uv_size, pixels);
	KUNIT_EXPECT_EQ(test, layout.total_size, pixels * 3);

	img.vir_w = 80; /* 64 compact pixels = 80 bytes */
	img.compact_mode = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, pixels * 10 / 8);
	KUNIT_EXPECT_EQ(test, layout.uv_size, pixels * 10 / 8 / 2);

	img.vir_w = 128;
	img.format = RK_RGA_FORMAT_YCBCR_422_SP_10B;
	img.compact_mode = RK_RGA_10BIT_INCOMPACT;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, pixels * 2);
	/* 422 chroma plane is byte-for-byte the size of the Y plane. */
	KUNIT_EXPECT_EQ(test, layout.uv_size, pixels * 2);
	KUNIT_EXPECT_EQ(test, layout.v_size, (size_t)0);

	/*
	 * TILE 10-bit vir_w is a byte stride too: the BSP derives the TILE
	 * register stride from vir_w * pixel_width * 8 with pixel_width 1
	 * (the * 8 is the lines-per-tile-block factor), and offsets the UV
	 * plane by a flat vir_w * vir_h. 80 bytes = 64 compact pixels.
	 */
	img.vir_w = 80;
	img.vir_h = 64;
	img.rd_mode = RK_RGA_TILE_MODE;
	img.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	img.compact_mode = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)80 * 64);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.uv_size, (size_t)80 * 32);
	/*
	 * Regression guard against the pixel convention leaking back in,
	 * which offset the UV plane 25% past the row the register writer
	 * programs.
	 */
	KUNIT_EXPECT_NE(test, layout.yrgb_size, (size_t)80 * 64 * 10 / 8);
}

static void rk_rga_raster_row_layout_kunit(struct kunit *test)
{
	struct rga_img_info_t img = {
		.vir_w = 18,
		.vir_h = 4,
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
	};
	struct rk_rga_img_layout layout;

	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)18);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)72);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)18);
	KUNIT_EXPECT_EQ(test, layout.uv_size, (size_t)36);
	KUNIT_EXPECT_EQ(test, layout.total_size, (size_t)108);

	/* Raster 10-bit vir_w is already the byte stride: reported as-is. */
	img.vir_w = 22;
	img.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	img.compact_mode = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)22);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)88);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)22);
	KUNIT_EXPECT_EQ(test, layout.uv_size, (size_t)44);
	KUNIT_EXPECT_EQ(test, layout.total_size, (size_t)132);

	img.vir_w = 9;
	img.vir_h = 2;
	img.format = RK_RGA_FORMAT_BPP1;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)4);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)8);
}

static void rk_rga_raster_stride_backend_mask_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGB_888,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
	};
	u32 type_mask = 0;

	task.yuv2rgb_mode = 0;
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_888,
				    4, 4);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_888,
				    4, 4);
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_888,
				    80, 4);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_888,
				    80, 4);
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 18, 4);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 18, 4);
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/* Both backends accept the inclusive 32 KiB byte-stride boundary. */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_RGBA_8888, 80, 16);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 80, 16);
	task.src.vir_w = 8192;
	task.dst.vir_w = 8192;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	/* 8208 RGBA pixels are 32,832 bytes and must reach neither backend. */
	task.src.vir_w = 8208;
	task.dst.vir_w = 8208;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/*
	 * The compact-10 ABI carries vir_w as the byte stride itself, and
	 * both backends now honor it — the inclusive boundary reaches all.
	 */
	task = rk_rga_ffmpeg_bitblt_task(
		RK_RGA_FORMAT_YCBCR_420_SP_10B, RK_RGA_FORMAT_RGBA_8888);
	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE + 4;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
}

/*
 * RGA2E is the fallback for everything RGA3 refuses, and its emitters program
 * whatever geometry validation lets through.  Pin the BSP rga2e_data envelope
 * (2x2 floor, 4096x4096 written window, 1/16x..16x per axis) as a type-mask
 * verdict, so an out-of-range request never selects an RGA2 core.
 */
static void rk_rga2_envelope_backend_mask_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
	};
	u32 type_mask = 0;

	task.yuv2rgb_mode = 0;
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    80, 16);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    80, 16);
	task.src.vir_w = 8192;
	task.dst.vir_w = 8192;

	/* A 4096-wide written window reaches both backends ... */
	task.src.act_w = 4096;
	task.dst.act_w = 4096;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	/* ... a wider one is RGA3-only instead of being load-balanced. */
	task.src.act_w = 4112;
	task.dst.act_w = 4112;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA3);

	task.core = BIT(2);
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
	task.core = 0;

	/* 2x2 is below RGA3's 68x2 floor and exactly on RGA2E's. */
	task.src.act_w = 2;
	task.src.act_h = 2;
	task.dst.act_w = 2;
	task.dst.act_h = 2;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_h = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task.dst.act_h = 2;
	task.src.act_w = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/* Horizontal: exactly 16x down and up stay on RGA2E, more does not. */
	task.src.act_w = 1280;
	task.src.act_h = 16;
	task.dst.act_w = 80;
	task.dst.act_h = 16;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_w = 79;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task.src.act_w = 80;
	task.dst.act_w = 1280;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_w = 1281;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/* Vertical: 32 -> 2 is 16x, 48 -> 2 is not. */
	task.dst.act_w = 80;
	task.src.vir_h = 48;
	task.src.act_h = 32;
	task.dst.act_h = 2;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.src.act_h = 48;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/*
	 * librga submits a 90-degree destination window pre-swapped, and the
	 * scaler pairs the source with that wire form: 1280 -> 80 is 16x here
	 * even though the canvas-oriented destination is 16 pixels wide.
	 */
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	task.src.act_w = 1280;
	task.src.act_h = 16;
	task.dst.vir_h = 80;
	task.dst.act_w = 80;
	task.dst.act_h = 16;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_w = 79;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/*
	 * Color fill has no RGA3 fallback.  Only the active window is capped:
	 * a 4096-wide fill may still end at the 8192 canvas edge.
	 */
	task = rk_rga_fill_task(0);
	task.dst.vir_w = 8192;
	task.dst.x_offset = 4096;
	task.dst.act_w = 4096;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.x_offset = 0;
	task.dst.act_w = 4100;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task.dst.act_w = 64;
	task.dst.act_h = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
}

static void rk_rga_direct_import_identity_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	struct dma_buf dmabuf0 = {};
	struct dma_buf dmabuf1 = {};
	struct rk_rga_import dmabuf_identity = {};
	struct rk_rga_import userptr_identity = {};
	struct rk_rga_import dmabuf_import = {
		.type = RK_RGA_IMPORT_DMABUF,
		.fd = 7,
		.dmabuf = &dmabuf0,
	};
	struct rk_rga_import *imports[] = { &dmabuf_import };

	rga = kunit_kzalloc(test, sizeof(*rga), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	rk_rga_import_init(&dmabuf_identity, rga, RK_RGA_IMPORT_DMABUF);
	rk_rga_import_init(&userptr_identity, rga, RK_RGA_IMPORT_USERPTR);
	KUNIT_EXPECT_EQ(test, dmabuf_identity.iova,
			(dma_addr_t)(unsigned long)&dmabuf_identity);
	KUNIT_EXPECT_EQ(test, userptr_identity.iova,
			(dma_addr_t)(unsigned long)&userptr_identity);

	/* Object identity reuses aliases across fds, not reused fd numbers. */
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_dmabuf_object_import(
				    imports, ARRAY_SIZE(imports), &dmabuf0),
			    &dmabuf_import);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_dmabuf_object_import(
				    imports, ARRAY_SIZE(imports), &dmabuf1),
			    NULL);
}

static void rk_rga_userptr_backing_identity_kunit(struct kunit *test)
{
	struct page backing[4] = {};
	struct page *first_pages[] = { &backing[0], &backing[1] };
	struct page *same_pages[] = { &backing[0], &backing[1] };
	struct page *different_pages[] = { &backing[2], &backing[3] };
	struct page *partial_pages[] = { &backing[1], &backing[2] };
	struct page *reordered_pages[] = { &backing[1], &backing[0] };
	struct page *built_pages[] = { &backing[1], &backing[0] };
	struct page *duplicate_pages[] = { &backing[0], &backing[0] };
	struct page *head_pages[] = { &backing[3] };
	struct page *tail_pages[] = { &backing[3] };
	struct rk_rga_userptr_extent first_extents[] = {
		{ .page = &backing[0], .length = PAGE_SIZE },
		{ .page = &backing[1], .length = PAGE_SIZE },
	};
	struct rk_rga_userptr_extent same_extents[] = {
		{ .page = &backing[0], .length = PAGE_SIZE },
		{ .page = &backing[1], .length = PAGE_SIZE },
	};
	struct rk_rga_userptr_extent different_extents[] = {
		{ .page = &backing[2], .length = PAGE_SIZE },
		{ .page = &backing[3], .length = PAGE_SIZE },
	};
	struct rk_rga_userptr_extent partial_extents[] = {
		{ .page = &backing[1], .length = PAGE_SIZE },
		{ .page = &backing[2], .length = PAGE_SIZE },
	};
	struct rk_rga_userptr_extent reordered_extents[] = {
		{ .page = &backing[0], .length = PAGE_SIZE },
		{ .page = &backing[1], .length = PAGE_SIZE },
	};
	struct rk_rga_userptr_extent head_extent = {
		.page = &backing[3],
		.length = 512,
	};
	struct rk_rga_userptr_extent tail_extent = {
		.page = &backing[3],
		.offset = 512,
		.length = 512,
	};
	struct rk_rga_import *fixture;
	struct rk_rga_import *first;
	struct rk_rga_import *candidate;
	struct rk_rga_import *head;
	struct rk_rga_import *tail;
	struct rk_rga_import *built;
	struct rk_rga_import *duplicate;
	struct rk_rga_import *imports[1];
	struct rk_rga_import *match = NULL;
	struct rk_rga_task_imports planes = {};
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
	};

	fixture = kunit_kcalloc(test, 6, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	first = &fixture[0];
	candidate = &fixture[1];
	head = &fixture[2];
	tail = &fixture[3];
	built = &fixture[4];
	duplicate = &fixture[5];

	first->type = RK_RGA_IMPORT_USERPTR;
	first->pages = first_pages;
	first->userptr_extents = first_extents;
	first->size = 2 * PAGE_SIZE;
	first->page_count = ARRAY_SIZE(first_pages);
	first->userptr_extent_count = ARRAY_SIZE(first_extents);
	candidate->type = RK_RGA_IMPORT_USERPTR;
	candidate->pages = same_pages;
	candidate->userptr_extents = same_extents;
	candidate->size = 2 * PAGE_SIZE;
	candidate->page_count = ARRAY_SIZE(same_pages);
	candidate->userptr_extent_count = ARRAY_SIZE(same_extents);
	head->type = RK_RGA_IMPORT_USERPTR;
	head->pages = head_pages;
	head->userptr_extents = &head_extent;
	head->size = 512;
	head->page_count = ARRAY_SIZE(head_pages);
	head->userptr_extent_count = 1;
	tail->type = RK_RGA_IMPORT_USERPTR;
	tail->pages = tail_pages;
	tail->userptr_extents = &tail_extent;
	tail->size = 512;
	tail->page_count = ARRAY_SIZE(tail_pages);
	tail->userptr_extent_count = 1;
	tail->page_offset = 512;
	built->type = RK_RGA_IMPORT_USERPTR;
	built->pages = built_pages;
	built->size = PAGE_SIZE;
	built->page_count = ARRAY_SIZE(built_pages);
	built->page_offset = 100;
	duplicate->type = RK_RGA_IMPORT_USERPTR;
	duplicate->pages = duplicate_pages;
	duplicate->size = 2 * PAGE_SIZE;
	duplicate->page_count = ARRAY_SIZE(duplicate_pages);
	imports[0] = first;

	/* Different VAs with identical pinned backing canonicalize. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_find_userptr_import(imports,
						   ARRAY_SIZE(imports),
						   candidate, &match),
			0);
	KUNIT_EXPECT_PTR_EQ(test, match, first);

	/* Reusing a VA for different pages must not reuse the old import. */
	candidate->pages = different_pages;
	candidate->userptr_extents = different_extents;
	match = NULL;
	KUNIT_ASSERT_EQ(test,
			rk_rga_find_userptr_import(imports,
						   ARRAY_SIZE(imports),
						   candidate, &match),
			0);
	KUNIT_EXPECT_PTR_EQ(test, match, NULL);

	/*
	 * A partial overlap is a separate import.  Tasks take turns, so one
	 * task may write what another reads, and readers may share; only a task
	 * that writes bytes it also maps through another import is refused.
	 */
	candidate->pages = partial_pages;
	candidate->userptr_extents = partial_extents;
	match = NULL;
	KUNIT_ASSERT_EQ(test,
			rk_rga_find_userptr_import(imports,
						   ARRAY_SIZE(imports),
						   candidate, &match),
			0);
	KUNIT_EXPECT_PTR_EQ(test, match, NULL);
	planes.src.yrgb = first;
	planes.dst.yrgb = candidate;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes),
			-EOPNOTSUPP);
	planes.dst.yrgb = tail;
	planes.pat.yrgb = candidate;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes), 0);
	planes.pat.yrgb = NULL;
	planes.dst.yrgb = first;
	planes.dst.uv = candidate;
	planes.src.yrgb = tail;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes),
			-EOPNOTSUPP);
	planes.dst.uv = NULL;

	/* Equal coverage in a different logical page order is still unsafe. */
	candidate->pages = reordered_pages;
	candidate->userptr_extents = reordered_extents;
	match = NULL;
	KUNIT_ASSERT_EQ(test,
			rk_rga_find_userptr_import(imports,
						   ARRAY_SIZE(imports),
						   candidate, &match),
			0);
	KUNIT_EXPECT_PTR_EQ(test, match, NULL);
	planes.src.yrgb = candidate;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes),
			-EOPNOTSUPP);

	/* Sharing a page is safe when the covered byte intervals are disjoint. */
	planes.src.yrgb = head;
	planes.dst.yrgb = tail;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes), 0);

	/* Extent construction preserves per-page byte coverage while sorting. */
	KUNIT_ASSERT_EQ(test, rk_rga_userptr_build_extents(built), 0);
	KUNIT_EXPECT_PTR_EQ(test, built->userptr_extents[0].page, &backing[0]);
	KUNIT_EXPECT_EQ(test, built->userptr_extents[0].offset, 0U);
	KUNIT_EXPECT_EQ(test, built->userptr_extents[0].length, 100U);
	KUNIT_EXPECT_PTR_EQ(test, built->userptr_extents[1].page, &backing[1]);
	KUNIT_EXPECT_EQ(test, built->userptr_extents[1].offset, 100U);
	KUNIT_EXPECT_EQ(test, built->userptr_extents[1].length,
			(u32)PAGE_SIZE - 100);
	kfree(built->userptr_extents);

	/* One logical buffer may not map two ranges onto the same physical bytes. */
	KUNIT_EXPECT_EQ(test, rk_rga_userptr_build_extents(duplicate),
			-EOPNOTSUPP);
	KUNIT_EXPECT_PTR_EQ(test, duplicate->userptr_extents, NULL);
	KUNIT_EXPECT_EQ(test, duplicate->userptr_extent_count, 0U);
}

static void rk_rga_cross_type_alias_kunit(struct kunit *test)
{
	struct rk_rga_import dmabuf = {
		.type = RK_RGA_IMPORT_DMABUF,
	};
	struct rk_rga_import userptr = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_import *imports[] = { &dmabuf };

	/*
	 * A file-backed USERPTR may be a view of the DMA-BUF, and public APIs
	 * cannot prove otherwise, so the pair still fails closed in both
	 * resolution orders.
	 */
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_alias_provenance(imports,
						      ARRAY_SIZE(imports),
						      &userptr),
			-EOPNOTSUPP);
	imports[0] = &userptr;
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_alias_provenance(imports,
						      ARRAY_SIZE(imports),
						      &dmabuf),
			-EOPNOTSUPP);

	/*
	 * Anonymous memory is never a DMA-BUF mapping, so the same pair is
	 * admitted once the pin has proved the range anonymous. This is the
	 * ordinary "CPU-filled source into a DMA-BUF destination" legacy blit.
	 */
	userptr.userptr_anon_backed = true;
	imports[0] = &dmabuf;
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_alias_provenance(imports,
						      ARRAY_SIZE(imports),
						      &userptr),
			0);
	imports[0] = &userptr;
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_alias_provenance(imports,
						      ARRAY_SIZE(imports),
						      &dmabuf),
			0);

	/*
	 * The anonymous verdict belongs to the USERPTR side only: a DMA-BUF
	 * import carrying a stale flag must not stand in for it, in either
	 * resolution order.
	 */
	dmabuf.userptr_anon_backed = true;
	userptr.userptr_anon_backed = false;
	imports[0] = &dmabuf;
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_alias_provenance(imports,
						      ARRAY_SIZE(imports),
						      &userptr),
			-EOPNOTSUPP);
	imports[0] = &userptr;
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_alias_provenance(imports,
						      ARRAY_SIZE(imports),
						      &dmabuf),
			-EOPNOTSUPP);
}

static void rk_rga_distinct_dmabuf_provenance_kunit(struct kunit *test)
{
	struct dma_buf object_a = {};
	struct dma_buf object_b = {};
	struct rk_rga_dmabuf_extent first_extents[] = {
		{ .start = 0x100000, .logical_offset = 0, .length = PAGE_SIZE },
		{
			.start = 0x300000,
			.logical_offset = PAGE_SIZE,
			.length = PAGE_SIZE,
		},
	};
	struct rk_rga_dmabuf_extent disjoint_extents[] = {
		{ .start = 0x500000, .logical_offset = 0, .length = PAGE_SIZE },
		{
			.start = 0x700000,
			.logical_offset = PAGE_SIZE,
			.length = PAGE_SIZE,
		},
	};
	struct rk_rga_dmabuf_extent overlap_extents[] = {
		{
			.start = 0x100800,
			.logical_offset = 0,
			.length = PAGE_SIZE,
		},
	};
	struct rk_rga_dmabuf_extent equal_extents[] = {
		{ .start = 0x100000, .logical_offset = 0, .length = PAGE_SIZE },
		{
			.start = 0x300000,
			.logical_offset = PAGE_SIZE,
			.length = PAGE_SIZE,
		},
	};
	struct rk_rga_dmabuf_extent self_alias_extents[] = {
		{ .start = 0x900000, .logical_offset = 0, .length = PAGE_SIZE },
		{
			.start = 0x900800,
			.logical_offset = PAGE_SIZE,
			.length = PAGE_SIZE,
		},
	};
	struct rk_rga_import first = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &object_a,
		.size = 2 * PAGE_SIZE,
	};
	struct rk_rga_import candidate = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &object_b,
		.size = 2 * PAGE_SIZE,
	};
	struct rk_rga_import *imports[] = { &first };

	/* Object-level validation never infers backing from an attachment. */
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_alias_provenance(imports,
						      ARRAY_SIZE(imports),
						      &candidate),
			0);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_dmabuf_import(imports,
						      ARRAY_SIZE(imports),
						      &candidate),
			    NULL);

	/* Exact per-job targets accept disjoint mappings and reject any alias. */
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_dmabuf_extents_overlap(
				   first_extents, ARRAY_SIZE(first_extents),
				   disjoint_extents,
				   ARRAY_SIZE(disjoint_extents)));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_dmabuf_extents_overlap(
				  first_extents, ARRAY_SIZE(first_extents),
				  overlap_extents,
				  ARRAY_SIZE(overlap_extents)));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_dmabuf_extents_overlap(
				  first_extents, ARRAY_SIZE(first_extents),
				  equal_extents,
				  ARRAY_SIZE(equal_extents)));

	/* Only stable DMA-BUF object identity canonicalizes imports. */
	candidate.dmabuf = &object_a;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_dmabuf_import(imports,
						      ARRAY_SIZE(imports),
						      &candidate),
			    &first);

	/* A single exported object may not alias itself internally either. */
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_dmabuf_extents_self_overlap(
				  self_alias_extents,
				  ARRAY_SIZE(self_alias_extents)));
}

static void rk_rga_handle_dmabuf_alias_kunit(struct kunit *test)
{
	struct rk_rga_session session = {};
	struct dma_buf dmabuf = {};
	struct rk_rga_import first = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.iova = 0x40000000,
		.size = 4096,
	};
	struct rk_rga_import duplicate = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.iova = 0x50000000,
		.size = 4096,
	};
	struct rk_rga_import *imports[2] = { &first };
	u32 import_count = 1;
	__u64 addr = 0;
	int handle;

	idr_init(&session.imports);
	refcount_set(&first.refs, 1);
	refcount_set(&duplicate.refs, 1);
	mutex_init(&first.map_lock);
	mutex_init(&duplicate.map_lock);
	handle = idr_alloc(&session.imports, &duplicate, 1, 2, GFP_KERNEL);
	KUNIT_ASSERT_EQ(test, handle, 1);

	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_handle_locked(&session, handle, 64,
						     &addr, imports,
						     &import_count),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &first);
	KUNIT_EXPECT_EQ(test, addr, (__u64)first.iova);
	KUNIT_EXPECT_EQ(test, refcount_read(&first.refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&duplicate.refs), 1);

	refcount_dec(&first.refs);
	idr_destroy(&session.imports);
}

static void rk_rga_explicit_plane_dmabuf_alias_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct dma_buf dmabuf = {};
	struct rk_rga_import y = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.iova = 0x40000000,
		.size = 2 * PAGE_SIZE,
	};
	struct rk_rga_import uv = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.iova = 0x50000000,
		.size = PAGE_SIZE,
	};
	struct rk_rga_import *imports[2] = {};
	struct rk_rga_img_imports img_imports = {};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.act_w = 32,
		.act_h = 32,
		.vir_w = 32,
		.vir_h = 32,
	};
	u32 import_count = 0;
	int y_handle;
	int uv_handle;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	rk_rga_session_init(session, NULL);
	refcount_set(&y.refs, 1);
	refcount_set(&uv.refs, 1);
	mutex_init(&y.map_lock);
	mutex_init(&uv.map_lock);
	y_handle = idr_alloc(&session->imports, &y, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, y_handle, 0);
	uv_handle = idr_alloc(&session->imports, &uv, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, uv_handle, 0);

	/*
	 * One handle with implicit contiguous planes remains supported.  The
	 * nonzero v_addr is librga's legacy base + pixel-count placeholder, not
	 * a third handle, because uv_addr is zero.
	 */
	img.yrgb_addr = y_handle;
	img.v_addr = 32 * 32;
	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_with_imports_locked(
				session, &img, imports, &import_count,
				&img_imports, true),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 1U);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)y.iova);
	KUNIT_EXPECT_EQ(test, img.uv_addr, (__u64)y.iova + 32 * 32);
	KUNIT_EXPECT_EQ(test, img.v_addr, 0ULL);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.yrgb, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.v, NULL);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);

	/* The same placeholder is valid for a single-handle FBC image. */
	memset(imports, 0, sizeof(imports));
	memset(&img_imports, 0, sizeof(img_imports));
	import_count = 0;
	img.yrgb_addr = y_handle;
	img.uv_addr = 0;
	img.v_addr = 32 * 32;
	img.format = RK_RGA_FORMAT_RGBA_8888;
	img.rd_mode = RK_RGA_FBC_MODE;
	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_with_imports_locked(
				session, &img, imports, &import_count,
				&img_imports, true),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 1U);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)y.iova);
	KUNIT_EXPECT_EQ(test, img.uv_addr, (__u64)y.iova);
	KUNIT_EXPECT_EQ(test, img.v_addr, 0ULL);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.yrgb, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.v, NULL);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);

	/* Explicit planes cannot both start at offset zero in one object. */
	memset(imports, 0, sizeof(imports));
	memset(&img_imports, 0, sizeof(img_imports));
	import_count = 0;
	img.yrgb_addr = y_handle;
	img.uv_addr = uv_handle;
	img.v_addr = 0;
	img.format = RK_RGA_FORMAT_YCBCR_420_SP;
	img.rd_mode = RK_RGA_RASTER_MODE;
	KUNIT_EXPECT_EQ(test,
			rk_rga_resolve_img_handles_with_imports_locked(
				session, &img, imports, &import_count,
				&img_imports, true),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[0], &y);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &y);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&y.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&uv.refs), 1);

	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
}

static void rk_rga_explicit_plane_userptr_alias_kunit(struct kunit *test)
{
	struct rk_rga_session session = {};
	struct page backing = {};
	struct page *y_pages[] = { &backing };
	struct page *uv_pages[] = { &backing };
	struct rk_rga_userptr_extent y_extent = {
		.page = &backing,
		.length = PAGE_SIZE,
	};
	struct rk_rga_userptr_extent uv_extent = {
		.page = &backing,
		.length = PAGE_SIZE,
	};
	struct rk_rga_import y = {
		.type = RK_RGA_IMPORT_USERPTR,
		.pages = y_pages,
		.userptr_extents = &y_extent,
		.iova = 0x40000000,
		.size = PAGE_SIZE,
		.page_count = ARRAY_SIZE(y_pages),
		.userptr_extent_count = 1,
	};
	struct rk_rga_import uv = {
		.type = RK_RGA_IMPORT_USERPTR,
		.pages = uv_pages,
		.userptr_extents = &uv_extent,
		.iova = 0x50000000,
		.size = PAGE_SIZE,
		.page_count = ARRAY_SIZE(uv_pages),
		.userptr_extent_count = 1,
	};
	struct rk_rga_import *imports[2] = {};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.act_w = 32,
		.act_h = 32,
		.vir_w = 32,
		.vir_h = 32,
	};
	u32 import_count = 0;
	int y_handle;
	int uv_handle;

	idr_init(&session.imports);
	refcount_set(&y.refs, 1);
	refcount_set(&uv.refs, 1);
	mutex_init(&y.map_lock);
	mutex_init(&uv.map_lock);
	y_handle = idr_alloc(&session.imports, &y, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, y_handle, 0);
	uv_handle = idr_alloc(&session.imports, &uv, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, uv_handle, 0);
	img.yrgb_addr = y_handle;
	img.uv_addr = uv_handle;

	KUNIT_EXPECT_EQ(test,
			rk_rga_resolve_img_handles_locked(&session, &img,
							  imports,
							  &import_count,
							  true),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[0], &y);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &y);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&y.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&uv.refs), 1);

	idr_destroy(&session.imports);
}

static void rk_rga_explicit_plane_distinct_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct dma_buf y_dmabuf = {};
	struct dma_buf uv_dmabuf = {};
	struct rk_rga_import y = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &y_dmabuf,
		.iova = 0x40000000,
		.size = PAGE_SIZE,
	};
	struct rk_rga_import uv = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &uv_dmabuf,
		.iova = 0x50000000,
		.size = PAGE_SIZE,
	};
	struct rk_rga_import *imports[2] = {};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.act_w = 32,
		.act_h = 32,
		.vir_w = 32,
		.vir_h = 32,
	};
	u32 import_count = 0;
	int y_handle;
	int uv_handle;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	rk_rga_session_init(session, NULL);
	refcount_set(&y.refs, 1);
	refcount_set(&uv.refs, 1);
	mutex_init(&y.map_lock);
	mutex_init(&uv.map_lock);
	y_handle = idr_alloc(&session->imports, &y, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, y_handle, 0);
	uv_handle = idr_alloc(&session->imports, &uv, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, uv_handle, 0);
	img.yrgb_addr = y_handle;
	img.uv_addr = uv_handle;

	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_locked(session, &img,
							  imports,
							  &import_count,
							  true),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[0], &y);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &uv);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)y.iova);
	KUNIT_EXPECT_EQ(test, img.uv_addr, (__u64)uv.iova);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&y.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&uv.refs), 1);

	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
}

static void rk_rga_iova_import_identity_kunit(struct kunit *test)
{
	u8 core_a_token;
	u8 core_b_token;
	struct device *core_a_dev = (struct device *)&core_a_token;
	struct device *core_b_dev = (struct device *)&core_b_token;
	struct rk_rga_hw *core_a;
	struct rk_rga_hw *core_b;
	struct rk_rga_import import_a = {
		.iova = 0x10000000,
	};
	struct rk_rga_import import_b = {
		.iova = 0x50000000,
	};
	struct rk_rga_job_mapping mappings[] = {
		{
			.import = &import_a,
			.dev = core_a_dev,
			.iova = 0x50000000,
		},
		{
			.import = &import_b,
			.dev = core_a_dev,
			.iova = 0x60000000,
		},
		{
			.import = &import_b,
			.dev = core_b_dev,
			.iova = 0x70000000,
		},
	};
	struct rk_rga_job job = {
		.exec_storage.mappings = mappings,
		.exec_storage.mapping_count = ARRAY_SIZE(mappings),
	};
	struct rk_rga_img_imports img_imports = {
		.yrgb = &import_b,
	};
	struct rga_img_info_t img =
		rk_rga_kunit_img(import_b.iova, RK_RGA_FORMAT_RGBA_8888,
				  16, 16);

	core_a = kunit_kzalloc(test, sizeof(*core_a), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core_a);
	core_b = kunit_kzalloc(test, sizeof(*core_b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core_b);
	core_a->dev = core_a_dev;
	core_b->dev = core_b_dev;
	mappings[0].hw = core_a;
	mappings[1].hw = core_a;
	mappings[2].hw = core_b;

	refcount_set(&import_a.refs, 1);
	refcount_set(&import_b.refs, 1);
	mutex_init(&import_a.map_lock);
	mutex_init(&import_b.map_lock);
	refcount_set(&core_a->refs, 1);
	refcount_set(&core_b->refs, 1);

	/*
	 * B's logical identity deliberately equals A's core-A IOVA. Rebase
	 * must select B's core-A mapping by import identity, not short-circuit
	 * on the colliding numeric address.
	 */
	KUNIT_ASSERT_EQ(test,
			rk_rga_job_rebase_img_to_hw(&job, &img, &img_imports,
						    core_a,
						    RK_RGA2_MMU_SRC0),
			0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)0x60000000);

	/* A later core handoff remains tied to B despite the mutated address. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_job_rebase_img_to_hw(&job, &img, &img_imports,
						    core_b,
						    RK_RGA2_MMU_SRC0),
			0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)0x70000000);
	KUNIT_EXPECT_EQ(test, job.exec_storage.mapping_count, ARRAY_SIZE(mappings));
	KUNIT_EXPECT_EQ(test, refcount_read(&import_a.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&import_b.refs), 1);
}

static void rk_rga_zero_iova_import_binding_kunit(struct kunit *test)
{
	struct rga_req task = {};
	struct rk_rga_import *fixture;
	struct rk_rga_import *y;
	struct rk_rga_import *uv;
	struct rk_rga_import *dst;
	struct rk_rga_import *pat;
	struct rk_rga_import *single[1];
	struct rk_rga_import *planes[2];
	struct rk_rga_img_imports img_imports;
	struct rk_rga_task_imports task_imports = {};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_imports = &task_imports,
		.task_count = 1,
		.import_count = 2,
	};
	struct rga_img_info_t img =
		rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP, 16, 16);
	u32 type_mask;

	fixture = kunit_kcalloc(test, 4, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	y = &fixture[0];
	uv = &fixture[1];
	dst = &fixture[2];
	pat = &fixture[3];
	single[0] = y;
	planes[0] = y;
	planes[1] = uv;

	/* Single-buffer chroma presence comes from layout, not IOVA truthiness. */
	img.uv_addr = 0;
	KUNIT_ASSERT_EQ(test,
			rk_rga_capture_img_imports(&img, single, 0, 1,
						   false, false,
						   &img_imports),
			0);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.yrgb, y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.v, NULL);
	KUNIT_EXPECT_FALSE(test, rk_rga_img_has_addr(&img));

	/* Only the running task's destination is mapped for writing. */
	task_imports.src.yrgb = y;
	task_imports.src.uv = uv;
	task_imports.dst.yrgb = dst;
	KUNIT_EXPECT_EQ(test, rk_rga_job_import_dma_dir(&job, uv),
			DMA_TO_DEVICE);
	KUNIT_EXPECT_EQ(test, rk_rga_job_import_dma_dir(&job, dst),
			DMA_BIDIRECTIONAL);
	task_imports.dst.uv = uv;
	KUNIT_EXPECT_EQ(test, rk_rga_job_import_dma_dir(&job, uv),
			DMA_BIDIRECTIONAL);
	memset(&task_imports, 0, sizeof(task_imports));

	/* An explicit UV plane mapped at address zero still has an identity. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_capture_img_imports(&img, planes, 0, 2,
						   true, false,
						   &img_imports),
			0);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.yrgb, y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, uv);

	img.format = RK_RGA_FORMAT_RGBA_8888;
	img.rd_mode = RK_RGA_FBC_MODE;
	KUNIT_ASSERT_EQ(test,
			rk_rga_capture_img_imports(&img, single, 0, 1,
						   false, false,
						   &img_imports),
			0);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, y);

	task.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 64, 64);
	task.dst = task.src;
	task.src.act_w = 32;
	task.dst.act_w = 32;
	task.dst.x_offset = 32;
	task_imports.src.yrgb = y;
	task_imports.dst.yrgb = y;
	rk_rga_task_use_import_identities(&task, &task_imports);
	KUNIT_EXPECT_TRUE(test, rk_rga_in_place_bitblt_allowed(&task));

	/*
	 * Scheduling derives presence and aliasing from import identities:
	 * unused pattern geometry stays absent, while a pattern mapped at
	 * IOVA zero remains present.
	 */
	task.render_mode = RK_RGA_RENDER_BITBLT;
	/* 128 wide: at/above RGA3's declared 68-pixel minimum window. */
	task.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64);
	task.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64);
	task.pat = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64);
	task_imports.src.yrgb = y;
	task_imports.dst.yrgb = dst;
	task_imports.pat.yrgb = NULL;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_NE(test, type_mask, 0U);

	task_imports.pat.yrgb = pat;
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	job.import_count = 3;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);
}

static void rk_rga_rga3_misaligned_userptr_prefers_rga2_kunit(
	struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP, 320, 240),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP, 320, 240),
	};
	struct rk_rga_import src = {
		.type = RK_RGA_IMPORT_USERPTR,
		.page_offset = 0x4c0,
	};
	struct rk_rga_import dst = {
		.type = RK_RGA_IMPORT_DMABUF,
	};
	struct rk_rga_task_imports task_imports = {
		.src = { .yrgb = &src, .uv = &src },
		.dst = { .yrgb = &dst, .uv = &dst },
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_imports = &task_imports,
		.task_count = 1,
		.import_count = 2,
	};
	u32 type_mask;

	/* A 16-byte aligned USERPTR source may run on either engine. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA2);

	/* videotestsrc's 8-byte aligned NV12 frame goes to RGA2 only. */
	src.page_offset = 0x4c8;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA2);

	/* The same holds for a misaligned USERPTR destination. */
	src.page_offset = 0;
	dst.type = RK_RGA_IMPORT_USERPTR;
	dst.page_offset = 0x8;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA2);

	/* A DMA-BUF's page_offset is not an IOVA offset and is ignored. */
	dst.type = RK_RGA_IMPORT_DMABUF;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);

	/*
	 * RGA2 needs NV12 chroma on an even address, so an odd base is
	 * refused by both engines and stays with RGA3.
	 */
	src.page_offset = 0x4c9;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);

	/* RGBA on RGA2 needs a 4-byte aligned base. */
	task.src.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	task_imports.src.uv = NULL;
	task_imports.dst.uv = NULL;
	src.page_offset = 0x4c4;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA2);
	src.page_offset = 0x4c2;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);

	/* A task pinned to RGA3 keeps it and is refused at map time. */
	task.src.format = RK_RGA_FORMAT_YCBCR_420_SP;
	task.dst.format = RK_RGA_FORMAT_YCBCR_420_SP;
	task_imports.src.uv = &src;
	task_imports.dst.uv = &dst;
	src.page_offset = 0x4c8;
	task.core = RK_RGA_CORE_RGA3_MASK;
	KUNIT_ASSERT_EQ(test,
			rk_rga_task_hw_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA3);
}

static void rk_rga_task_import_alias_kunit(struct kunit *test)
{
	struct dma_buf *object_a;
	struct dma_buf *object_b;
	struct rk_rga_import a = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_import b = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_import c = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_task_imports imports = {
		.src = {
			.yrgb = &a,
			.uv = &b,
		},
		.dst = {
			.yrgb = &c,
			.uv = &b,
		},
	};
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
	};

	object_a = kunit_kzalloc(test, sizeof(*object_a), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, object_a);
	object_b = kunit_kzalloc(test, sizeof(*object_b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, object_b);

	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	imports.dst = imports.src;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports), 0);

	imports.src.yrgb = &c;
	imports.src.uv = NULL;
	imports.pat.yrgb = &a;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	imports.pat.yrgb = NULL;
	imports.dst.yrgb = &c;
	imports.dst.uv = &a;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	/* Disjoint device bounces cannot prove distinct outputs won't alias. */
	a.type = RK_RGA_IMPORT_DMABUF;
	b.type = RK_RGA_IMPORT_DMABUF;
	a.dmabuf = object_a;
	b.dmabuf = object_b;
	imports.src.yrgb = &c;
	imports.src.uv = NULL;
	imports.dst.yrgb = &a;
	imports.dst.uv = &b;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	/* Duplicated handles canonicalize to one import/copyback identity. */
	imports.dst.uv = &a;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports), 0);
}

static void rk_rga_dma_mapping_hw_lifetime_kunit(struct kunit *test)
{
	struct rk_rga_hw hw = {};
	struct rk_rga_job job = {};

	spin_lock_init(&hw.job_lock);
	hw.regs_live_count = 1;
	refcount_set(&hw.refs, 1);
	init_waitqueue_head(&hw.idle);
	rk_rga_job_init_first_exec(&job);

	job.exec_storage.mappings = kcalloc(1, sizeof(*job.exec_storage.mappings), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job.exec_storage.mappings);
	job.exec_storage.mapping_count = 1;
	job.exec_storage.mappings[0].hw = &hw;
	job.exec_storage.userptr_device_owned = true;
	refcount_inc(&hw.refs);
	mutex_init(&hw.run_lock);
	job.current_exec->hw = &hw;
	mutex_lock(&hw.run_lock);
	rk_rga_task_exec_release_mappings_powered(job.current_exec, &hw);
	mutex_unlock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw.refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, job.exec_storage.mappings, NULL);
	KUNIT_EXPECT_EQ(test, job.exec_storage.mapping_count, 0U);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.userptr_device_owned);
}

static void rk_rga_direct_import_reuse_kunit(struct kunit *test)
{
	struct rk_rga_import import = {
		.type = RK_RGA_IMPORT_USERPTR,
		.iova = 0x40000000,
		.size = 64 * 64 * 4,
	};
	struct rk_rga_import *imports[2] = {};
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = {
			.format = RK_RGA_FORMAT_RGBA_8888,
			.act_w = 32,
			.act_h = 32,
			.vir_w = 64,
			.vir_h = 64,
		},
		.dst = {
			.format = RK_RGA_FORMAT_RGBA_8888,
			.act_w = 32,
			.act_h = 32,
			.x_offset = 16,
			.vir_w = 64,
			.vir_h = 64,
		},
	};
	u32 import_count = 0;

	refcount_set(&import.refs, 1);
	mutex_init(&import.map_lock);
	KUNIT_ASSERT_EQ(test,
			rk_rga_materialize_existing_import(&task.src, &import,
							   imports,
							   &import_count),
			0);
	KUNIT_ASSERT_EQ(test,
			rk_rga_materialize_existing_import(&task.dst, &import,
							   imports,
							   &import_count),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&import.refs), 3);
	KUNIT_EXPECT_EQ(test, task.src.yrgb_addr, task.dst.yrgb_addr);
	KUNIT_EXPECT_FALSE(test, rk_rga_in_place_bitblt_allowed(&task));

	task.dst.x_offset = 32;
	KUNIT_EXPECT_TRUE(test, rk_rga_in_place_bitblt_allowed(&task));

	/* Drop the two successful materializations without freeing stack data. */
	refcount_dec(&import.refs);
	refcount_dec(&import.refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&import.refs), 1);

	import.size--;
	import_count = 0;
	memset(imports, 0, sizeof(imports));
	KUNIT_EXPECT_EQ(test,
			rk_rga_materialize_existing_import(&task.src, &import,
							   imports,
							   &import_count),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, import_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&import.refs), 1);
}

static void rk_rga_session_dispatch_close_handoff_kunit(struct kunit *test)
{
	struct rk_rga_session dispatch_session = { };
	struct rk_rga_session worker_session = { };
	struct rk_rga_job *job;

	KUNIT_ASSERT_NOT_NULL(
		test, rk_rga_kunit_session_init(test, &dispatch_session));
	/* Acquire workers and multi-task IRQ handoffs use this same claim. */
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_session_begin_job_dispatch(&dispatch_session));
	KUNIT_EXPECT_EQ(test, dispatch_session.dispatching_jobs, 1U);

	rk_rga_session_mark_closing(&dispatch_session);
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_session_dispatches_idle(&dispatch_session));
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_session_begin_job_dispatch(&dispatch_session));
	rk_rga_session_end_job_dispatch(&dispatch_session);
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_session_dispatches_idle(&dispatch_session));
	idr_destroy(&dispatch_session.imports);
	idr_destroy(&dispatch_session.requests);

	KUNIT_ASSERT_NOT_NULL(
		test, rk_rga_kunit_session_init(test, &worker_session));
	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	KUNIT_ASSERT_EQ(test,
			rk_rga_session_track_job(&worker_session, job), 0);

	/* Model the shared reference owned by queued acquire work. */
	rk_rga_job_get(job);
	rk_rga_session_mark_closing(&worker_session);
	rk_rga_job_acquire_work(&job->acquires.work);

	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EFAULT);
	KUNIT_EXPECT_PTR_EQ(test, job->session, NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&worker_session.jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_job_put(job);
	idr_destroy(&worker_session.imports);
	idr_destroy(&worker_session.requests);
}

static void rk_rga_job_free_release_fence_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	struct dma_fence *fence;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	if (!fence) {
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate dma fence");
		return;
	}

	dma_fence_get(fence);
	job->release_fence = fence;

	rk_rga_job_free(job);

	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence),
			RK_RGA_RELEASE_FENCE_ABORT_ERR);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	if (!fence) {
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate dma fence");
		return;
	}

	rk_rga_fence_signal(fence, 0);
	dma_fence_get(fence);
	job->release_fence = fence;

	rk_rga_job_free(job);

	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), 1);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_release_fence_fd_state_kunit(struct kunit *test)
{
	struct sync_file *sync_file;
	struct dma_fence *fd_fence;
	struct dma_fence *fence;
	struct rk_rga_job *job;
	struct rk_rga_kunit_reserved_fd *reserved;
	int fd;

	/* rk_rga_job_init() uses INIT_WORK(), so its owner cannot be on-stack. */
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	job->release_fence_fd = 9;

	rk_rga_job_forget_release_fence_fd(job, -1);
	KUNIT_EXPECT_EQ(test, job->release_fence_fd, 9);

	rk_rga_job_forget_release_fence_fd(job, 8);
	KUNIT_EXPECT_EQ(test, job->release_fence_fd, 9);

	rk_rga_job_forget_release_fence_fd(NULL, 9);
	KUNIT_EXPECT_EQ(test, job->release_fence_fd, 9);

	rk_rga_job_forget_release_fence_fd(job, 9);
	KUNIT_EXPECT_EQ(test, job->release_fence_fd, -1);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	fd = rk_rga_fence_create_fd(fence, &sync_file);
	reserved = rk_rga_kunit_track_reserved_fd(test, fd, sync_file);
	KUNIT_ASSERT_NOT_NULL(test, reserved);
	KUNIT_ASSERT_GE(test, fd, 0);
	job->release_fence_fd = fd;

	/* Reserved descriptors must stay invisible until user copy succeeds. */
	fd_fence = rk_rga_kunit_get_fence(test, fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence)
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);

	rk_rga_job_install_fd(job, sync_file);
	reserved->installed = true;
	KUNIT_EXPECT_EQ(test, job->release_fence_fd, -1);
	fd_fence = rk_rga_kunit_get_fence(test, fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, fence);
	if (fd_fence)
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);
	kunit_release_action(test, rk_rga_kunit_cleanup_reserved_fd,
			     reserved);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	fd = rk_rga_fence_create_fd(fence, &sync_file);
	reserved = rk_rga_kunit_track_reserved_fd(test, fd, sync_file);
	KUNIT_ASSERT_NOT_NULL(test, reserved);
	KUNIT_ASSERT_GE(test, fd, 0);
	job->release_fence_fd = fd;
	kunit_remove_action(test, rk_rga_kunit_cleanup_reserved_fd, reserved);
	rk_rga_job_abort_fd(job, sync_file);
	KUNIT_EXPECT_EQ(test, job->release_fence_fd, -1);
	fd_fence = rk_rga_kunit_get_fence(test, fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence)
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_hw_abort_queued_jobs_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw;
	struct rk_rga_job *job0;
	struct rk_rga_job *job1;
	struct dma_fence *fence0;
	struct dma_fence *fence1;

	/* timeout_work uses INIT_DELAYED_WORK(), so keep its owner off-stack. */
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	mutex_init(&hw->run_lock);
	spin_lock_init(&hw->job_lock);
	init_waitqueue_head(&hw->idle);
	INIT_LIST_HEAD(&hw->job_queue);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_rga_hw_timeout_work);
	refcount_set(&hw->refs, 3);

	job0 = kzalloc_obj(*job0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kzalloc_obj(*job1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	rk_rga_job_init(job0);
	rk_rga_job_init(job1);
	rk_rga_job_get(job0);
	rk_rga_job_get(job1);
	job0->current_exec->hw = hw;
	job1->current_exec->hw = hw;
	job0->queued = true;
	job1->queued = true;

	fence0 = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence0);
	fence1 = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence1);
	dma_fence_get(fence0);
	dma_fence_get(fence1);
	job0->release_fence = fence0;
	job1->release_fence = fence1;

	list_add_tail(&job0->node, &hw->job_queue);
	list_add_tail(&job1->node, &hw->job_queue);
	hw->queued_jobs = 2;

	rk_rga_hw_abort_jobs(hw, -ENODEV);

	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job0->queued);
	KUNIT_EXPECT_FALSE(test, job1->queued);
	KUNIT_EXPECT_TRUE(test, job0->done);
	KUNIT_EXPECT_TRUE(test, job1->done);
	KUNIT_EXPECT_EQ(test, job0->result, -ENODEV);
	KUNIT_EXPECT_EQ(test, job1->result, -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job0), NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job1), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence0), -ENODEV);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence1), -ENODEV);

	rk_rga_job_put(job0);
	rk_rga_job_put(job1);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence0);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence1);
}

static void rk_rga_queue_on_removing_hw_kunit(struct kunit *test)
{
	struct rk_rga_hw hw = { };
	struct rk_rga_job *job;
	struct dma_fence *fence;

	spin_lock_init(&hw.job_lock);
	INIT_LIST_HEAD(&hw.job_queue);
	init_waitqueue_head(&hw.idle);
	refcount_set(&hw.refs, 2);
	hw.removing = true;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_get(fence);
	job->release_fence = fence;

	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, &hw, true),
			-ENODEV);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw.job_queue));
	KUNIT_EXPECT_EQ(test, hw.queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job->queued);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw.refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -ENODEV);

	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_queue_on_suspended_hw_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	struct rk_rga_hw *hw;
	struct rk_rga_job *job;
	struct dma_fence *fence;

	rga = kunit_kzalloc(test, sizeof(*rga), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->rga = rga;
	mutex_init(&hw->run_lock);
	spin_lock_init(&hw->job_lock);
	INIT_LIST_HEAD(&hw->job_queue);
	init_waitqueue_head(&hw->idle);
	refcount_set(&hw->refs, 2);
	hw->suspended = true;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_get(fence);
	job->release_fence = fence;

	/* System sleep pauses the core: runnable work parks until resume. */
	KUNIT_EXPECT_TRUE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, hw, true), 0);
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 1U);
	KUNIT_EXPECT_TRUE(test, job->queued);
	KUNIT_EXPECT_FALSE(test, job->done);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), 0);

	/* A core that does not come back fails what it parked. */
	rk_rga_hw_fail_resume(hw);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job->queued);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -EIO);

	dma_fence_put(job->release_fence);
	job->release_fence = NULL;
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
	job->done = false;
	job->result = 0;

	/* It parks nothing more until a later resume succeeds. */
	refcount_set(&hw->refs, 2);
	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_EXPECT_NOT_NULL(test, fence);
	if (!fence) {
		rk_rga_job_put(job);
		return;
	}
	dma_fence_get(fence);
	job->release_fence = fence;
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, hw, true), -EIO);
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_queue_on_recovery_failed_hw_kunit(struct kunit *test)
{
	struct rk_rga_hw hw = { };
	struct rk_rga_job *job;
	struct dma_fence *fence;

	spin_lock_init(&hw.job_lock);
	INIT_LIST_HEAD(&hw.job_queue);
	init_waitqueue_head(&hw.idle);
	refcount_set(&hw.refs, 2);
	hw.recovery_failed = true;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_get(fence);
	job->release_fence = fence;

	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, &hw, true), -EIO);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw.job_queue));
	KUNIT_EXPECT_EQ(test, hw.queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job->queued);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw.refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -EIO);

	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_recovery_failed_dispatch_kunit(struct kunit *test)
{
	struct rk_rga_hw hw = { .recovery_failed = true };
	struct rk_rga_job *job0;
	struct rk_rga_job *job1;

	mutex_init(&hw.run_lock);
	spin_lock_init(&hw.job_lock);
	init_waitqueue_head(&hw.idle);
	INIT_LIST_HEAD(&hw.job_queue);
	refcount_set(&hw.refs, 3);

	job0 = kzalloc_obj(*job0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kzalloc_obj(*job1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	rk_rga_job_init(job0);
	rk_rga_job_init(job1);
	rk_rga_job_get(job0);
	rk_rga_job_get(job1);
	job0->current_exec->hw = &hw;
	job1->current_exec->hw = &hw;
	job0->queued = true;
	job1->queued = true;
	list_add_tail(&job0->node, &hw.job_queue);
	list_add_tail(&job1->node, &hw.job_queue);
	hw.queued_jobs = 2;

	rk_rga_hw_dispatch(&hw);

	KUNIT_EXPECT_TRUE(test, list_empty(&hw.job_queue));
	KUNIT_EXPECT_EQ(test, hw.queued_jobs, 0U);
	KUNIT_EXPECT_PTR_EQ(test, hw.active_ref.exec, NULL);
	KUNIT_EXPECT_TRUE(test, job0->done);
	KUNIT_EXPECT_TRUE(test, job1->done);
	KUNIT_EXPECT_EQ(test, job0->result, -EIO);
	KUNIT_EXPECT_EQ(test, job1->result, -EIO);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw.refs), 1);

	rk_rga_job_put(job0);
	rk_rga_job_put(job1);
}

static void rk_rga_start_quirks_kunit(struct kunit *test)
{
	struct rk_rga_hw_match match = { };

	KUNIT_EXPECT_EQ(test, rk_rga2_start_sys_ctrl(&match),
			RK_RGA2_SYS_CTRL_AUTO_CKG |
			RK_RGA2_SYS_CTRL_AUTO_RST |
			RK_RGA2_SYS_CTRL_CMD_MODE);
	KUNIT_EXPECT_EQ(test, rk_rga3_start_sys_ctrl(&match),
			RK_RGA3_SYS_CTRL_CMD_MODE);

	match.quirks = RK_RGA_QUIRK_RGA2_DISABLE_AUTO_RST;
	KUNIT_EXPECT_EQ(test, rk_rga2_start_sys_ctrl(&match),
			RK_RGA2_SYS_CTRL_AUTO_CKG |
			RK_RGA2_SYS_CTRL_CMD_MODE);
	match.quirks = RK_RGA_QUIRK_RGA3_LOGIC_CLK_ON;
	KUNIT_EXPECT_EQ(test, rk_rga3_start_sys_ctrl(&match),
			RK_RGA3_SYS_CTRL_CMD_MODE |
			RK_RGA3_SYS_CTRL_RGA_LGC_CLK_ON);
}

static void rk_rga_userptr_shadow_layout_kunit(struct kunit *test)
{
	struct rk_rga_userptr_shadow_layout layout;

	KUNIT_ASSERT_EQ(test,
			rk_rga_userptr_shadow_layout(0, PAGE_SIZE, 1, 64, 64,
						     &layout), 0);
	KUNIT_EXPECT_FALSE(test, layout.head);
	KUNIT_EXPECT_FALSE(test, layout.tail);
	KUNIT_EXPECT_FALSE(test, layout.collapsed);

	KUNIT_ASSERT_EQ(test,
			rk_rga_userptr_shadow_layout(1, PAGE_SIZE - 1, 1, 64,
						     64, &layout), 0);
	KUNIT_EXPECT_TRUE(test, layout.head);
	KUNIT_EXPECT_FALSE(test, layout.tail);
	KUNIT_EXPECT_TRUE(test, layout.collapsed);
	KUNIT_EXPECT_EQ(test, layout.head_offset, (size_t)1);
	KUNIT_EXPECT_EQ(test, layout.head_length, (size_t)PAGE_SIZE - 1);

	KUNIT_ASSERT_EQ(test,
			rk_rga_userptr_shadow_layout(0, 65, 1, 64, 64,
						     &layout), 0);
	KUNIT_EXPECT_FALSE(test, layout.head);
	KUNIT_EXPECT_TRUE(test, layout.tail);
	KUNIT_EXPECT_TRUE(test, layout.collapsed);

	KUNIT_ASSERT_EQ(test,
			rk_rga_userptr_shadow_layout(1, PAGE_SIZE, 2, 64, 64,
						     &layout), 0);
	KUNIT_EXPECT_TRUE(test, layout.head);
	KUNIT_EXPECT_TRUE(test, layout.tail);
	KUNIT_EXPECT_FALSE(test, layout.collapsed);
	KUNIT_EXPECT_EQ(test, layout.head_index, 0U);
	KUNIT_EXPECT_EQ(test, layout.tail_index, 1U);
	KUNIT_EXPECT_EQ(test, layout.head_length, (size_t)PAGE_SIZE - 1);
	KUNIT_EXPECT_EQ(test, layout.tail_length, (size_t)1);

	KUNIT_EXPECT_EQ(test,
			rk_rga_userptr_shadow_layout(PAGE_SIZE - 1, SIZE_MAX,
						     1, 64, 64, &layout),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test,
			rk_rga_userptr_shadow_layout(0, 1, 1, 48, 64,
						     &layout),
			-EINVAL);
}

static void rk_rga_userptr_shadow_copy_kunit(struct kunit *test)
{
	struct rk_rga_userptr_view view = { .shadow_count = 1 };
	struct rk_rga_userptr_shadow_page *shadow = &view.shadows[0];
	struct sg_table sgt = {};
	struct device *dev;
	u8 *original;
	u8 *copy;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	view.rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, view.rga);
	KUNIT_EXPECT_FALSE(test, rk_rga_userptr_sync_needed(&view, true));
	KUNIT_EXPECT_TRUE(test, rk_rga_userptr_sync_needed(&view, false));
	KUNIT_EXPECT_EQ(test, rk_rga_userptr_unmap_attrs(&view), 0UL);
	view.cpu_owned = true;
	KUNIT_EXPECT_TRUE(test, rk_rga_userptr_sync_needed(&view, true));
	KUNIT_EXPECT_FALSE(test, rk_rga_userptr_sync_needed(&view, false));
	KUNIT_EXPECT_EQ(test, rk_rga_userptr_unmap_attrs(&view),
			(unsigned long)DMA_ATTR_SKIP_CPU_SYNC);
	shadow->original = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow->original);
	shadow->shadow = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow->shadow);
	shadow->before = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow->before);
	shadow->offset = 17;
	shadow->length = 31;

	original = kmap_local_page(shadow->original);
	memset(original, 0xa5, PAGE_SIZE);
	kunmap_local(original);
	copy = kmap_local_page(shadow->shadow);
	memset(copy, 0x5a, PAGE_SIZE);
	kunmap_local(copy);

	rk_rga_userptr_shadow_fill(&view);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&view.rga->shadow_copy_to_bytes), 31LL);
	copy = kmap_local_page(shadow->shadow);
	KUNIT_EXPECT_EQ(test, copy[16], (u8)0x5a);
	KUNIT_EXPECT_EQ(test, copy[17], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, copy[47], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, copy[48], (u8)0x5a);
	memset(copy + shadow->offset, 0xc3, shadow->length - 1);
	kunmap_local(copy);
	/* Another job finishes a row this one was not asked to write. */
	original = kmap_local_page(shadow->original);
	original[47] = 0x99;
	kunmap_local(original);

	rk_rga_userptr_shadow_drain(&view);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&view.rga->shadow_copy_from_bytes),
			31LL);
	original = kmap_local_page(shadow->original);
	KUNIT_EXPECT_EQ(test, original[16], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, original[17], (u8)0xc3);
	KUNIT_EXPECT_EQ(test, original[46], (u8)0xc3);
	KUNIT_EXPECT_EQ(test, original[47], (u8)0x99);
	KUNIT_EXPECT_EQ(test, original[48], (u8)0xa5);
	/* The CPU may have moved on by the time a source is handed back. */
	memset(original + shadow->offset, 0x77, shadow->length);
	kunmap_local(original);

	view.dma_dir = DMA_TO_DEVICE;
	view.cpu_owned = false;
	rk_rga_sync_userptr_sgt(dev, &sgt, &view, true, false);
	KUNIT_EXPECT_TRUE(test, view.cpu_owned);
	original = kmap_local_page(shadow->original);
	KUNIT_EXPECT_EQ(test, original[17], (u8)0x77);
	KUNIT_EXPECT_EQ(test, original[47], (u8)0x77);
	kunmap_local(original);

	__free_page(shadow->before);
	__free_page(shadow->shadow);
	__free_page(shadow->original);
}

static void rk_rga_userptr_shadow_zeroed_kunit(struct kunit *test)
{
	struct rk_rga_userptr_view view = { .page_count = 1 };
	struct page *pages[1];
	struct page *original;
	struct page *stale;
	u8 *addr;

	original = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, original);
	pages[0] = original;
	view.pages = pages;

	/*
	 * Best effort: leave a recognisable pattern in the page the allocator
	 * is most likely to hand out next, so a missing clear is visible even
	 * without init_on_alloc.
	 */
	stale = alloc_page(GFP_KERNEL);
	if (stale) {
		addr = kmap_local_page(stale);
		memset(addr, 0x5a, PAGE_SIZE);
		kunmap_local(addr);
		__free_page(stale);
	}

	KUNIT_EXPECT_EQ(test,
			rk_rga_add_userptr_shadow(&view, 0, 17, 31, GFP_KERNEL),
			0);
	KUNIT_EXPECT_EQ(test, view.shadow_count, (u8)1);
	if (view.shadow_count == 1) {
		KUNIT_EXPECT_PTR_EQ(test, view.shadows[0].original, original);
		KUNIT_EXPECT_PTR_EQ(test, pages[0], view.shadows[0].shadow);
		addr = kmap_local_page(view.shadows[0].shadow);
		KUNIT_EXPECT_NULL(test, memchr_inv(addr, 0, PAGE_SIZE));
		kunmap_local(addr);
		__free_page(view.shadows[0].shadow);
		KUNIT_ASSERT_NOT_NULL(test, view.shadows[0].before);
		__free_page(view.shadows[0].before);
	}
	__free_page(original);
}

static void rk_rga_irq_completion_result_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw;
	u32 *regs;
	struct rk_rga_job job = { };

	job.exec_storage.intr_status = RK_RGA3_INT_FRM_DONE;
	KUNIT_EXPECT_EQ(test,
			rk_rga_irq_completion_result(RK_RGA_HW_RGA3,
						     &job.exec_storage), 0);
	job.exec_storage.intr_status = RK_RGA3_INT_FRM_DONE | RK_RGA3_INT_RGA_MMU_INTR;
	KUNIT_EXPECT_EQ(test,
			rk_rga_irq_completion_result(RK_RGA_HW_RGA3,
						     &job.exec_storage),
			-EACCES);
	job.exec_storage.intr_status = RK_RGA3_INT_FRM_DONE |
			  RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	KUNIT_EXPECT_EQ(test,
			rk_rga_irq_completion_result(RK_RGA_HW_RGA3,
						     &job.exec_storage),
			-EFAULT);

	job.exec_storage.intr_status = RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG |
			  RK_RGA2_INT_MMU_INT_FLAG;
	KUNIT_EXPECT_EQ(test,
			rk_rga_irq_completion_result(RK_RGA_HW_RGA2,
						     &job.exec_storage),
			-EACCES);
	job.exec_storage.intr_status = RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG |
			  RK_RGA2_INT_CONFIG_ERR;
	job.exec_storage.parse_status = RK_RGA2_PARSE_SRC1_ODD_VIOLATION;
	KUNIT_EXPECT_EQ(test,
			rk_rga_irq_completion_result(RK_RGA_HW_RGA2,
						     &job.exec_storage),
			-EACCES);
	KUNIT_EXPECT_TRUE(test, RK_RGA2_INT_ERROR_MASK &
			  RK_RGA2_INT_CONFIG_ERR);
	KUNIT_EXPECT_TRUE(test, RK_RGA2_INT_CLEAR_MASK &
			  RK_RGA2_INT_CONFIG_ERR_CLEAR);
	KUNIT_EXPECT_TRUE(test, RK_RGA2_INT_ENABLE_MASK &
			  RK_RGA2_INT_CONFIG_ERR_EN);
	KUNIT_EXPECT_EQ(test, RK_RGA2_PARSE_KNOWN_MASK, GENMASK(3, 0));
	KUNIT_EXPECT_EQ(test,
			rk_rga_irq_completion_result((enum rk_rga_hw_type)-1,
						     &job.exec_storage),
			-EINVAL);
	job.exec_storage.iommu_fault_seen = true;
	KUNIT_EXPECT_EQ(test,
			rk_rga_task_exec_terminal_result(&job.exec_storage, 0),
			-EIO);

	/* A DONE that follows an error does not undo it. */
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->rga = kunit_kzalloc(test, sizeof(*hw->rga), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs = (void __iomem *)regs;
	hw->type = RK_RGA_HW_RGA3;
	memset(&job, 0, sizeof(job));
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq_status(hw, &job.exec_storage),
			IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, job.exec_storage.irq_result, -EFAULT);
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_FRM_DONE;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq_status(hw, &job.exec_storage),
			IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, job.exec_storage.irq_result, -EFAULT);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->irq_error_count), 1);
}

static void rk_rga_pending_multitask_core_mask_kunit(struct kunit *test)
{
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888),
		rk_rga_fill_task(BIT(2)),
	};
	struct rk_rga_job job = {
		.tasks = tasks,
		.task_count = ARRAY_SIZE(tasks),
		.import_count = 2,
	};

	/* The first task can use RGA3/core0; the later fill still needs RGA2. */
	tasks[0].core = BIT(0);
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_pending_job_can_run_on_core_mask(&job,
								    BIT(0)));

	KUNIT_EXPECT_TRUE(test,
			  rk_rga_pending_job_can_run_on_core_mask(
				  &job, BIT(0) | BIT(2)));

	/* Available hardware of the right type must also match explicit cores. */
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_pending_job_can_run_on_core_mask(
				   &job, BIT(1) | BIT(2)));
}

static void rk_rga_mixed_task_hw_type_kunit(struct kunit *test)
{
	enum rk_rga_hw_type type = 0;
	u32 type_mask = 0;
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888),
		rk_rga_fill_task(0),
	};
	struct rk_rga_job job = {
		.tasks = tasks,
		.task_count = ARRAY_SIZE(tasks),
		.import_count = 2,
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	job.current_task = 1;
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);

	tasks[0].core = BIT(1);
	tasks[1].core = BIT(3);
	job.current_task = 0;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	job.current_task = 1;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);

	tasks[1].core = BIT(0);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
}

static void rk_rga_mixed_task_core_handoff_kunit(struct kunit *test)
{
	u32 type_mask = 0;
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888),
		rk_rga_fill_task(0),
	};
	struct rk_rga_job job = {
		.tasks = tasks,
		.task_count = ARRAY_SIZE(tasks),
		.import_count = 2,
	};
	struct rk_rga_hw *rga3;
	struct rk_rga_hw *rga2;
	struct rk_rga_hw *selected;
	struct rk_rga_task_exec *old_exec;
	LIST_HEAD(hw_list);

	rga3 = kunit_kzalloc(test, sizeof(*rga3), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga3);
	rga2 = kunit_kzalloc(test, sizeof(*rga2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga2);
	rga3->type = RK_RGA_HW_RGA3;
	rga3->core_mask = BIT(0);
	rga2->type = RK_RGA_HW_RGA2;
	rga2->core_mask = BIT(2);
	spin_lock_init(&rga3->job_lock);
	spin_lock_init(&rga2->job_lock);
	init_waitqueue_head(&rga3->idle);
	init_waitqueue_head(&rga2->idle);
	refcount_set(&rga3->refs, 2);
	refcount_set(&rga2->refs, 1);
	list_add_tail(&rga3->node, &hw_list);
	list_add_tail(&rga2->node, &hw_list);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);
	selected = rk_rga_find_best_hw_for_job(&hw_list, &job, type_mask, 0);
	KUNIT_ASSERT_PTR_EQ(test, selected, rga3);

	rk_rga_job_init_first_exec(&job);
	old_exec = job.current_exec;
	job.current_exec->hw = selected;
	job.current_exec->state = RK_RGA_TASK_EXEC_RETIRED;
	job.unmappable_hw_type_mask = RK_RGA_HW_TYPE_MASK_RGA2;
	rk_rga_job_release_hw(&job);
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job, 0));
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(&job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga3->refs), 1);
	KUNIT_EXPECT_EQ(test, job.current_task, 1U);
	KUNIT_EXPECT_EQ(test, job.unmappable_hw_type_mask, 0U);
	KUNIT_EXPECT_PTR_NE(test, job.current_exec, old_exec);
	KUNIT_EXPECT_EQ(test, old_exec->state,
			RK_RGA_TASK_EXEC_RETIRED);
	KUNIT_EXPECT_EQ(test, refcount_read(&old_exec->refs), 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&old_exec->job_link));

	tasks[1].core = BIT(2);
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);
	selected = rk_rga_find_best_hw_for_job(&hw_list, &job, type_mask, 0);
	KUNIT_EXPECT_PTR_EQ(test, selected, rga2);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga2->refs), 1);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(&job));
}

static void rk_rga_bitblt_hw_type_mask_kunit(struct kunit *test)
{
	enum rk_rga_hw_type type = 0;
	u32 type_mask = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task), 0);
	task.alpha_global_value = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	task.alpha_global_value = 0;
	task.uvhds_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	task.uvhds_mode = 0;
	task.uvvds_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	task.uvvds_mode = 0;
	task.line_draw_info.flag = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	memset(&task.line_draw_info, 0, sizeof(task.line_draw_info));
	task.clip.xmax = task.dst.x_offset + task.dst.act_w - 1;
	task.clip.ymax = task.dst.y_offset + task.dst.act_h - 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task), 0);
	task.clip.xmin = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	memset(&task.clip, 0, sizeof(task.clip));
	job.unmappable_hw_type_mask = RK_RGA_HW_TYPE_MASK_RGA2;
	type_mask = 0;
	KUNIT_EXPECT_EQ(test,
			rk_rga_job_sched_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA3);
	job.unmappable_hw_type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task.core = BIT(2);
	type_mask = 0;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);
	job.unmappable_hw_type_mask = RK_RGA_HW_TYPE_MASK_RGA2;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test,
			rk_rga_job_sched_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
	job.unmappable_hw_type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);

	task.core = BIT(1);
	type_mask = 0;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task.core = 0;
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA3);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_RGBA_8888);
	task.src.rd_mode = RK_RGA_RKFBC_MODE;
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(&job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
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

/*
 * GStreamer, FFmpeg and librga's own smoke test pass raw dma-buf fds, so their
 * 90/270-degree rotates reach the direct-fd preflight with the destination
 * window pre-swapped against a canvas-oriented vir. The preflight must un-swap
 * exactly where rk_rga2_decode_transform() reports rot_90, and nowhere else.
 */
static void rk_rga_direct_rotate_preswapped_dst_kunit(struct kunit *test)
{
	static const struct {
		__s32 sina;
		__s32 cosa;
	} orients[] = {
		{ 0, 65536 }, { 65536, 0 }, { 0, -65536 }, { -65536, 0 },
	};
	struct rk_rga2_transform transform;
	struct rga_req task;
	unsigned int i;

	/* mppvideodec rotation=90: NV12 320x240 onto a 256x144 BGRx canvas. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_BGRX_8888);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src = rk_rga_kunit_img(5, RK_RGA_FORMAT_YCBCR_420_SP, 320, 240);
	task.dst = rk_rga_kunit_img(6, RK_RGA_FORMAT_BGRX_8888, 256, 144);
	swap(task.dst.act_w, task.dst.act_h);
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
	task.sina = -65536;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);

	/* The window bound still holds where nothing rotates by 90. */
	task.sina = 0;
	task.cosa = -65536;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	task.rotate_mode = 0;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	/* Per-image rotate modes are left to the validators to refuse. */
	task.rotate_mode = 1;
	task.sina = 65536;
	task.dst.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	task.dst.rotate_mode = 0;
	/* A swapped canvas that is too small is still refused. */
	task.dst.vir_h = 143;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	task.dst.vir_h = 144;
	/* Only the destination is un-swapped. */
	swap(task.src.act_w, task.src.act_h);
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);

	/* vpp_rkrga crop+transpose: 960x540 at (160,90) onto 360x640/384. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src = rk_rga_kunit_img(14, RK_RGA_FORMAT_YCBCR_420_SP, 1920, 1088);
	task.src.x_offset = 160;
	task.src.y_offset = 90;
	task.src.act_w = 960;
	task.src.act_h = 540;
	task.dst = rk_rga_kunit_img(33, RK_RGA_FORMAT_YCBCR_420_SP, 384, 640);
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);

	for (i = 0; i < ARRAY_SIZE(orients); i++) {
		task.sina = orients[i].sina;
		task.cosa = orients[i].cosa;
		KUNIT_ASSERT_EQ(test,
				rk_rga2_decode_transform(&task, &transform), 0);
		KUNIT_EXPECT_EQ(test, rk_rga_task_rotates_90(&task),
				transform.rot_90);
	}
}

static void rk_rga_task_core_invalid_mask_kunit(struct kunit *test)
{
	const u32 invalid_core = RK_RGA_CORE_MASK | BIT(4);
	u32 type_mask;
	struct rga_req task;
	struct rk_rga_job *job;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->tasks = &task;
	job->task_count = 1;

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_BGRA_8888);
	task.core = invalid_core;
	job->import_count = 2;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task = rk_rga_fill_task(invalid_core);
	job->import_count = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task = (struct rga_req) {
		.render_mode = RK_RGA_RENDER_COLOR_PALETTE,
		.core = invalid_core,
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					16, 16),
		.palette_mode = 3,
	};
	job->import_count = 3;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task = (struct rga_req) {
		.render_mode = RK_RGA_RENDER_UPDATE_PALETTE,
		.core = invalid_core,
		.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					16, 16),
		.palette_mode = 3,
	};
	job->import_count = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
}

static void rk_rga_find_best_hw_for_job_kunit(struct kunit *test)
{
	struct rga_req *task;
	struct rga_req *tasks;
	struct rk_rga_job *active;
	struct rk_rga_job *job;
	struct rk_rga_hw *busy;
	struct rk_rga_hw *idle;
	struct rk_rga_hw *rga2_idle;
	struct rk_rga_hw *rga2_other;
	struct rk_rga_hw *selected;
	u32 rr_start;
	LIST_HEAD(hw_list);

	task = kunit_kzalloc(test, sizeof(*task), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, task);
	tasks = kunit_kcalloc(test, 2, sizeof(*tasks), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, active);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	busy = kunit_kzalloc(test, sizeof(*busy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, busy);
	idle = kunit_kzalloc(test, sizeof(*idle), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, idle);
	rga2_idle = kunit_kzalloc(test, sizeof(*rga2_idle), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga2_idle);
	rga2_other = kunit_kzalloc(test, sizeof(*rga2_other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga2_other);

	*task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	rk_rga_job_init(active);
	job->tasks = task;
	job->task_count = 1;
	busy->type = RK_RGA_HW_RGA3;
	busy->core_mask = BIT(0);
	busy->queued_jobs = 2;
	idle->type = RK_RGA_HW_RGA3;
	idle->core_mask = BIT(1);
	rga2_idle->type = RK_RGA_HW_RGA2;
	rga2_idle->core_mask = BIT(2);
	rga2_other->type = RK_RGA_HW_RGA2;
	rga2_other->core_mask = BIT(3);

	spin_lock_init(&busy->job_lock);
	spin_lock_init(&idle->job_lock);
	spin_lock_init(&rga2_idle->job_lock);
	spin_lock_init(&rga2_other->job_lock);
	list_add_tail(&busy->node, &hw_list);
	list_add_tail(&idle->node, &hw_list);
	list_add_tail(&rga2_idle->node, &hw_list);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_RGA3,
							0),
			    idle);

	/* On equal load RGA3 wins, whichever type probed first. */
	list_move(&rga2_idle->node, &hw_list);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    idle);
	list_move_tail(&rga2_idle->node, &hw_list);

	task->core = BIT(0);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    busy);

	task->core = BIT(1);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    idle);

	task->core = 0;
	active->current_exec->generation = 1;
	active->current_exec->state = RK_RGA_TASK_EXEC_SLOTTED;
	idle->active_ref.exec = active->current_exec;
	idle->active_ref.generation = 1;
	idle->queued_jobs = 3;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_RGA3,
							0),
			    busy);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    rga2_idle);

	task->core = BIT(3);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    NULL);

	task->core = BIT(2) | BIT(3);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    rga2_idle);

	task->core = BIT(0);
	busy->removing = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    NULL);
	busy->removing = false;
	busy->recovery_failed = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    NULL);
	/* A core paused for system sleep still takes work, to park it. */
	busy->recovery_failed = false;
	busy->suspended = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    busy);
	busy->resume_failed = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    NULL);
	busy->suspended = false;
	busy->resume_failed = false;

	tasks[0] = *task;
	tasks[0].core = BIT(0);
	tasks[1] = *task;
	tasks[1].core = BIT(1);
	busy->recovery_failed = false;
	job->tasks = tasks;
	job->task_count = 2;
	job->current_task = 1;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							0),
			    idle);

	job->tasks = task;
	job->task_count = 1;
	job->current_task = 0;
	task->core = 0;
	memset(&idle->active_ref, 0, sizeof(idle->active_ref));
	idle->queued_jobs = 0;
	memset(&busy->active_ref, 0, sizeof(busy->active_ref));
	busy->queued_jobs = 0;
	busy->removing = false;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_RGA3,
							0),
			    busy);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_RGA3,
							1),
			    idle);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_ALL,
							2),
			    busy);

	task->core = BIT(2) | BIT(3);
	list_add_tail(&rga2_other->node, &hw_list);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_RGA2,
							2),
			    rga2_idle);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw_for_job(&hw_list, job,
							RK_RGA_HW_TYPE_MASK_RGA2,
							3),
			    rga2_other);

	task->core = 0;
	rr_start = 0;
	selected = rk_rga_find_best_hw_for_job(&hw_list, job,
					       RK_RGA_HW_TYPE_MASK_RGA3,
					       rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, busy);
	rr_start = rk_rga_core_select_next(selected, rr_start);
	selected = rk_rga_find_best_hw_for_job(&hw_list, job,
					       RK_RGA_HW_TYPE_MASK_RGA3,
					       rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, idle);
	rr_start = rk_rga_core_select_next(selected, rr_start);
	selected = rk_rga_find_best_hw_for_job(&hw_list, job,
					       RK_RGA_HW_TYPE_MASK_RGA3,
					       rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, busy);
	rr_start = rk_rga_core_select_next(selected, rr_start);
	selected = rk_rga_find_best_hw_for_job(&hw_list, job,
					       RK_RGA_HW_TYPE_MASK_RGA3,
					       rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, idle);

	task->core = BIT(2) | BIT(3);
	rr_start = 2;
	selected = rk_rga_find_best_hw_for_job(&hw_list, job,
					       RK_RGA_HW_TYPE_MASK_RGA2,
					       rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, rga2_idle);
	rr_start = rk_rga_core_select_next(selected, rr_start);
	selected = rk_rga_find_best_hw_for_job(&hw_list, job,
					       RK_RGA_HW_TYPE_MASK_RGA2,
					       rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, rga2_other);
	rr_start = rk_rga_core_select_next(selected, rr_start);
	selected = rk_rga_find_best_hw_for_job(&hw_list, job,
					       RK_RGA_HW_TYPE_MASK_RGA2,
					       rr_start);
	KUNIT_EXPECT_PTR_EQ(test, selected, rga2_idle);
}

static void rk_rga_core_counter_kunit(struct kunit *test)
{
	atomic_t counters[RK_RGA_CORE_COUNTER_COUNT];
	atomic64_t total_ns[RK_RGA_CORE_COUNTER_COUNT];
	atomic64_t max_ns[RK_RGA_CORE_COUNTER_COUNT];
	struct rk_rga_hw hw = { .core_mask = BIT(1) };

	for (u32 i = 0; i < ARRAY_SIZE(counters); i++) {
		atomic_set(&counters[i], 0);
		atomic64_set(&total_ns[i], 0);
		atomic64_set(&max_ns[i], 0);
	}

	KUNIT_EXPECT_EQ(test, rk_rga_core_counter_index(BIT(0)), 0);
	KUNIT_EXPECT_EQ(test, rk_rga_core_counter_index(BIT(1)), 1);
	KUNIT_EXPECT_EQ(test, rk_rga_core_counter_index(BIT(2)), 2);
	KUNIT_EXPECT_EQ(test, rk_rga_core_counter_index(BIT(3)), 3);
	KUNIT_EXPECT_EQ(test, rk_rga_core_counter_index(0), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga_core_counter_index(BIT(0) | BIT(1)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga_core_counter_index(BIT(4)), -EINVAL);

	rk_rga_count_core(counters, &hw);
	rk_rga_count_core_ns(total_ns, &hw, 100, false);
	rk_rga_count_core_ns(max_ns, &hw, 7, true);
	rk_rga_count_core_ns(max_ns, &hw, 3, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&counters[0]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&counters[1]), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&counters[2]), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&counters[3]), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&total_ns[1]), 100LL);
	KUNIT_EXPECT_EQ(test, atomic64_read(&max_ns[1]), 7LL);

	hw.core_mask = BIT(4);
	rk_rga_count_core(counters, &hw);
	rk_rga_count_core_ns(total_ns, &hw, 1000, false);
	rk_rga_count_core_ns(max_ns, &hw, 1000, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&counters[1]), 1);
	KUNIT_EXPECT_EQ(test, atomic64_read(&total_ns[1]), 100LL);
	KUNIT_EXPECT_EQ(test, atomic64_read(&max_ns[1]), 7LL);
}

static void rk_rga_core_slot_reprobe_kunit(struct kunit *test)
{
	struct rk_rga_hw *fixture;
	struct rk_rga_hw *rga3_0;
	struct rk_rga_hw *rga3_1;
	struct rk_rga_hw *rga2_0;
	struct rk_rga_hw *rga2_1;
	LIST_HEAD(hw_list);

	fixture = kunit_kcalloc(test, 4, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	rga3_0 = &fixture[0];
	rga3_1 = &fixture[1];
	rga2_0 = &fixture[2];
	rga2_1 = &fixture[3];
	rga3_0->type = RK_RGA_HW_RGA3;
	rga3_0->core_mask = BIT(0);
	rga3_1->type = RK_RGA_HW_RGA3;
	rga3_1->core_mask = BIT(1);
	rga2_0->type = RK_RGA_HW_RGA2;
	rga2_0->core_mask = BIT(2);
	rga2_1->type = RK_RGA_HW_RGA2;
	rga2_1->core_mask = BIT(3);
	list_add_tail(&rga3_0->node, &hw_list);
	list_add_tail(&rga3_1->node, &hw_list);
	list_add_tail(&rga2_0->node, &hw_list);
	list_add_tail(&rga2_1->node, &hw_list);

	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA3), 0U);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA2), 0U);

	list_del_init(&rga3_0->node);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA3),
			BIT(0));
	list_del_init(&rga2_0->node);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA2),
			BIT(2));
}

static void rk_rga_priority_enqueue_kunit(struct kunit *test)
{
	struct rk_rga_hw hw = { };
	struct rk_rga_job *fixture;
	struct rk_rga_job *low;
	struct rk_rga_job *default_prio;
	struct rk_rga_job *high;
	struct rk_rga_job *equal;
	struct rk_rga_job *pos;

	fixture = kunit_kcalloc(test, 4, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	low = &fixture[0];
	default_prio = &fixture[1];
	high = &fixture[2];
	equal = &fixture[3];
	low->priority = 1;
	high->priority = 3;
	equal->priority = 2;
	INIT_LIST_HEAD(&hw.job_queue);
	INIT_LIST_HEAD(&low->node);
	INIT_LIST_HEAD(&default_prio->node);
	INIT_LIST_HEAD(&high->node);
	INIT_LIST_HEAD(&equal->node);

	rk_rga_hw_enqueue_job_locked(&hw, low);
	rk_rga_hw_enqueue_job_locked(&hw, default_prio);
	rk_rga_hw_enqueue_job_locked(&hw, high);
	rk_rga_hw_enqueue_job_locked(&hw, equal);

	KUNIT_EXPECT_EQ(test, hw.queued_jobs, 4U);
	pos = list_first_entry(&hw.job_queue, struct rk_rga_job, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, high);
	pos = list_next_entry(pos, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, low);
	pos = list_next_entry(pos, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, equal);
	pos = list_next_entry(pos, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, default_prio);

	KUNIT_EXPECT_EQ(test, low->priority, 2);
	KUNIT_EXPECT_EQ(test, default_prio->priority, 2);
	KUNIT_EXPECT_EQ(test, equal->priority, 2);
}

static void rk_rga_iommu_fault_generation_kunit(struct kunit *test)
{
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec_ref fault = {};
	struct rk_rga_task_exec *taken;
	struct rk_rga_hw *hw;
	struct rk_rga_job *target;
	struct rk_rga_job *replacement;
	unsigned long flags;
	bool matches;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	spin_lock_init(&hw->job_lock);
	init_waitqueue_head(&hw->idle);
	mutex_init(&hw->run_lock);
	INIT_LIST_HEAD(&hw->iommu_fault_events);
	/* A job embeds work items, so it cannot live on the stack. */
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	replacement = kunit_kzalloc(test, sizeof(*replacement), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, replacement);
	rk_rga_job_init(target);
	rk_rga_job_init(replacement);

	hw->activation_generation_seq = U64_MAX;
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, target->current_exec));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, target->current_exec);
	KUNIT_EXPECT_EQ(test, hw->active_ref.generation, 1ULL);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, target->current_exec->iommu_fault_seen);
	KUNIT_EXPECT_TRUE(test, target->current_exec->iommu_fault_work_pending);
	KUNIT_EXPECT_EQ(test,
			rk_rga_task_exec_terminal_result(target->current_exec, 0),
			-EIO);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_take_iommu_fault_ref(hw, &fault));
	KUNIT_EXPECT_FALSE(test, target->current_exec->iommu_fault_work_pending);
	spin_lock_irqsave(&hw->job_lock, flags);
	matches = rk_rga_hw_iommu_fault_matches_locked(hw, &fault);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_EXPECT_TRUE(test, matches);
	KUNIT_EXPECT_PTR_EQ(test, taken, target->current_exec);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&claim));

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, replacement->current_exec));
	matches = rk_rga_hw_iommu_fault_matches_locked(hw, &fault);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_FALSE(test, matches);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&fault));

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_ASSERT_NOT_NULL(test, taken);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&claim));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(target));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(replacement));
}

static void rk_rga_reset_failure_retains_active_kunit(struct kunit *test)
{
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec_ref fault = {};
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec *taken;
	struct rk_rga_hw *hw;
	struct rk_rga_job *target;
	unsigned long flags;
	bool quarantined = false;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	spin_lock_init(&hw->job_lock);
	mutex_init(&hw->run_lock);
	INIT_LIST_HEAD(&hw->iommu_fault_events);
	/* A job embeds work items, so it cannot live on the stack. */
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	rk_rga_job_init(target);
	hw->activation_generation_seq = 6;
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, target->current_exec));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_mark_iommu_fault(hw));
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_take_iommu_fault_ref(hw, &fault));
	KUNIT_EXPECT_FALSE(test, target->current_exec->iommu_fault_work_pending);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (taken == target->current_exec)
		quarantined = rk_rga_task_exec_retire_engine(
			hw, &claim, -EIO, false, &retirement);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_PTR_EQ(test, taken, target->current_exec);
	KUNIT_ASSERT_TRUE(test, quarantined);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, target->current_exec);
	KUNIT_EXPECT_EQ(test, hw->active_ref.generation, 7ULL);
	KUNIT_EXPECT_EQ(test, target->current_exec->state,
			RK_RGA_TASK_EXEC_QUARANTINED);
	KUNIT_EXPECT_PTR_EQ(test, retirement.job, target);
	KUNIT_EXPECT_EQ(test, retirement.result, -EIO);
	KUNIT_EXPECT_EQ(test, retirement.disposition,
			RK_RGA_RETIRE_QUARANTINED);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_empty(&claim));
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_take_iommu_fault_ref(hw, &claim));

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_ASSERT_NOT_NULL(test, taken);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&claim));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&fault));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(target));
}

static void rk_rga_abort_reset_failure_retains_dma_kunit(struct kunit *test)
{
	static const struct rk_rga_hw_match match = { .name = "kunit" };
	struct rk_rga_job_mapping mapping = {};
	struct rk_rga_service *rga;
	struct rk_rga_hw *hw;
	struct rk_rga_job *job;
	struct device *dev;
	int ret;

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);

	device_initialize(dev);
	dev->release = rk_rga_kunit_device_release;
	KUNIT_ASSERT_EQ(test, dev_set_name(dev, "rga-rewrite-kunit"), 0);
	mutex_init(&hw->run_lock);
	spin_lock_init(&hw->job_lock);
	init_waitqueue_head(&hw->idle);
	INIT_LIST_HEAD(&hw->job_queue);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_rga_hw_timeout_work);
	hw->dev = dev;
	hw->rga = rga;
	hw->match = &match;
	hw->regs_live_count = 1;
	hw->kunit_recovery_reset_result = -ETIMEDOUT;
	refcount_set(&hw->refs, 3);

	rk_rga_job_init(job);
	job->current_exec->hw = hw;
	job->rga = rga;
	job->exec_storage.mappings = &mapping;
	job->exec_storage.mapping_count = 1;
	job->exec_storage.userptr_device_owned = true;
	mutex_lock(&hw->run_lock);
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, job->current_exec));
	spin_unlock_irq(&hw->job_lock);
	mutex_unlock(&hw->run_lock);

	ret = rk_rga_hw_abort_jobs(hw, -ENODEV);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, job->current_exec);
	KUNIT_EXPECT_EQ(test, job->current_exec->state,
			RK_RGA_TASK_EXEC_QUARANTINED);
	KUNIT_EXPECT_PTR_EQ(test, job->exec_storage.mappings, &mapping);
	KUNIT_EXPECT_EQ(test, job->exec_storage.mapping_count, 1U);
	KUNIT_EXPECT_TRUE(test, job->exec_storage.userptr_device_owned);
	KUNIT_EXPECT_EQ(test, hw->regs_live_count, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 3);
	KUNIT_EXPECT_FALSE(test, job->done);

	/* Stack-backed mapping is intentionally retained only for this check. */
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_PTR_EQ(test,
			    rk_rga_hw_take_active_locked(hw, &hw->timeout_ref),
			    job->current_exec);
	spin_unlock_irq(&hw->job_lock);
	job->exec_storage.mappings = NULL;
	job->exec_storage.mapping_count = 0;
	job->exec_storage.userptr_device_owned = false;
	job->current_exec->hw = NULL;
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(job->current_exec));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_task_exec_ref_put(&hw->timeout_ref));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(job));
	put_device(dev);
}

static void rk_rga_timeout_target_replacement_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw;
	struct rk_rga_job *target;
	struct rk_rga_job *replacement;
	int ret;

	/* timeout_work uses INIT_DELAYED_WORK(), so keep its owner off-stack. */
	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->type = RK_RGA_HW_RGA3;
	hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	hw->regs = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)hw->regs);
	spin_lock_init(&hw->job_lock);
	init_waitqueue_head(&hw->idle);
	mutex_init(&hw->run_lock);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_rga_hw_timeout_work);
	ret = kunit_add_action_or_reset(test,
					rk_rga_kunit_cancel_delayed_work,
					&hw->timeout_work);
	KUNIT_ASSERT_EQ(test, ret, 0);
	/* A job embeds work items, so it cannot live on the stack. */
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	replacement = kunit_kzalloc(test, sizeof(*replacement), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, replacement);
	rk_rga_job_init(target);
	rk_rga_job_init(replacement);
	mutex_lock(&hw->run_lock);
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, replacement->current_exec));
	spin_unlock_irq(&hw->job_lock);
	mutex_unlock(&hw->run_lock);
	/*
	 * An old execution from another dispatch must not consume the current
	 * slot.  The typed reference keeps that stale identity alive long enough
	 * for the worker to reject it without dereferencing recycled storage.
	 */
	target->current_exec->generation = 1;
	KUNIT_ASSERT_TRUE(test, rk_rga_task_exec_ref_get(
					&hw->timeout_ref, target->current_exec));

	rk_rga_hw_timeout_work(&hw->timeout_work.work);

	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);
	/* Every typed execution reference pins its job: the slot holds one. */
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);

	KUNIT_ASSERT_EQ(test, rk_rga_hw_schedule_timeout(
					hw, replacement->current_exec), 0);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_EQ(test, hw->timeout_ref.generation,
			replacement->current_exec->generation);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/* An expiry left over from the last task leaves the armed one alone. */
	rk_rga_hw_timeout_work(&hw->timeout_work.work);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/* Nor does an interrupt latched before the task was started retire it. */
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_task_exec_ref_clone(&hw->irq_ref,
							   &hw->active_ref));
	spin_unlock_irq(&hw->job_lock);
	replacement->current_exec->irq_seen = true;
	replacement->current_exec->irq_result = -EFAULT;
	rk_rga_task_exec_forget_irq(hw, replacement->current_exec);
	KUNIT_EXPECT_EQ(test, replacement->current_exec->irq_result, 0);
	KUNIT_EXPECT_EQ(test, rk_rga_irq_thread(0, hw), IRQ_HANDLED);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_PTR_EQ(test, hw->irq_ref.exec, NULL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	rk_rga_hw_cancel_timeout_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);

	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_PTR_EQ(test,
			    rk_rga_hw_take_active_locked(hw, &hw->timeout_ref),
			    replacement->current_exec);
	spin_unlock_irq(&hw->job_lock);
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_task_exec_retire(replacement->current_exec));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_task_exec_ref_put(&hw->timeout_ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 1);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(target));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_job_release_exec_storage(replacement));
	kunit_release_action(test, rk_rga_kunit_cancel_delayed_work,
			     &hw->timeout_work);
}

static void rk_rga_iommu_fault_match_kunit(struct kunit *test)
{
	struct rk_rga_iommu_fault_match_fixture {
		struct iommu_domain domain0;
		struct iommu_domain domain1;
		struct iommu_domain domain2;
		struct device_node node0;
		struct device_node node1;
		struct device_node node2;
		struct device iommu_dev;
		struct device unknown_dev;
		struct rk_rga_hw hw0;
		struct rk_rga_hw hw1;
		struct rk_rga_hw hw2;
	} *fixture;
	struct device *iommu_dev;
	struct rk_rga_hw *hw0;
	struct rk_rga_hw *hw1;
	struct rk_rga_hw *hw2;
	LIST_HEAD(fault_hws);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);

	iommu_dev = &fixture->iommu_dev;
	iommu_dev->of_node = &fixture->node1;

	hw0 = &fixture->hw0;
	hw0->iommu_domain = &fixture->domain0;
	hw0->iommu_node = &fixture->node0;
	hw1 = &fixture->hw1;
	hw1->iommu_domain = &fixture->domain0;
	hw1->iommu_node = &fixture->node1;
	hw2 = &fixture->hw2;
	hw2->iommu_domain = &fixture->domain1;
	hw2->iommu_node = &fixture->node1;

	INIT_LIST_HEAD(&hw0->fault_node);
	INIT_LIST_HEAD(&hw1->fault_node);
	INIT_LIST_HEAD(&hw2->fault_node);
	list_add_tail(&hw0->fault_node, &fault_hws);
	list_add_tail(&hw1->fault_node, &fault_hws);
	list_add_tail(&hw2->fault_node, &fault_hws);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    hw1);

	iommu_dev->of_node = &fixture->node2;
	hw0->dev = iommu_dev;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    hw0);

	fixture->unknown_dev.of_node = &fixture->node2;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       &fixture->unknown_dev),
			    NULL);

	iommu_dev->of_node = &fixture->node1;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain1,
						       iommu_dev),
			    hw2);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       NULL),
			    hw0);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain2,
						       iommu_dev),
			    NULL);
}

static void rk_rga_iommu_refresh_kunit(struct kunit *test)
{
	static const struct rk_rga_hw_match match = { .name = "kunit" };
	struct rk_rga_service *rga;
	struct iommu_domain domain = {};
	struct rk_rga_hw hw = {
		.match = &match,
	};

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw.rga = rga;
	mutex_init(&hw.run_lock);
	spin_lock_init(&hw.job_lock);
	atomic_set(&rga->iommu_refresh_count, 0);
	atomic_set(&rga->recovery_failure_count, 0);

	/* A core without translation has nothing to restore after a reset. */
	mutex_lock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_refresh_iommu(&hw), 0);
	rk_rga_hw_restore_iommu_after_reset(&hw);
	mutex_unlock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->iommu_refresh_count), 0);
	KUNIT_EXPECT_FALSE(test, hw.recovery_failed);

	/*
	 * The fixture core has no struct device, so no Rockchip MMU serves it
	 * and the provider refuses the restore.  A restore that fails must not
	 * be counted, and must quarantine the core instead of leaving it
	 * startable behind an MMU that may not translate.
	 */
	hw.iommu_domain = &domain;
	mutex_lock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_refresh_iommu(&hw), -ENODEV);
	KUNIT_EXPECT_FALSE(test, hw.recovery_failed);
	rk_rga_hw_restore_iommu_after_reset(&hw);
	mutex_unlock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->iommu_refresh_count), 0);
	KUNIT_EXPECT_TRUE(test, hw.recovery_failed);
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(&hw));
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->recovery_failure_count), 1);
}

static void rk_rga_ffmpeg_rga3_profiles_kunit(struct kunit *test)
{
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YUYV_422,
					 RK_RGA_FORMAT_BGRA_8888);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	rk_rga_kunit_img_10b_stride(&task.src);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_BGRA_8888);
	/*
	 * A faithful librga 90-degree transpose writes a portrait canvas
	 * and submits the destination window pre-swapped.
	 */
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    720, 1280);
	task.rotate_mode = 1;
	task.sina = 65536;
	swap(task.dst.act_w, task.dst.act_h);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
}

static void rk_rga_gstreamer_legacy_convert_profiles_kunit(struct kunit *test)
{
	u32 rga3_cmd[RK_RGA3_CMD_REG_COUNT] = { };
	u32 rga2_cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task;
	struct rk_rga_job job;
	u32 ctrl;

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_BGRX_8888,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_BGRX_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    640, 360);
	job = (struct rk_rga_job) {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = rga3_cmd,
		.exec_storage.cmd_size = sizeof(rga3_cmd),
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	ctrl = rga3_cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);

	memset(rga3_cmd, 0, sizeof(rga3_cmd));
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_BGRX_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRX_8888,
				    360, 640);
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	/* librga submits the 90-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);
	type = 0;
	job = (struct rk_rga_job) {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = rga3_cmd,
		.exec_storage.cmd_size = sizeof(rga3_cmd),
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	ctrl = rga3_cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_P,
					 RK_RGA_FORMAT_BGRA_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_P, 640, 360);
	task.src.v_addr = 0x10180000;
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    640, 360);
	type = 0;
	job = (struct rk_rga_job) {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = rga2_cmd,
		.exec_storage.cmd_size = sizeof(rga2_cmd),
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
}

struct rk_rga_gstreamer_format_case {
	u32 src_format;
	u32 dst_format;
	enum rk_rga_hw_type expected_type;
	bool rotate_90;
	bool expect_y2r;
	bool expect_r2y;
	bool expect_src_yuv10_compact;
};

static bool rk_rga_kunit_format_is_planar_yuv(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_422_P:
	case RK_RGA_FORMAT_YCRCB_422_P:
	case RK_RGA_FORMAT_YCBCR_420_P:
	case RK_RGA_FORMAT_YCRCB_420_P:
		return true;
	default:
		return false;
	}
}

static void
rk_rga_gstreamer_legacy_convert_matrix_case(struct kunit *test,
			const struct rk_rga_gstreamer_format_case *profile)
{
	u32 rga3_cmd[RK_RGA3_CMD_REG_COUNT] = { };
	u32 rga2_cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task;
	struct rk_rga_job job;
	u32 ctrl;
	int ret;

	task = rk_rga_ffmpeg_bitblt_task(profile->src_format,
					 profile->dst_format);
	task.src = rk_rga_kunit_img(0x10000000, profile->src_format,
				    640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, profile->dst_format,
				    profile->rotate_90 ? 360 : 640,
				    profile->rotate_90 ? 640 : 360);
	if (profile->rotate_90 &&
	    (profile->dst_format == RK_RGA_FORMAT_RGB_888 ||
	     profile->dst_format == RK_RGA_FORMAT_BGR_888))
		task.dst.vir_w = 368;
	if (rk_rga_format_is_yuv10(profile->src_format))
		rk_rga_kunit_img_10b_stride(&task.src);
	if (rk_rga_format_is_yuv10(profile->dst_format))
		rk_rga_kunit_img_10b_stride(&task.dst);
	if (rk_rga_kunit_format_is_planar_yuv(profile->src_format))
		task.src.v_addr = 0x10180000;
	if (rk_rga_kunit_format_is_planar_yuv(profile->dst_format))
		task.dst.v_addr = 0x20180000;
	if (profile->rotate_90) {
		task.rotate_mode = 1;
		task.sina = 65536;
		task.cosa = 0;
		/*
		 * librga's HAL_TRANSFORM_ROT_90 conversion submits the
		 * destination window pre-swapped (act_w carries the canvas
		 * height) while the vir strides stay in canvas orientation.
		 */
		swap(task.dst.act_w, task.dst.act_h);
	}

	job = (struct rk_rga_job) {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = profile->expected_type == RK_RGA_HW_RGA3 ?
			     rga3_cmd : rga2_cmd,
		.exec_storage.cmd_size = profile->expected_type == RK_RGA_HW_RGA3 ?
			    sizeof(rga3_cmd) : sizeof(rga2_cmd),
	};

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, profile->expected_type);

	if (profile->expected_type == RK_RGA_HW_RGA3)
		ret = rk_rga3_emit_simple_bitblt(&job);
	else
		ret = rk_rga2_emit_simple_bitblt(&job);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	if (profile->expected_type != RK_RGA_HW_RGA3)
		return;

	ctrl = rga3_cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_Y2R_EN),
			!!profile->expect_y2r);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_R2Y_EN),
			!!profile->expect_r2y);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_ROT),
			!!profile->rotate_90);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_YUV10_COMPACT),
			!!profile->expect_src_yuv10_compact);
}

static void rk_rga_gstreamer_legacy_format_matrix_kunit(struct kunit *test)
{
	static const struct rk_rga_gstreamer_format_case profiles[] = {
		{
			.src_format = RK_RGA_FORMAT_BGR_565,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_RGB_888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGR_888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_RGBA_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGRA_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_RGBX_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGRX_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGRX_8888,
			.dst_format = RK_RGA_FORMAT_BGRX_8888,
			.expected_type = RK_RGA_HW_RGA3,
			.rotate_90 = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_422_SP,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP_10B,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP_10B,
			.dst_format = RK_RGA_FORMAT_YCBCR_422_SP,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_BGR_565,
			.expected_type = RK_RGA_HW_RGA3,
			.rotate_90 = true,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_SP,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expected_type = RK_RGA_HW_RGA3,
			.rotate_90 = true,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP,
			.dst_format = RK_RGA_FORMAT_BGR_888,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_422_SP,
			.dst_format = RK_RGA_FORMAT_RGBA_8888,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_BGRA_8888,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_RGBX_8888,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_BGRX_8888,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP_10B,
			.dst_format = RK_RGA_FORMAT_BGRX_8888,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_y2r = true,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP_10B,
			.dst_format = RK_RGA_FORMAT_BGRA_8888,
			.expected_type = RK_RGA_HW_RGA3,
			.expect_y2r = true,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_P,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA2,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_P,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_type = RK_RGA_HW_RGA2,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_P,
			.expected_type = RK_RGA_HW_RGA2,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_SP,
			.dst_format = RK_RGA_FORMAT_YCRCB_420_P,
			.expected_type = RK_RGA_HW_RGA2,
		},
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(profiles); i++)
		rk_rga_gstreamer_legacy_convert_matrix_case(test,
							    &profiles[i]);
}

struct rk_rga_rknn_case {
	u32 src_format;
	u32 dst_format;
	u16 src_w;
	u16 src_h;
	u16 src_x;
	u16 src_y;
	u16 src_vir_w;
	u16 src_vir_h;
	u16 dst_w;
	u16 dst_h;
	u16 dst_x;
	u16 dst_y;
	u16 dst_vir_w;
	u16 dst_vir_h;
	bool expect_y2r;
	bool expect_r2y;
	u32 expected_wr_stride_bytes;
	u32 expected_wr_uv_stride_bytes;
};

static void
rk_rga_rknn_preprocess_profile_case(struct kunit *test,
				    const struct rk_rga_rknn_case *profile)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(profile->src_format,
					  profile->dst_format);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u16 src_w = profile->src_w ?: 80;
	u16 src_h = profile->src_h ?: 80;
	u16 src_vir_w = profile->src_vir_w ?: src_w;
	u16 src_vir_h = profile->src_vir_h ?: src_h;
	u16 dst_w = profile->dst_w ?: 80;
	u16 dst_h = profile->dst_h ?: 80;
	u16 dst_vir_w = profile->dst_vir_w ?: dst_w;
	u16 dst_vir_h = profile->dst_vir_h ?: dst_h;
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, profile->src_format,
				    src_w, src_h);
	task.src.vir_w = src_vir_w;
	task.src.vir_h = src_vir_h;
	task.dst = rk_rga_kunit_img(0x20000000, profile->dst_format,
				    dst_w, dst_h);
	task.src.x_offset = profile->src_x;
	task.src.y_offset = profile->src_y;
	task.dst.x_offset = profile->dst_x;
	task.dst.y_offset = profile->dst_y;
	task.dst.vir_w = dst_vir_w;
	task.dst.vir_h = dst_vir_h;
	task.yuv2rgb_mode = profile->expect_y2r || profile->expect_r2y;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_Y2R_EN),
			!!profile->expect_y2r);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_R2Y_EN),
			!!profile->expect_r2y);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_OFF_OFFSET),
			(u32)profile->src_x | ((u32)profile->src_y << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			(u32)dst_w | ((u32)dst_h << 16));
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2,
			profile->expected_wr_stride_bytes);
	if (profile->expected_wr_uv_stride_bytes) {
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
				lower_32_bits(task.dst.uv_addr));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2,
				profile->expected_wr_uv_stride_bytes);
	}
}

static void rk_rga_rknn_preprocess_profiles_kunit(struct kunit *test)
{
	static const struct rk_rga_rknn_case profiles[] = {
		{
			.src_format = RK_RGA_FORMAT_RGB_888,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expected_wr_stride_bytes = 80U * 3U,
		}, {
			.src_format = RK_RGA_FORMAT_RGB_888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expect_r2y = true,
			.expected_wr_stride_bytes = 80U,
			.expected_wr_uv_stride_bytes = 80U,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expect_y2r = true,
			.expected_wr_stride_bytes = 80U * 3U,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_SP,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expect_y2r = true,
			.expected_wr_stride_bytes = 80U * 3U,
		}, {
			.src_format = RK_RGA_FORMAT_RGBA_8888,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.src_w = 80,
			.src_h = 80,
			.src_x = 8,
			.src_y = 6,
			.src_vir_w = 96,
			.src_vir_h = 96,
			.dst_w = 80,
			.dst_h = 72,
			.dst_x = 12,
			.dst_y = 8,
			.dst_vir_w = 96,
			.dst_vir_h = 96,
			.expected_wr_stride_bytes = 96U * 3U,
		},
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(profiles); i++)
		rk_rga_rknn_preprocess_profile_case(test, &profiles[i]);
}

static void rk_rga_gstreamer_legacy_rotation_extrema_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_BGRX_8888,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_BGRX_8888,
				    640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    320, 180);
	task.rotate_mode = 1;
	task.sina = 0;
	task.cosa = -65536;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YMIRROR);

	memset(cmd, 0, sizeof(cmd));
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_BGRX_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRX_8888,
				    360, 640);
	task.rotate_mode = 1;
	task.sina = -65536;
	task.cosa = 0;
	/* librga submits the 270-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YMIRROR);
}

static void rk_rga3_librga_resize_interp_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	const struct rk_rga_task_plan *plan;
	enum rk_rga_hw_type type = 0;
	struct rk_rga_hw *hw;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 ctrl;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	task.yuv2rgb_mode = 0;
	task.interp.horiz = RK_RGA2_INTERP_LINEAR;
	task.interp.verti = RK_RGA2_INTERP_LINEAR;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ENABLE);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_HOR_BY);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_HOR_UP);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_VER_BY);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_VER_UP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SCL_FAC_OFFSET / 4],
			0xaa97aaa0U);

	/*
	 * The exact command words above are an independent golden.  Pin the
	 * execution as a scheduled fixture, mutate the raw request, and prove a
	 * second emission still consumes the already-published immutable plan.
	 */
	plan = rk_rga_task_exec_plan(&job.exec_storage);
	KUNIT_ASSERT_NOT_NULL(test, plan);
	KUNIT_EXPECT_EQ(test, plan->hw_type,
			(enum rk_rga_hw_type)RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, plan->src.act_w, (__u16)1920);
	KUNIT_EXPECT_EQ(test, plan->dst.act_w, (__u16)1280);
	job.exec_storage.hw = hw;
	task.src.act_w = 640;
	task.interp.horiz = RK_RGA2_INTERP_BICUBIC;
	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1920U | (1080U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SCL_FAC_OFFSET / 4],
			0xaa97aaa0U);
}

static void rk_rga3_librga_drm_abgr_copy_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, 0x8));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, 2));
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			1280U);

	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x6));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 2));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			1280U);
}

static void rk_rga3_librga_copy_splice_task_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	struct rga_req *tasks;
	struct rk_rga_job job = {
		.task_count = 2,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	enum rk_rga_hw_type type = 0;

	tasks = kunit_kcalloc(test, job.task_count, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	tasks[0] = rk_rga_librga_splice_task(0x10000000, 0);
	tasks[1] = rk_rga_librga_splice_task(0x30000000, 1280);
	job.tasks = tasks;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_Y_BASE_OFFSET),
			lower_32_bits(0x10000000));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(0x20000000));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			2560U);

	memset(cmd, 0, sizeof(cmd));
	rk_rga_job_current_exec(&job)->cmd_ready = false;
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job, 0));
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_Y_BASE_OFFSET),
			lower_32_bits(0x30000000));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			1280U | (720U << 16));
	rk_rga3_kunit_expect_placed(test, cmd, &tasks[1].dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			2560U);
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_advance_task(&job, 0));

	rk_rga_kunit_free_execs(&job);
}

static void rk_rga3_multitask_emit_clears_stale_regs_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	struct rk_rga_hw *hw;
	struct rga_req *tasks;
	struct rk_rga_job job = {
		.task_count = 2,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	tasks = kunit_kcalloc(test, job.task_count, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	hw->type = RK_RGA_HW_RGA3;
	tasks[0] =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	tasks[1] = rk_rga_librga_splice_task(0x40000000, 0);
	job.tasks = tasks;

	tasks[0].src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720);
	tasks[0].dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720);
	tasks[0].pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720);
	tasks[0].bsfilter_flag = 1;
	tasks[0].alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	tasks[0].PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	tasks[0].feature.global_alpha_en = true;
	tasks[0].fg_global_alpha = 0xff;
	tasks[0].bg_global_alpha = 0xff;
	tasks[0].yuv2rgb_mode = 0;

	/* Dispatch publishes each task's plan before it emits. */
	KUNIT_ASSERT_EQ(test, rk_rga_task_plan_build(&job, hw->type), 0);
	KUNIT_EXPECT_EQ(test, rk_rga_job_emit_cmd(hw, &job), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);
	KUNIT_EXPECT_NE(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4], 0U);
	KUNIT_EXPECT_NE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4], 0U);

	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job, 0));
	KUNIT_ASSERT_EQ(test, rk_rga_task_plan_build(&job, hw->type), 0);
	KUNIT_EXPECT_EQ(test, rk_rga_job_emit_cmd(hw, &job), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(0x40000000));

	rk_rga_kunit_free_execs(&job);
}

static void rk_rga3_librga_translate_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 stride_bytes;

	task.src.act_w = 1620;
	task.src.act_h = 780;
	task.src.vir_w = 1920;
	task.src.vir_h = 1080;
	task.dst.act_w = 1620;
	task.dst.act_h = 780;
	task.dst.vir_w = 1920;
	task.dst.vir_h = 1080;
	task.dst.x_offset = 300;
	task.dst.y_offset = 300;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, stride_bytes, 1920U * 4U);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_SRC_SIZE_OFFSET),
			1620U | (780U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
			1620U | (780U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			1620U | (780U << 16));
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1920, 1080);
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 320;
	task.dst.y_offset = 180;
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_VIR_STRIDE_OFFSET) << 2,
			640U * 4U);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_SRC_SIZE_OFFSET),
			640U | (360U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
			640U | (360U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			640U | (360U << 16));
	stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, stride_bytes, 1920U * 4U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
}

static void rk_rga3_librga_rotate_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    720, 1280);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	task.yuv2rgb_mode = 0;
	/* librga submits the 90-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ENABLE);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_YMIRROR);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			720U | (1280U << 16));
	/* The write window is canvas-oriented: 1280 wide, 720 tall. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
}

static void rk_rga3_librga_rotate_flip_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    720, 1280);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.rotate_mode = 1 | (4 << 4);
	task.sina = 65536;
	task.cosa = 0;
	task.yuv2rgb_mode = 0;
	/* librga submits the 90-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ENABLE);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YMIRROR);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			720U | (1280U << 16));
	/* The write window is canvas-oriented: 1280 wide, 720 tall. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
}

static void rk_rga3_librga_center_rotate_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 stride_bytes;
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst.x_offset = 437;
	task.dst.y_offset = 0;
	task.dst.act_w = 720;
	task.dst.act_h = 406;
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET);
	stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_OFF_OFFSET), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			406U | (720U << 16));
	KUNIT_EXPECT_EQ(test, stride_bytes, 1280U * 4U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
}

/*
 * The overlap_copy path (FBC destination with a non-zero offset) reads the
 * destination through WIN0 at 1:1 with no rotate flags of its own, so it must
 * be handed the canvas-oriented window even though the legacy 90/270 wire form
 * arrives pre-swapped.  Emitting the wire form here walks act_h rows down a
 * vir_h-row surface.  Both orientations carry ROT_BIT_ROT_90; 270 adds the
 * mirror bits, which must not change WIN0's geometry.
 */
static void rk_rga3_overlap_copy_rotate_emit_kunit(struct kunit *test)
{
	static const struct {
		const char *name;
		__s32 sina;
	} orientations[] = {
		{ "rot90", 65536 },
		{ "rot270", -65536 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(orientations); i++) {
		u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
		enum rk_rga_hw_type type = 0;
		struct rga_req task =
			rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
						  RK_RGA_FORMAT_RGBA_8888);
		struct rk_rga_job job = {
			.tasks = &task,
			.task_count = 1,
			.import_count = 2,
			.exec_storage.cmd_vaddr = cmd,
			.exec_storage.cmd_size = sizeof(cmd),
		};

		/* Source is the rotated rectangle: 600 wide, 1000 tall. */
		task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					    600, 1000);
		/* Destination canvas is 1280x720; the visible rectangle is
		 * 1000x600 at x=64, submitted pre-swapped as act_w=600,
		 * act_h=1000.
		 */
		task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					    1280, 720);
		task.dst.rd_mode = RK_RGA_FBC_MODE;
		task.dst.x_offset = 64;
		task.dst.y_offset = 0;
		task.dst.act_w = 600;
		task.dst.act_h = 1000;
		task.rotate_mode = 1;
		task.sina = orientations[i].sina;
		task.cosa = 0;
		task.yuv2rgb_mode = 0;

		KUNIT_EXPECT_EQ_MSG(test, rk_rga_job_hw_type(&job, &type), 0,
				    "%s", orientations[i].name);
		KUNIT_EXPECT_EQ_MSG(test, type, RK_RGA_HW_RGA3, "%s",
				    orientations[i].name);
		KUNIT_EXPECT_EQ_MSG(test, rk_rga3_emit_simple_bitblt(&job), 0,
				    "%s", orientations[i].name);
		KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

		/*
		 * Canvas orientation: 1000 wide by 600 tall.  The pre-fix
		 * emitter produced the transposed 600 | (1000 << 16) here.
		 */
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
				    1000U | (600U << 16), "%s",
				    orientations[i].name);
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
				    1000U | (600U << 16), "%s",
				    orientations[i].name);
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 64U,
				    "%s", orientations[i].name);
	}
}

static void rk_rga3_librga_flip_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.rotate_mode = 2;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ENABLE);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_YMIRROR);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_HOR_BY);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_VER_BY);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
}

static void rk_rga3_yuv422_rotate_policy_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YUYV_422,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
	};

	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	task.dst.act_w = 1080;
	task.dst.act_h = 1920;
	task.dst.vir_w = 1920;
	task.dst.vir_h = 1920;

	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);

	task.core = RK_RGA_CORE_RGA3_MASK;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
}

static void rk_rga3_librga_side_border_kunit(struct kunit *test)
{
	u32 rga3_cmd[RK_RGA3_CMD_REG_COUNT] = { };
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	struct rga_req *tasks;
	struct rk_rga_job job = {
		.task_count = 4,
		.import_count = 2,
		.exec_storage.cmd_vaddr = rga3_cmd,
		.exec_storage.cmd_size = sizeof(rga3_cmd),
	};
	struct rga_req *task;
	struct rk_rga_job *single_job;
	enum rk_rga_hw_type type;

	tasks = kunit_kcalloc(test, job.task_count, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	task = kunit_kzalloc(test, sizeof(*task), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, task);
	single_job = kunit_kzalloc(test, sizeof(*single_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, single_job);
	/*
	 * Border strips are 80 px wide inside a 320 px row: narrower windows
	 * are below RGA3's declared 68-pixel minimum and belong on RGA2.
	 */
	tasks[0] = rk_rga_librga_side_border_task(80, 0, 80, true, 0);
	tasks[1] = rk_rga_librga_side_border_task(160, 240, 80, true, 0);
	tasks[2] = rk_rga_librga_side_border_task(160, 0, 80, false, 0);
	tasks[3] = rk_rga_librga_side_border_task(80, 240, 80, false, 0);
	job.tasks = tasks;

	for (u32 i = 0; i < job.task_count; i++) {
		u32 win1_ctrl;
		bool reflect = tasks[i].rotate_mode == 2;

		memset(rga3_cmd, 0, sizeof(rga3_cmd));
		rk_rga_job_current_exec(&job)->cmd_ready = false;
		type = 0;

		KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
		KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
		KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
		KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);
		KUNIT_EXPECT_TRUE(test,
				  rga3_cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
				  RK_RGA3_WIN0_ENABLE);

		win1_ctrl = rga3_cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4];
		KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_ENABLE);
		KUNIT_EXPECT_EQ(test, !!(win1_ctrl & RK_RGA3_WIN0_XMIRROR),
				reflect);
		KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_YMIRROR);
		KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_ROT);
		KUNIT_EXPECT_EQ(test,
				rga3_cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4] &
				RK_RGA3_OVLP_MODE,
				FIELD_PREP(RK_RGA3_OVLP_MODE, 1));
		KUNIT_EXPECT_EQ(test, rga3_cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
				(u32)tasks[i].dst.x_offset |
				((u32)tasks[i].dst.y_offset << 16));
		KUNIT_EXPECT_EQ(test,
				rga3_cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
				(u32)tasks[i].dst.x_offset |
				((u32)tasks[i].dst.y_offset << 16));
		KUNIT_EXPECT_EQ(test,
				rga3_cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
				(u32)tasks[i].src.x_offset |
				((u32)tasks[i].src.y_offset << 16));
		KUNIT_EXPECT_EQ(test, rga3_cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
				lower_32_bits(tasks[i].dst.yrgb_addr));

		if (i + 1 < job.task_count)
			KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job,
									0));
		else
			KUNIT_EXPECT_FALSE(test, rk_rga_kunit_advance_task(&job,
									 0));
	}

	*task = rk_rga_librga_side_border_task(80, 240, 80, true, BIT(2));
	single_job->tasks = task;
	single_job->task_count = 1;
	single_job->import_count = 2;
	single_job->exec_storage.cmd_vaddr = cmd;
	single_job->exec_storage.cmd_size = sizeof(cmd);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(single_job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(single_job), 0);
	KUNIT_EXPECT_TRUE(test, single_job->exec_storage.cmd_ready);

	task->core = BIT(0);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(single_job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	/* Overlapping in-place source and destination windows stay rejected. */
	*task = rk_rga_librga_side_border_task(80, 100, 80, true, 0);
	single_job->exec_storage.cmd_ready = false;
	task->dst.x_offset = 100;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(single_job, &type),
			-EOPNOTSUPP);

	*task = rk_rga_librga_side_border_task(80, 240, 80, true, 0);
	task->dst.act_w = 40;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(single_job, &type),
			-EOPNOTSUPP);

	rk_rga_kunit_free_execs(&job);
}

static void rk_rga3_librga_padding_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	struct rga_req *tasks;
	struct rk_rga_job job = {
		.task_count = 4,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 stride_bytes;

	tasks = kunit_kcalloc(test, job.task_count, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	tasks[0] = rk_rga_librga_padding_task(0, 0, 64, true);
	tasks[1] = rk_rga_librga_padding_task(592, 784, 128, true);
	tasks[2] = rk_rga_librga_padding_task(656, 0, 64, false);
	tasks[3] = rk_rga_librga_padding_task(0, 784, 128, false);
	job.tasks = tasks;

	for (u32 i = 0; i < job.task_count; i++) {
		enum rk_rga_hw_type type = 0;
		u32 ctrl;
		bool reflect = tasks[i].rotate_mode == 3;

		memset(cmd, 0, sizeof(cmd));
		rk_rga_job_current_exec(&job)->cmd_ready = false;

		KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
		KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
		KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
		KUNIT_EXPECT_TRUE(test, rk_rga_job_current_exec(&job)->cmd_ready);

		ctrl = rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET);
		KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ENABLE);
		KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_YMIRROR),
				reflect);
		KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
		KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);
		KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_OFF_OFFSET),
				(u32)tasks[i].src.x_offset |
				((u32)tasks[i].src.y_offset << 16));
		KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
				1280U | ((u32)tasks[i].src.act_h << 16));
		KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
				1280U | ((u32)tasks[i].dst.act_h << 16));

		stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
		KUNIT_EXPECT_EQ(test, stride_bytes, 2048U * 4U);
		rk_rga3_kunit_expect_placed(test, cmd, &tasks[i].dst);

		if (i + 1 < job.task_count)
			KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job,
									0));
		else
			KUNIT_EXPECT_FALSE(test, rk_rga_kunit_advance_task(&job,
									 0));
	}

	rk_rga_kunit_free_execs(&job);
}

static void rk_rga2_compact_10bit_profile_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 src_info;

	rk_rga_kunit_img_10b_stride(&task.src);
	task.core = BIT(2);
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT, 0xa);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_YUV10_EN);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_YUV10_ROUND_EN);

	memset(cmd, 0, sizeof(cmd));
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1920, 1080);
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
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
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EINVAL);
	task.src.x_offset = 4;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	task.src.x_offset = 0;
	task.src.act_w = 1920;

	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.src.vir_w = 3840; /* 1920 incompact pixels, byte stride */
	job.exec_storage.cmd_ready = false;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP_10B);
	rk_rga_kunit_img_10b_stride(&task.dst);
	task.core = BIT(2);
	job.tasks = &task;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
}

static void rk_rga2_librga_interp_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 src_info;

	task.core = BIT(2);
	task.yuv2rgb_mode = 0;
	task.interp.horiz = RK_RGA2_INTERP_LINEAR;
	task.interp.verti = RK_RGA2_INTERP_LINEAR;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_HSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_HSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_VSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_VSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_HSD_MODE_SEL);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_VSD_MODE_SEL);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_X_FACTOR_OFFSET / 4],
			0x080017ffU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_Y_FACTOR_OFFSET / 4],
			0x080017ffU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			1919U | (1079U << 16));

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.interp.horiz = RK_RGA2_INTERP_BICUBIC;
	task.interp.verti = RK_RGA2_INTERP_BICUBIC;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_HSD_MODE_SEL);
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_VSD_MODE_SEL);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_X_FACTOR_OFFSET / 4],
			0xaaabU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_Y_FACTOR_OFFSET / 4],
			0xaaabU);
}

static void rk_rga2_librga_y400_uv_downsample_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_400,
					1920, 2160),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 1080),
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_src_base;
	u32 expected_dst_base;
	u32 src_info;
	u32 dst_info;

	task.src.act_h = 1080;
	task.src.y_offset = 1080;
	task.dst.act_h = 360;
	task.dst.y_offset = 720;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	expected_src_base = lower_32_bits(task.src.yrgb_addr +
					  (u64)task.src.y_offset *
					  task.src.vir_w);
	expected_dst_base = lower_32_bits(task.dst.yrgb_addr +
					  (u64)task.dst.y_offset *
					  task.dst.vir_w);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];

	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT,
			FIELD_PREP(RK_RGA2_SRC_FORMAT, 0x8));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x8));
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_HSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_HSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_VSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_VSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_HSD_MODE_SEL);
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_VSD_MODE_SEL);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			expected_src_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE1_OFFSET / 4],
			expected_src_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE2_OFFSET / 4],
			expected_src_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_dst_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			task.src.vir_w >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			task.dst.vir_w >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_X_FACTOR_OFFSET / 4],
			0xaaabU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_Y_FACTOR_OFFSET / 4],
			0x5556U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			1919U | (1079U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			1279U | (359U << 16));
}

static void rk_rga2_librga_gray256_cvtcolor_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 720),
		.yuv2rgb_mode = 1 << 2,
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 src_info;
	u32 dst_info;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];

	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT,
			FIELD_PREP(RK_RGA2_SRC_FORMAT, 0x0));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_CSC_MODE, 0U);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x8));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 1));
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_CSC_CLIP);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			(u32)task.src.vir_w);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			(u32)task.dst.vir_w >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			1279U | (719U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			1279U | (719U << 16));
}

static void rk_rga2_librga_y4_dither_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_Y4,
					1280, 720),
		.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
				  RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN,
		.dither_mode = 1,
		.yuv2rgb_mode = 1 << 2,
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 dst_info;

	task.gr_color.gr_x_r = 0x3210;
	task.gr_color.gr_x_g = 0x7654;
	task.gr_color.gr_y_r = (__s16)0xba98;
	task.gr_color.gr_y_g = (__s16)0xfedc;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x8));
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_DITHER_MODE,
			FIELD_PREP(RK_RGA2_DST_DITHER_MODE, 1));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			((u32)task.dst.vir_w / 2) >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT0_OFFSET / 4],
			0x76543210U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT1_OFFSET / 4],
			0xfedcba98U);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.format = RK_RGA_FORMAT_Y8;
	task.alpha_rop_flag = 0;
	task.dither_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);

	job.exec_storage.cmd_ready = false;
	memset(cmd, 0, sizeof(cmd));
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	task.yuv2rgb_mode = 3 << 2;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_FULL_CSC_EN);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 3));
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT0_OFFSET / 4],
			0x76543210U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT1_OFFSET / 4],
			0xfedcba98U);

	job.exec_storage.cmd_ready = false;
	memset(cmd, 0, sizeof(cmd));
	task.dst.format = RK_RGA_FORMAT_Y4;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_FULL_CSC_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
}

static void rk_rga2_librga_565_dither_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					80, 64),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_565,
					80, 64),
		.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN,
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 dst_info;

	/* librga's RGBA -> RGB565 copy: dither-down accepted and emitted. */
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_Y4_EN);

	/* BGR565 takes the same path. */
	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.dst.format = RK_RGA_FORMAT_BGR_565;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);

	/* Without the flag nothing is dithered. */
	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.alpha_rop_flag = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);

	/* Other flags on a 565 destination are still refused. */
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN | BIT(7);
	KUNIT_EXPECT_FALSE(test, rk_rga2_dither_flags_allowed(&task));

	/* The flag stays refused for a 32-bit destination. */
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;
	KUNIT_EXPECT_FALSE(test, rk_rga2_dither_flags_allowed(&task));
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
	KUNIT_EXPECT_TRUE(test, rk_rga2_task_uses_quantize(&task));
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

static int rk_rga2_check_scale_axis(u32 src, u32 dst, u8 interp);
static int rk_rga2_check_scale(const struct rga_req *task);
static int rk_rga2_scale_factor(u32 src, u32 dst, u8 interp, u32 *mode,
				u32 *factor, bool *filter, u32 *active_src);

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
	KUNIT_EXPECT_EQ(test, rk_rga2_scale_factor(1280, 80,
						   RK_RGA2_INTERP_LINEAR,
						   &mode, &factor, &filter,
						   &active), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale_axis(1280, 80,
						       RK_RGA2_INTERP_LINEAR),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale(&task), -EOPNOTSUPP);

	/* Just under 16x, both accept it. */
	KUNIT_EXPECT_EQ(test, rk_rga2_scale_factor(1279, 80,
						   RK_RGA2_INTERP_LINEAR,
						   &mode, &factor, &filter,
						   &active), 0);
	KUNIT_EXPECT_EQ(test, rk_rga2_check_scale_axis(1279, 80,
						       RK_RGA2_INTERP_LINEAR),
			0);

	/* The average filter keeps the BSP's exact-16x acceptance. */
	KUNIT_EXPECT_EQ(test, rk_rga2_scale_factor(1280, 80, 0, &mode,
						   &factor, &filter, &active),
			0);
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
	KUNIT_EXPECT_EQ(test, rk_rga2_scale_factor(1280, 512,
						   RK_RGA2_INTERP_LINEAR,
						   &mode, &factor, &filter,
						   &active), 0);
	KUNIT_EXPECT_EQ(test, factor & 0xffff, 10239U);
	KUNIT_EXPECT_EQ(test, active, 1279U);
}

static void rk_rga2_librga_full_csc_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 dst_info;
	u32 rd_ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.yuv2rgb_mode = 3 << 2;
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	task.full_csc.coe_y.r_v = 187;
	task.full_csc.coe_y.g_y = 628;
	task.full_csc.coe_y.b_u = 63;
	task.full_csc.coe_y.off = 16368;
	task.full_csc.coe_u.r_v = -102;
	task.full_csc.coe_u.g_y = -346;
	task.full_csc.coe_u.b_u = 449;
	task.full_csc.coe_u.off = 130944;
	task.full_csc.coe_v.r_v = 449;
	task.full_csc.coe_v.g_y = -407;
	task.full_csc.coe_v.b_u = -40;
	task.full_csc.coe_v.off = 130944;
	task.feature.full_csc_clip_en = true;
	task.full_csc_clip.y.max = 0xeb;
	task.full_csc_clip.y.min = 0x10;
	task.full_csc_clip.uv.max = 0xf0;
	task.full_csc_clip.uv.min = 0x10;
	task.core = RK_RGA_CORE_RGA2_MASK;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_FULL_CSC_EN);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 3));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0xa));

	task.core = RK_RGA_CORE_RGA3_MASK;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	rd_ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_EQ(test, rd_ctrl & RK_RGA3_WIN0_CSC_MODE,
			FIELD_PREP(RK_RGA3_WIN0_CSC_MODE, 1));

	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE | BIT(1);
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EOPNOTSUPP);
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	task.yuv2rgb_mode = 1 << 2;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EOPNOTSUPP);
}

static void rk_rga2_src_crop_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_uv_base;
	u32 expected_y_base;
	u32 stride_bytes;
	u32 uv_stride_bytes;

	task.core = BIT(2);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.src.x_offset = 16;
	task.src.y_offset = 8;
	task.dst.act_w = 320;
	task.dst.act_h = 180;

	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	stride_bytes = ALIGN((u32)task.src.vir_w, 4);
	uv_stride_bytes = ALIGN((u32)task.src.vir_w, 4);
	expected_y_base = lower_32_bits(task.src.yrgb_addr +
				       (u64)task.src.y_offset * stride_bytes +
				       task.src.x_offset);
	expected_uv_base = lower_32_bits(task.src.uv_addr +
					(u64)(task.src.y_offset / 2) *
					uv_stride_bytes + task.src.x_offset);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			expected_y_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE1_OFFSET / 4],
			expected_uv_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			((u32)task.src.act_w - 1) |
			(((u32)task.src.act_h - 1) << 16));
}

static void rk_rga_ffmpeg_fbc_profiles_kunit(struct kunit *test)
{
	enum rk_rga_hw_type type = 0;
	u32 hw_mode;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
	};

	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.src.vir_h = 1088;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task.src.rd_mode = RK_RGA_RASTER_MODE;
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	task.dst.vir_h = 720;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	/* RGA2-Pro compressed source modes are recognized but unsupported.
	 * Both reject in rk_rga3_hw_rd_mode() before any format or
	 * superblock-offset field is read, so one case per mode is the
	 * entire dispatch contract; the direct calls pin the gate itself.
	 */
	task.src.rd_mode = RK_RGA_RKFBC_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	task.src.x_offset = 64;
	task.src.y_offset = 4;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_BGRA_8888);
	task.src.rd_mode = RK_RGA_AFBC32X8_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);

	KUNIT_EXPECT_EQ(test, rk_rga3_hw_rd_mode(RK_RGA_RKFBC_MODE, &hw_mode),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_rga3_hw_rd_mode(RK_RGA_AFBC32X8_MODE, &hw_mode),
			-EOPNOTSUPP);
}

static void rk_rga3_librga_afbc_copy_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 aligned_w;
	u32 aligned_h;
	u32 fbc_header_stride;
	u32 fbc_payload_stride;
	u32 fbc_header_size;
	u32 raster_stride;
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.dst.rd_mode = RK_RGA_FBC_MODE;

	aligned_w = ALIGN((u32)task.dst.vir_w, 16);
	aligned_h = ALIGN((u32)task.dst.vir_h, 16);
	fbc_header_stride = aligned_w >> 2;
	fbc_payload_stride = (aligned_w >> 3) * 3;
	fbc_header_size = (fbc_header_stride * aligned_h) >> 2;
	raster_stride = aligned_w >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_FBCE_SPARSE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	job.exec_storage.cmd_ready = false;
	type = 0;

	fbc_payload_stride = aligned_w >> 1;
	fbc_header_size = (fbc_header_stride * aligned_h) >> 2;
	/* Raster 10-bit vir_w is the byte stride: programmed literally. */
	raster_stride = ALIGN((u32)task.src.vir_w, 16) >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x2));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	job.exec_storage.cmd_ready = false;
	type = 0;

	fbc_payload_stride = aligned_w;
	fbc_header_size = (fbc_header_stride * aligned_h) >> 2;
	raster_stride = aligned_w;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x6));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 2));
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WR_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	job.exec_storage.cmd_ready = false;
	type = 0;

	fbc_payload_stride = (aligned_w >> 3) * 3;
	raster_stride = aligned_w >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_U_BASE_OFFSET / 4],
			lower_32_bits(task.src.uv_addr));
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	memset(cmd, 0, sizeof(cmd));
	task.src.x_offset = 0;
	task.src.y_offset = 32;
	task.src.vir_h = 752;
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			1280U | (752U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			32U << 16);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));

	memset(cmd, 0, sizeof(cmd));
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_U_BASE_OFFSET / 4],
			lower_32_bits(task.src.uv_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			1280U | (752U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			32U << 16);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_FBCE_SPARSE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	rk_rga_kunit_img_10b_stride(&task.dst);
	job.exec_storage.cmd_ready = false;
	type = 0;

	/* Raster 10-bit vir_w is the byte stride: programmed literally. */
	raster_stride = ALIGN((u32)task.dst.vir_w, 16) >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, 0x2));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE, 0U);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			raster_stride);
}

static void rk_rga3_tile8x8_profile_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 dst_tile_stride = ALIGN((u32)task.dst.vir_w * 8, 16) >> 2;
	u32 dst_tile_uv_stride = ALIGN((u32)task.dst.vir_w * 8, 16) >> 3;
	u32 src_tile_stride = ALIGN((u32)task.src.vir_w * 8, 16) >> 2;
	u32 src_tile_uv_stride = ALIGN((u32)task.src.vir_w * 8, 16) >> 3;
	u32 ctrl;

	/* RGA3 tile input channels require a 16-aligned height stride. */
	task.src.vir_h = ALIGN(task.src.vir_h, 16);
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			dst_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			dst_tile_uv_stride);

	memset(cmd, 0, sizeof(cmd));
	task.src.rd_mode = RK_RGA_TILE_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			src_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			src_tile_uv_stride);

	memset(cmd, 0, sizeof(cmd));
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	job.exec_storage.cmd_ready = false;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			src_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			src_tile_uv_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			dst_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			dst_tile_uv_stride);

	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
}

static void rk_rga3_tile8x8_alignment_kunit(struct kunit *test)
{
	enum rk_rga_hw_type type = 0;
	struct rk_rga3_bitblt_profile profile;
	struct rk_rga_img_layout layout;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);

	/*
	 * An 80x2 tight NV12 import is only 240 bytes, while tile writeback
	 * operates on a complete 8-line block (640 bytes Y + 320 bytes UV).
	 * 80 is 16-aligned and at/above RGA3's 68-pixel minimum window.
	 */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 2);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 2);
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&task.dst, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.total_size, (size_t)240);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);

	/* Native tile writeback geometry remains accepted with tight planes. */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 8);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 8);
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* Read windows need the documented 16-line input height stride. */
	task.src.rd_mode = RK_RGA_TILE_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_h = 16;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* Dispatch selects RGA3 for the aligned tile input shape. */
	{
		struct rk_rga_job job = {
			.tasks = &task,
			.task_count = 1,
			.import_count = 2,
		};

		KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
		KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	}
}

static void rk_rga3_size_and_tile_mode_limits_kunit(struct kunit *test)
{
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				  RK_RGA3_OUTPUT_MAX_SIZE, 16);

	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, true), 0);
	img.act_w = RK_RGA3_OUTPUT_MAX_SIZE + 16;
	img.vir_w = img.act_w;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, true), -EINVAL);

	img = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
			       RK_RGA3_INPUT_MAX_SIZE, 16);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, false), 0);
	img.act_w = RK_RGA3_INPUT_MAX_SIZE + 16;
	img.vir_w = img.act_w;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, false), -EINVAL);

	img = rk_rga_kunit_img(0x10000000,
			       RK_RGA_FORMAT_YCBCR_420_SP_10B, 64, 16);
	img.rd_mode = RK_RGA_TILE_MODE;
	img.compact_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, true), 0);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, false), 0);

	img.compact_mode = RK_RGA_10BIT_INCOMPACT;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, true),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, false),
			-EOPNOTSUPP);
}

static void rk_rga3_chroma_offset_alignment_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGBA_8888);

	/* Source read windows must not accept odd semiplanar crop offsets. */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);
	task.src.x_offset = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.x_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/*
	 * Alpha writeback passes destination placement through OVLP_OFF and
	 * calls the write emitter without base-offset handling, so validation
	 * must reject the odd destination before either emitter is selected.
	 */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;
	task.dst.y_offset = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.dst.y_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* 10-bit semiplanar crops use the documented four-pixel granularity. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_RGBA_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);
	task.src.x_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.x_offset = 4;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
}

static void rk_rga3_semiplanar_geometry_alignment_kunit(struct kunit *test)
{
	struct rk_rga2_bitblt_profile rga2_profile = {};
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGBA_8888);

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);

	/* The active semiplanar rectangle must have even dimensions. */
	task.src.act_w = 639;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.act_w = 640;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.src.act_h = 359;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.act_h = 360;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/*
	 * FBC pads its allocation internally, so these negatives prove that
	 * format geometry is enforced independently of raster/tile layout.
	 */
	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.src.vir_h = 721;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_h = 720;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.src.vir_w = 1279;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_w = 1280;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/*
	 * The no-pattern alpha path reads the semiplanar destination back as
	 * its background, so destination geometry must be checked before both
	 * the writeback and background emit paths.
	 */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst.act_w = 640;
	task.dst.act_h = 359;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.dst.act_h = 360;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.dst.vir_h = 721;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.dst.vir_h = 720;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* 10-bit active and virtual widths require four-pixel granularity. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_RGBA_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.src.act_w = 638;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);
	task.dst.act_w = 638;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.act_w = 636;
	task.dst.act_w = 636;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.src.vir_w = 1278;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_w = 1280;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* A packed 4:2:2 window cannot start inside a macropixel either. */
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YUYV_422,
				    1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst.act_w = 640;
	task.src.x_offset = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &rga2_profile),
			-EINVAL);
	task.src.x_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &rga2_profile), 0);
}

static void rk_rga_ffmpeg_alpha_overlay_kunit(struct kunit *test)
{
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
	};

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_BGRA_8888,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 1;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.yuv2rgb_mode = 1 | (2 << 2);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

	task.rotate_mode = 1;
	task.sina = 65536;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
}

static void rk_rga3_librga_alpha_yuv_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000,
					RK_RGA_FORMAT_YCBCR_420_SP,
					1920, 1080),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_YCBCR_420_SP,
					1920, 1080),
		.pat = rk_rga_kunit_img(0x30000000,
					RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.bsfilter_flag = 1,
		.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9),
		.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER,
		.feature.global_alpha_en = true,
		.fg_global_alpha = 0xff,
		.bg_global_alpha = 0xff,
		.yuv2rgb_mode = 1 | (2 << 2),
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	task.src.x_offset = 100;
	task.src.y_offset = 200;
	task.src.act_w = 1280;
	task.src.act_h = 720;
	task.dst.x_offset = 100;
	task.dst.y_offset = 200;
	task.dst.act_w = 1280;
	task.dst.act_h = 720;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	/*
	 * Only the source has the destination's window, so it becomes the
	 * bottom layer, read from the origin; the pattern lands at OVLP_OFF.
	 */
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			   (RK_RGA3_WIN0_R2Y_EN | RK_RGA3_WIN0_Y2R_EN));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1380U | (920U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1380U | (920U << 16));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	/* DST_OVER with the layers exchanged is SRC_OVER. */
	KUNIT_ASSERT_NOT_NULL(test, job.exec_storage.plan);
	KUNIT_EXPECT_EQ(test, job.exec_storage.plan->PD_mode,
			RK_RGA_ALPHA_BLEND_SRC_OVER);
	KUNIT_EXPECT_EQ(test, FIELD_GET(RK_RGA3_ALPHA_FACTOR,
			cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4]),
			RK_RGA3_ALPHA_ONE);
	KUNIT_EXPECT_EQ(test, FIELD_GET(RK_RGA3_ALPHA_FACTOR,
			cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4]),
			RK_RGA3_ALPHA_OPPOSITE_INVERSE);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			100U | (200U << 16));

	/* Both images fit: the blend mode names the bottom one. */
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1920, 1080);
	task.pat.x_offset = 100;
	task.pat.y_offset = 200;
	task.pat.act_w = 1280;
	task.pat.act_h = 720;
	/* A decoder's AFBC picture starts a few lines down; keep that offset. */
	task.src.y_offset = 204;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 4U << 16);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1380U | (920U << 16));

	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
			100U | (204U << 16));
	KUNIT_ASSERT_NOT_NULL(test, job.exec_storage.plan);
	KUNIT_EXPECT_EQ(test, job.exec_storage.plan->PD_mode,
			RK_RGA_ALPHA_BLEND_SRC_OVER);
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;

	/* Neither image reaches far enough up and left to be the bottom one. */
	task.pat.x_offset = 0;
	task.src.x_offset = 98;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EOPNOTSUPP);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			   (RK_RGA3_WIN0_R2Y_EN | RK_RGA3_WIN0_Y2R_EN));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			RK_RGA3_WR_MODE, FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_FBCE_SPARSE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr +
				      ((1280U >> 2) * 720U) / 4));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCRCB_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_422_SP,
				    1280, 720);
	memset(&task.pat, 0, sizeof(task.pat));
	task.bsfilter_flag = 0;
	task.core = BIT(0);
	job.import_count = 2;
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			   (RK_RGA3_WIN0_R2Y_EN | RK_RGA3_WIN0_Y2R_EN));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_PIX_SWAP);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_PIX_SWAP);

	task.src.format = RK_RGA_FORMAT_YCRCB_420_SP_10B;
	rk_rga_kunit_img_10b_stride(&task.src);
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
}

static void rk_rga3_librga_slt_alpha_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000,
					RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_YCBCR_420_SP,
					1280, 720),
		.pat = rk_rga_kunit_img(0x30000000,
					RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.bsfilter_flag = 1,
		.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9),
		.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER,
		.feature.global_alpha_en = true,
		.fg_global_alpha = 0xff,
		.bg_global_alpha = 0xff,
		.yuv2rgb_mode = 2 << 2,
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 win0_ctrl;
	u32 win1_ctrl;

	task.src.x_offset = 100;
	task.src.y_offset = 100;
	task.src.act_w = 480;
	task.src.act_h = 320;
	task.dst.x_offset = 100;
	task.dst.y_offset = 100;
	task.dst.act_w = 720;
	task.dst.act_h = 540;
	task.pat.x_offset = 100;
	task.pat.y_offset = 100;
	task.pat.act_w = 720;
	task.pat.act_h = 540;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	win0_ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	win1_ctrl = cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, win0_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, win1_ctrl & (RK_RGA3_WIN0_ROT |
					     RK_RGA3_WIN0_XMIRROR |
					     RK_RGA3_WIN0_YMIRROR));
	KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_HOR_UP);
	KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_VER_UP);
	KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_HOR_BY);
	KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_VER_BY);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	/* The pattern has the destination's window and stays at the bottom. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			820U | (640U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			820U | (640U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
			100U | (100U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_SIZE_OFFSET / 4],
			480U | (320U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			720U | (540U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			100U | (100U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	/* Pattern-blend rotation has no established BSP wire/canvas contract. */
	task.rotate_mode = 1 | (4 << 4);
	task.cosa = -65536;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type),
			-EOPNOTSUPP);
}

static void rk_rga3_librga_global_alpha_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_top_ctrl;
	u32 expected_bottom_ctrl;
	u32 expected_top_alpha;
	u32 expected_bottom_alpha;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0x80;
	task.bg_global_alpha = 0xe0;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_TOP_ALPHA_EN);

	expected_top_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0x80);
	expected_bottom_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xe0);
	expected_top_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE);
	expected_bottom_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4],
			expected_top_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4],
			expected_bottom_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4],
			expected_top_alpha);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			expected_bottom_alpha);
}

static void rk_rga3_librga_rgb_composite_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_top_ctrl;
	u32 expected_bottom_ctrl;
	u32 expected_top_alpha;
	u32 expected_bottom_alpha;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			RK_RGA3_OVLP_TOP_ALPHA_EN);

	expected_top_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_bottom_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_top_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE);
	expected_bottom_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4],
			expected_top_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4],
			expected_bottom_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4],
			expected_top_alpha);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			expected_bottom_alpha);
}

static void rk_rga3_display_partial_alpha_blend_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000,
					RK_RGA_FORMAT_BGRA_8888,
					128, 48),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_BGRA_8888,
					160, 64),
		.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9),
		.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER,
		.feature.global_alpha_en = true,
		.fg_global_alpha = 0xff,
		.bg_global_alpha = 0xff,
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_top_ctrl;
	u32 expected_bottom_ctrl;
	u32 expected_top_alpha;
	u32 expected_bottom_alpha;

	/* act_w stays at/above RGA3's declared 68-pixel minimum window. */
	task.src.x_offset = 8;
	task.src.y_offset = 6;
	task.src.act_w = 108;
	task.src.act_h = 20;
	task.dst.x_offset = 24;
	task.dst.y_offset = 18;
	task.dst.act_w = 108;
	task.dst.act_h = 20;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	/* Background window aligns act+offset to 16: 108+24 -> 144, 20+18 -> 48. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			144U | (48U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			24U | (18U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	/* Foreground window is unaligned: 108+8, 20+6. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_SRC_SIZE_OFFSET / 4],
			116U | (26U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
			8U | (6U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			24U | (18U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			160U);

	expected_top_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_bottom_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_top_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE);
	expected_bottom_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4],
			expected_top_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4],
			expected_bottom_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4],
			expected_top_alpha);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			expected_bottom_alpha);
}

static void rk_rga3_display_rgb565_rotate_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		/* 128 wide: at/above RGA3's declared 68-pixel minimum window. */
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_565,
					128, 32),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_565,
					128, 32),
		.rotate_mode = 1,
		.cosa = -65536,
		.core = BIT(0),
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 rd_ctrl;
	u32 wr_ctrl;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	rd_ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_ENABLE);
	KUNIT_EXPECT_EQ(test, rd_ctrl & RK_RGA3_WIN0_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, 0x4));
	KUNIT_EXPECT_EQ(test, rd_ctrl & RK_RGA3_WIN0_RD_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, 2));
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_PIX_SWAP);
	KUNIT_EXPECT_FALSE(test, rd_ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_YMIRROR);
	KUNIT_EXPECT_FALSE(test, rd_ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_FALSE(test, rd_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			64U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			128U | (32U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			128U | (32U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			128U | (32U << 16));

	wr_ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, wr_ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x4));
	KUNIT_EXPECT_EQ(test, wr_ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 2));
	KUNIT_EXPECT_TRUE(test, wr_ctrl & RK_RGA3_WR_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			64U);
}

static void rk_rga2_display_xrgb_rotate_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA2_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_XRGB_8888,
					64, 32),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_XRGB_8888,
					32, 64),
		.rotate_mode = 1,
		.sina = -65536,
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 mode_ctrl;
	u32 src_info;
	u32 dst_info;

	/* librga submits the 270-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga2_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	mode_ctrl = cmd[RK_RGA2_MODE_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, mode_ctrl & RK_RGA2_MODE_RENDER_MODE,
			FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				   RK_RGA_RENDER_BITBLT));
	KUNIT_EXPECT_TRUE(test, mode_ctrl & RK_RGA2_MODE_INTR_CF_E);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT,
			FIELD_PREP(RK_RGA2_SRC_FORMAT, 0x1));
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_RB_SWAP);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_ALPHA_SWAP);
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_ROT_MODE,
			FIELD_PREP(RK_RGA2_SRC_ROT_MODE, 3));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_MIR_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			64U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			63U | (31U << 16));

	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x1));
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_RB_SWAP);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_ALPHA_SWAP);
	/*
	 * The canvas-oriented 32x64 write window starts from the 270-degree
	 * bottom-left corner: (act_h - 1) rows into the 128-byte stride.
	 */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr + 63U * 128U));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			32U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			31U | (63U << 16));
}

static void rk_rga3_pattern_rotate_reject_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.pat.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);

	task.pat.rotate_mode = 0;
	task.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);

	task.rotate_mode = 0;
	task.cosa = 65536;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
}

static void rk_rga3_librga_blend_modes_kunit(struct kunit *test)
{
	static const struct {
		u8 mode;
		u32 top_factor;
		u32 bottom_factor;
	} modes[] = {
		{
			RK_RGA_ALPHA_BLEND_SRC,
			RK_RGA3_ALPHA_ONE,
			RK_RGA3_ALPHA_ZERO,
		}, {
			RK_RGA_ALPHA_BLEND_DST,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_ONE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_OVER,
			RK_RGA3_ALPHA_ONE,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_DST_OVER,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_ONE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_IN,
			RK_RGA3_ALPHA_OPPOSITE,
			RK_RGA3_ALPHA_ZERO,
		}, {
			RK_RGA_ALPHA_BLEND_DST_IN,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_OPPOSITE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_OUT,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_ZERO,
		}, {
			RK_RGA_ALPHA_BLEND_DST_OUT,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_ATOP,
			RK_RGA3_ALPHA_OPPOSITE,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_DST_ATOP,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_OPPOSITE,
		}, {
			RK_RGA_ALPHA_BLEND_XOR,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_CLEAR,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_ZERO,
		},
	};
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	enum rk_rga_hw_type type;
	u32 top_factor;
	u32 bottom_factor;
	unsigned int i;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;

	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		type = 0;
		top_factor = U32_MAX;
		bottom_factor = U32_MAX;
		task.PD_mode = modes[i].mode;

		KUNIT_EXPECT_EQ(test,
				rk_rga3_alpha_factors(task.PD_mode,
						      &top_factor,
						      &bottom_factor),
				0);
		KUNIT_EXPECT_EQ(test, top_factor, modes[i].top_factor);
		KUNIT_EXPECT_EQ(test, bottom_factor,
				modes[i].bottom_factor);
		KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
		KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);

		memset(cmd, 0, sizeof(cmd));
		job.exec_storage.cmd_ready = false;
		KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
		KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].top_factor));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].bottom_factor));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].top_factor));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].bottom_factor));
	}

	type = 0;
	top_factor = U32_MAX;
	bottom_factor = U32_MAX;
	task.PD_mode = RK_RGA_ALPHA_BLEND_CLEAR + 1;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_rga3_alpha_factors(task.PD_mode, &top_factor,
					      &bottom_factor),
			-EOPNOTSUPP);
}

static void rk_rga3_alpha_yuv10_overlay_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					  RK_RGA_FORMAT_YCBCR_420_SP_10B);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	rk_rga_kunit_img_10b_stride(&task.src);
	rk_rga_kunit_img_10b_stride(&task.dst);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    task.dst.act_w, task.dst.act_h);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 1 | (2 << 2);

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			RK_RGA3_WR_MODE, FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			1280U >> 1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr +
				      ((1280U >> 2) * 720U) / 4));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	memset(cmd, 0, sizeof(cmd));
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	rk_rga_kunit_img_10b_stride(&task.dst); /* raster again: bytes */
	memset(&task.pat, 0, sizeof(task.pat));
	task.bsfilter_flag = 0;
	job.import_count = 2;
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);

	memset(cmd, 0, sizeof(cmd));
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
}

static void rk_rga3_colorkey_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 expected_ctrl;
	u32 expected_min;
	u32 expected_max;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    320, 240);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    320, 240);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.alpha_rop_mode = 0x11;
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC;
	task.src_trans_mode = 0x1e;
	task.color_key_min = 0x00112233;
	task.color_key_max = 0x00445566;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	expected_ctrl = FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_TOP_ALPHA_EN |
			FIELD_PREP(RK_RGA3_OVLP_TOP_KEY_EN, 1);
	expected_min = (0x33 << 22) | (0x22 << 2) | (0x11 << 12);
	expected_max = (0x66 << 22) | (0x55 << 2) | (0x44 << 12);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			expected_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET / 4],
			expected_min);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET / 4],
			expected_max);

	memset(cmd, 0, sizeof(cmd));
	job.exec_storage.cmd_ready = false;
	task.src_trans_mode = 0x1f;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			expected_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET / 4],
			expected_min);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET / 4],
			expected_max);

	task.src_trans_mode = 0x1d;
	type = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), -EOPNOTSUPP);
}

static void rk_rga3_alpha_rotate_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 3,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    720, 1280);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_BGRA_8888,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.rotate_mode = 1;
	task.sina = 65536;

	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	memset(cmd, 0, sizeof(cmd));
	memset(&task.pat, 0, sizeof(task.pat));
	task.bsfilter_flag = 0;
	job.import_count = 2;
	job.exec_storage.cmd_ready = false;
	/*
	 * The no-pattern A+B->B path models real librga traffic, which
	 * submits the 90-degree destination window pre-swapped; the
	 * emitted background and write windows are canvas-oriented.
	 */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1280 | (720 << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280 | (720 << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			1280 | (720 << 16));
}

static void rk_rga3_dst_offset_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 uv_stride_bytes;
	u32 y_stride_bytes;
	u32 afbc_header_size;

	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 2;
	task.dst.y_offset = 4;

	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);

	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 1280);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 1280);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	memset(cmd, 0, sizeof(cmd));
	task.dst.x_offset = 1;
	task.dst.y_offset = 4;
	job.exec_storage.cmd_ready = false;
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), -EINVAL);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	task.dst.x_offset = 2;
	task.dst.y_offset = 3;
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), -EINVAL);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.cmd_ready);

	memset(cmd, 0, sizeof(cmd));
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_YCBCR_420_SP_10B);
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 64;
	task.dst.y_offset = 8;
	task.dst.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.dst.is_10b_endian = 1;
	rk_rga_kunit_img_10b_stride(&task.dst); /* 1280 px -> 2560 bytes */
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_ENDIAN_MODE);

	/* 10-bit vir_w is the byte stride: programmed literally. */
	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 2560);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 2560);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	memset(cmd, 0, sizeof(cmd));
	task.dst.compact_mode = 0;
	task.dst.is_10b_endian = 0;
	task.dst.vir_w = 1600; /* 1280 compact pixels, byte stride */
	job.exec_storage.cmd_ready = false;
	type = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_ENDIAN_MODE);

	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 1600U);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 1600U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	memset(cmd, 0, sizeof(cmd));
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_RGBA_8888);
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	task.dst.x_offset = 32;
	task.dst.y_offset = 16;
	task.dst.act_w -= task.dst.x_offset;
	task.dst.act_h -= task.dst.y_offset;
	job.exec_storage.cmd_ready = false;
	type = 0;

	afbc_header_size = ((ALIGN((u32)task.dst.vir_w, 16) >> 2) *
			    ALIGN((u32)task.dst.vir_h, 16)) >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			RK_RGA3_WIN0_RD_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			32U | (16U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + afbc_header_size));
}

static void rk_rga3_ffmpeg_p210_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	enum rk_rga_hw_type type = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_422_SP_10B,
					  RK_RGA_FORMAT_YCBCR_422_SP_10B);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};
	u32 uv_stride_bytes;
	u32 y_stride_bytes;

	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.src.is_10b_endian = 1;
	rk_rga_kunit_img_10b_stride(&task.src); /* 1920 px -> 3840 bytes */
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 32;
	task.dst.y_offset = 7;
	task.dst.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.dst.is_10b_endian = 1;
	rk_rga_kunit_img_10b_stride(&task.dst); /* 1280 px -> 2560 bytes */

	KUNIT_EXPECT_EQ(test, rk_rga_job_hw_type(&job, &type), 0);
	KUNIT_EXPECT_EQ(test, type, RK_RGA_HW_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_FALSE(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET) &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET) &
			  RK_RGA3_WIN0_ENDIAN_MODE);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_ENDIAN_MODE);

	/* 10-bit vir_w is the byte stride: programmed literally. */
	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 2560U);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 2560U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
}

static void rk_rga3_src_crop_emit_kunit(struct kunit *test)
{
	u32 cmd[RK_RGA3_CMD_REG_COUNT] = { };
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job job = {
		.tasks = &task,
		.task_count = 1,
		.import_count = 2,
		.exec_storage.cmd_vaddr = cmd,
		.exec_storage.cmd_size = sizeof(cmd),
	};

	task.src.act_w = 640;
	task.src.act_h = 360;
	task.src.x_offset = 128;
	task.src.y_offset = 64;
	task.dst.act_w = 320;
	task.dst.act_h = 180;

	KUNIT_EXPECT_EQ(test, rk_rga3_emit_simple_bitblt(&job), 0);
	KUNIT_EXPECT_TRUE(test, job.exec_storage.cmd_ready);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_U_BASE_OFFSET / 4],
			lower_32_bits(task.src.uv_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			768U | (432U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			128U | (64U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			640U | (360U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			320U | (180U << 16));
}

static struct kunit_case rk_rga_rewrite_test_cases[] = {
	KUNIT_CASE(rk_rga2_decode_transform_kunit),
	KUNIT_CASE(rk_rga3_rotate_flags_kunit),
	KUNIT_CASE(rk_rga2_dst_corner_kunit),
	KUNIT_CASE(rk_rga2_pre_intr_kunit),
	KUNIT_CASE(rk_rga2_line_irq_ack_kunit),
	KUNIT_CASE(rk_rga2_fill_yuv_emit_kunit),
	KUNIT_CASE(rk_rga2_fill_packed_yuv_emit_kunit),
	KUNIT_CASE(rk_rga2_rectangle_task_emit_kunit),
	KUNIT_CASE(rk_rga2_mosaic_emit_kunit),
	KUNIT_CASE(rk_rga2_mosaic_task_array_emit_kunit),
	KUNIT_CASE(rk_rga2_rop_emit_kunit),
	KUNIT_CASE(rk_rga2_colorkey_emit_kunit),
	KUNIT_CASE(rk_rga2_gauss_emit_kunit),
	KUNIT_CASE(rk_rga2_validator_chain_exclusions_kunit),
	KUNIT_CASE(rk_rga2_quantize_emit_kunit),
	KUNIT_CASE(rk_rga2_alpha_bitmap_emit_kunit),
	KUNIT_CASE(rk_rga2_osd_emit_kunit),
	KUNIT_CASE(rk_rga2_palette_emit_kunit),
	KUNIT_CASE(rk_rga2_update_palette_emit_kunit),
	KUNIT_CASE(rk_rga_request_check_kunit),
	KUNIT_CASE(rk_rga_debug_event_ring_kunit),
	KUNIT_CASE(rk_rga_request_ioctl_ret_kunit),
	KUNIT_CASE(rk_rga_request_create_cancel_ioctl_kunit),
	KUNIT_CASE(rk_rga_request_config_handles_kunit),
	KUNIT_CASE(rk_rga_direct_img_mem_type_kunit),
	KUNIT_CASE(rk_rga_request_config_direct_phys_reject_kunit),
	KUNIT_CASE(rk_rga_request_reconfig_resources_kunit),
	KUNIT_CASE(rk_rga_request_reconfig_fences_kunit),
	KUNIT_CASE(rk_rga_request_config_ioctl_acquire_kunit),
	KUNIT_CASE(rk_rga_request_cancel_configured_ioctl_kunit),
	KUNIT_CASE(rk_rga_release_configured_request_kunit),
	KUNIT_CASE(rk_rga_release_pending_acquire_job_kunit),
	KUNIT_CASE(rk_rga_last_hw_remove_pending_acquire_kunit),
	KUNIT_CASE(rk_rga_incompatible_hw_pending_acquire_kunit),
	KUNIT_CASE(rk_rga_incompatible_pending_acquire_oom_fallback_kunit),
	KUNIT_CASE(rk_rga_release_queued_job_kunit),
	KUNIT_CASE(rk_rga_request_reconfig_gauss_kunit),
	KUNIT_CASE(rk_rga_legacy_blit_sync_wait_kunit),
	KUNIT_CASE(rk_rga_legacy_blit_async_acquire_kunit),
	KUNIT_CASE(rk_rga_request_submit_async_acquire_kunit),
	KUNIT_CASE(rk_rga_version_queries_kunit),
	KUNIT_CASE(rk_rga_legacy_noop_ioctls_kunit),
	KUNIT_CASE(rk_rga_import_buffer_size_kunit),
	KUNIT_CASE(rk_rga_iova_span_kunit),
	KUNIT_CASE(rk_rga2_img_base_align_kunit),
	KUNIT_CASE(rk_rga2_mmu_sgt_kunit),
	KUNIT_CASE(rk_rga2_mmu_plane_layout_kunit),
	KUNIT_CASE(rk_rga2_mmu_emit_kunit),
	KUNIT_CASE(rk_rga_clock_count_kunit),
	KUNIT_CASE(rk_rga_mmio_size_kunit),
	KUNIT_CASE(rk_rga_hw_version_kunit),
	KUNIT_CASE(rk_rga_import_dmabuf_fd_kunit),
	KUNIT_CASE(rk_rga_import_buffer_ioctl_errors_kunit),
	KUNIT_CASE(rk_rga_release_buffer_ioctl_kunit),
	KUNIT_CASE(rk_rga_buffer_pool_zero_count_kunit),
	KUNIT_CASE(rk_rga_acquire_fd_ownership_kunit),
	KUNIT_CASE(rk_rga_acquire_fence_status_kunit),
	KUNIT_CASE(rk_rga_acquire_callbacks_result_kunit),
	KUNIT_CASE(rk_rga_acquire_abort_during_arming_kunit),
	KUNIT_CASE(rk_rga_acquire_abort_queues_last_kunit),
	KUNIT_CASE(rk_rga_layout_yuv10_kunit),
	KUNIT_CASE(rk_rga_raster_row_layout_kunit),
	KUNIT_CASE(rk_rga_raster_stride_backend_mask_kunit),
	KUNIT_CASE(rk_rga2_envelope_backend_mask_kunit),
	KUNIT_CASE(rk_rga_direct_import_identity_kunit),
	KUNIT_CASE(rk_rga_userptr_backing_identity_kunit),
	KUNIT_CASE(rk_rga_cross_type_alias_kunit),
	KUNIT_CASE(rk_rga_distinct_dmabuf_provenance_kunit),
	KUNIT_CASE(rk_rga_handle_dmabuf_alias_kunit),
	KUNIT_CASE(rk_rga_explicit_plane_dmabuf_alias_kunit),
	KUNIT_CASE(rk_rga_explicit_plane_userptr_alias_kunit),
	KUNIT_CASE(rk_rga_explicit_plane_distinct_kunit),
	KUNIT_CASE(rk_rga_iova_import_identity_kunit),
	KUNIT_CASE(rk_rga_zero_iova_import_binding_kunit),
	KUNIT_CASE(rk_rga_rga3_misaligned_userptr_prefers_rga2_kunit),
	KUNIT_CASE(rk_rga_task_import_alias_kunit),
	KUNIT_CASE(rk_rga_dma_mapping_hw_lifetime_kunit),
	KUNIT_CASE(rk_rga_direct_import_reuse_kunit),
	KUNIT_CASE(rk_rga_session_dispatch_close_handoff_kunit),
	KUNIT_CASE(rk_rga_job_free_release_fence_kunit),
	KUNIT_CASE(rk_rga_release_fence_fd_state_kunit),
	KUNIT_CASE(rk_rga_hw_abort_queued_jobs_kunit),
	KUNIT_CASE(rk_rga_queue_on_removing_hw_kunit),
	KUNIT_CASE(rk_rga_queue_on_suspended_hw_kunit),
	KUNIT_CASE(rk_rga_queue_on_recovery_failed_hw_kunit),
	KUNIT_CASE(rk_rga_recovery_failed_dispatch_kunit),
	KUNIT_CASE(rk_rga_start_quirks_kunit),
	KUNIT_CASE(rk_rga_userptr_shadow_layout_kunit),
	KUNIT_CASE(rk_rga_userptr_shadow_copy_kunit),
	KUNIT_CASE(rk_rga_userptr_shadow_zeroed_kunit),
	KUNIT_CASE(rk_rga_irq_completion_result_kunit),
	KUNIT_CASE(rk_rga_pending_multitask_core_mask_kunit),
	KUNIT_CASE(rk_rga_mixed_task_hw_type_kunit),
	KUNIT_CASE(rk_rga_mixed_task_core_handoff_kunit),
	KUNIT_CASE(rk_rga_bitblt_hw_type_mask_kunit),
	KUNIT_CASE(rk_rga_librga_clip_forms_kunit),
	KUNIT_CASE(rk_rga_direct_rotate_preswapped_dst_kunit),
	KUNIT_CASE(rk_rga_task_core_invalid_mask_kunit),
	KUNIT_CASE(rk_rga_find_best_hw_for_job_kunit),
	KUNIT_CASE(rk_rga_core_counter_kunit),
	KUNIT_CASE(rk_rga_core_slot_reprobe_kunit),
	KUNIT_CASE(rk_rga_priority_enqueue_kunit),
	KUNIT_CASE(rk_rga_iommu_fault_generation_kunit),
	KUNIT_CASE(rk_rga_reset_failure_retains_active_kunit),
	KUNIT_CASE(rk_rga_abort_reset_failure_retains_dma_kunit),
	KUNIT_CASE(rk_rga_timeout_target_replacement_kunit),
	KUNIT_CASE(rk_rga_iommu_fault_match_kunit),
	KUNIT_CASE(rk_rga_iommu_refresh_kunit),
	KUNIT_CASE(rk_rga_ffmpeg_rga3_profiles_kunit),
	KUNIT_CASE(rk_rga_gstreamer_legacy_convert_profiles_kunit),
	KUNIT_CASE(rk_rga_gstreamer_legacy_format_matrix_kunit),
	KUNIT_CASE(rk_rga_rknn_preprocess_profiles_kunit),
	KUNIT_CASE(rk_rga_gstreamer_legacy_rotation_extrema_kunit),
	KUNIT_CASE(rk_rga3_librga_resize_interp_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_drm_abgr_copy_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_copy_splice_task_kunit),
	KUNIT_CASE(rk_rga3_multitask_emit_clears_stale_regs_kunit),
	KUNIT_CASE(rk_rga3_librga_translate_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_rotate_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_rotate_flip_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_center_rotate_emit_kunit),
	KUNIT_CASE(rk_rga3_overlap_copy_rotate_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_flip_emit_kunit),
	KUNIT_CASE(rk_rga3_yuv422_rotate_policy_kunit),
	KUNIT_CASE(rk_rga3_librga_side_border_kunit),
	KUNIT_CASE(rk_rga3_librga_padding_kunit),
	KUNIT_CASE(rk_rga2_compact_10bit_profile_kunit),
	KUNIT_CASE(rk_rga2_librga_interp_emit_kunit),
	KUNIT_CASE(rk_rga2_librga_y400_uv_downsample_kunit),
	KUNIT_CASE(rk_rga2_librga_gray256_cvtcolor_kunit),
	KUNIT_CASE(rk_rga2_librga_y4_dither_emit_kunit),
	KUNIT_CASE(rk_rga2_librga_565_dither_emit_kunit),
	KUNIT_CASE(rk_rga2_565_dither_feature_flags_kunit),
	KUNIT_CASE(rk_rga2_bilinear_downscale_gate_kunit),
	KUNIT_CASE(rk_rga2_librga_full_csc_emit_kunit),
	KUNIT_CASE(rk_rga2_src_crop_emit_kunit),
	KUNIT_CASE(rk_rga_ffmpeg_fbc_profiles_kunit),
	KUNIT_CASE(rk_rga3_librga_afbc_copy_emit_kunit),
	KUNIT_CASE(rk_rga3_tile8x8_profile_kunit),
	KUNIT_CASE(rk_rga3_tile8x8_alignment_kunit),
	KUNIT_CASE(rk_rga3_size_and_tile_mode_limits_kunit),
	KUNIT_CASE(rk_rga3_chroma_offset_alignment_kunit),
	KUNIT_CASE(rk_rga3_semiplanar_geometry_alignment_kunit),
	KUNIT_CASE(rk_rga_ffmpeg_alpha_overlay_kunit),
	KUNIT_CASE(rk_rga3_librga_alpha_yuv_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_slt_alpha_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_global_alpha_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_rgb_composite_emit_kunit),
	KUNIT_CASE(rk_rga3_display_partial_alpha_blend_kunit),
	KUNIT_CASE(rk_rga3_display_rgb565_rotate_kunit),
	KUNIT_CASE(rk_rga2_display_xrgb_rotate_kunit),
	KUNIT_CASE(rk_rga3_pattern_rotate_reject_kunit),
	KUNIT_CASE(rk_rga3_librga_blend_modes_kunit),
	KUNIT_CASE(rk_rga3_alpha_yuv10_overlay_emit_kunit),
	KUNIT_CASE(rk_rga3_colorkey_emit_kunit),
	KUNIT_CASE(rk_rga3_alpha_rotate_emit_kunit),
	KUNIT_CASE(rk_rga3_dst_offset_emit_kunit),
	KUNIT_CASE(rk_rga3_ffmpeg_p210_emit_kunit),
	KUNIT_CASE(rk_rga3_src_crop_emit_kunit),
	{ }
};

static struct kunit_suite rk_rga_rewrite_test_suite = {
	.name = "rockchip-rga-rewrite",
	.test_cases = rk_rga_rewrite_test_cases,
};

kunit_test_suite(rk_rga_rewrite_test_suite);
#endif

static int rk_rga2_validate_image(const struct rga_img_info_t *img,
				  const struct rk_rga2_format_info *fmt,
				  bool write);
static int rk_rga2_stride(const struct rga_img_info_t *img,
			  const struct rk_rga2_format_info *fmt,
			  u32 *stride, u32 *uv_stride);

static int
rk_rga2_validate_fill_csc(const struct rga_req *task,
			  const struct rk_rga2_format_info *dst_fmt)
{
	u8 mode = task->yuv2rgb_mode;

	if (!dst_fmt->yuv)
		return mode || task->full_csc.flag ? -EOPNOTSUPP : 0;
	if (!mode)
		return task->full_csc.flag ? 0 : -EOPNOTSUPP;
	if (mode & ~GENMASK(4, 2))
		return -EOPNOTSUPP;
	if (!((mode >> 2) & 0x3))
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_validate_color_fill(const struct rga_req *task,
				       struct rk_rga2_fill_profile *profile)
{
	int ret;

	if (task->render_mode != RK_RGA_RENDER_COLOR_FILL)
		return -EOPNOTSUPP;
	if (task->color_fill_mode)
		return -EOPNOTSUPP;
	if (task->src.yrgb_addr || task->src.uv_addr || task->src.v_addr)
		return -EOPNOTSUPP;
	if (task->pat.yrgb_addr || task->pat.uv_addr || task->pat.v_addr)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr || task->bsfilter_flag ||
	    task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->feature.global_alpha_en)
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_full_csc(task);
	if (ret)
		return ret;
	if (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;

	ret = rk_rga2_fill_format_info(task->dst.format, profile);
	if (ret)
		return ret;
	ret = rk_rga2_validate_fill_csc(task, &profile->dst_fmt);
	if (ret)
		return ret;

	return rk_rga2_validate_image(&task->dst, &profile->dst_fmt, true);
}

static int rk_rga2_palette_source_mode(const struct rga_req *task)
{
	u8 expected;

	switch (task->src.format) {
	case RK_RGA_FORMAT_BPP1:
		expected = 0;
		break;
	case RK_RGA_FORMAT_BPP2:
		expected = 1;
		break;
	case RK_RGA_FORMAT_BPP4:
		expected = 2;
		break;
	case RK_RGA_FORMAT_BPP8:
	case RK_RGA_FORMAT_YCBCR_400:
		expected = 3;
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (task->palette_mode != expected)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_palette_shift(const struct rga_req *task, u8 *shift)
{
	int ret;

	ret = rk_rga2_palette_source_mode(task);
	if (ret)
		return ret;

	*shift = 3 - task->palette_mode;
	return 0;
}

static bool rk_rga2_palette_dst_format(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
	case RK_RGA_FORMAT_BGRX_8888:
	case RK_RGA_FORMAT_RGB_888:
	case RK_RGA_FORMAT_BGR_888:
	case RK_RGA_FORMAT_RGB_565:
	case RK_RGA_FORMAT_BGR_565:
	case RK_RGA_FORMAT_RGBA_5551:
	case RK_RGA_FORMAT_BGRA_5551:
	case RK_RGA_FORMAT_RGBA_4444:
	case RK_RGA_FORMAT_BGRA_4444:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XRGB_8888:
	case RK_RGA_FORMAT_XBGR_8888:
	case RK_RGA_FORMAT_ARGB_5551:
	case RK_RGA_FORMAT_ABGR_5551:
	case RK_RGA_FORMAT_ARGB_4444:
	case RK_RGA_FORMAT_ABGR_4444:
		return true;
	default:
		return false;
	}
}

static int rk_rga2_validate_color_palette(const struct rga_req *task,
					  struct rk_rga2_palette_profile *profile)
{
	int ret;

	if (task->render_mode != RK_RGA_RENDER_COLOR_PALETTE)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr || task->bsfilter_flag ||
	    task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->feature.global_alpha_en || task->rop_code ||
	    task->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->interp.horiz || task->interp.verti)
		return -EOPNOTSUPP;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	if (task->src.act_w != task->dst.act_w ||
	    task->src.act_h != task->dst.act_h)
		return -EOPNOTSUPP;
	if (rk_rga2_palette_source_mode(task))
		return -EOPNOTSUPP;
	if (!rk_rga2_palette_dst_format(task->dst.format))
		return -EOPNOTSUPP;
	if (rk_rga_img_has_addr(&task->pat) &&
	    (task->pat.format != RK_RGA_FORMAT_RGBA_8888 ||
	     (task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE) ||
	     task->pat.x_offset || task->pat.y_offset ||
	     task->pat.act_w != 16 || task->pat.act_h != 16 ||
	     task->pat.vir_w < 16 || task->pat.vir_h < 16))
		return -EOPNOTSUPP;

	ret = rk_rga2_format_info(task->dst.format, true, &profile->dst_fmt);
	if (ret)
		return ret;
	ret = rk_rga2_validate_image(&task->src, &(struct rk_rga2_format_info) {
		.hw_format = 0xf,
		.pixel_width = 1,
		.x_div = 1,
		.y_div = 1,
	}, false);
	if (ret)
		return ret;

	return rk_rga2_validate_image(&task->dst, &profile->dst_fmt, true);
}

static int rk_rga2_validate_update_palette(const struct rga_req *task)
{
	if (task->render_mode != RK_RGA_RENDER_UPDATE_PALETTE)
		return -EOPNOTSUPP;
	if (task->palette_mode > 3)
		return -EOPNOTSUPP;
	if (task->fading.g != 0xff)
		return -EOPNOTSUPP;
	if (!rk_rga_img_has_addr(&task->pat))
		return -EINVAL;
	if (task->src.yrgb_addr || task->src.uv_addr || task->src.v_addr ||
	    task->dst.yrgb_addr || task->dst.uv_addr || task->dst.v_addr)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr || task->bsfilter_flag ||
	    task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->feature.global_alpha_en || task->rop_code ||
	    task->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (task->pat.format != RK_RGA_FORMAT_RGBA_8888 ||
	    (task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE))
		return -EOPNOTSUPP;
	if (task->pat.x_offset || task->pat.y_offset ||
	    task->pat.act_w != 16 || task->pat.act_h != 16 ||
	    task->pat.vir_w < 16 || task->pat.vir_h < 16)
		return -EOPNOTSUPP;

	return 0;
}

static int
rk_rga2_validate_raster_strides(const struct rga_img_info_t *img,
				const struct rk_rga2_format_info *fmt)
{
	struct rk_rga_img_layout layout;
	u32 stride;
	u32 uv_stride;
	int ret;

	if (img->rd_mode && img->rd_mode != RK_RGA_RASTER_MODE)
		return 0;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	/*
	 * The common layout now shares RGA2's legacy byte-stride semantics
	 * for raster 10-bit vir_w, so 10-bit images take the same exact
	 * stride comparison as every other format (rejecting strides whose
	 * 4-byte hardware alignment would pad past a tightly sized import).
	 */
	switch (img->format) {
	case RK_RGA_FORMAT_BPP1:
	case RK_RGA_FORMAT_BPP2:
	case RK_RGA_FORMAT_BPP4:
	case RK_RGA_FORMAT_BPP8:
		/* The palette emitter uses this same aligned packed stride. */
		stride = layout.yrgb_stride;
		uv_stride = 0;
		break;
	default:
		ret = rk_rga2_stride(img, fmt, &stride, &uv_stride);
		if (ret)
			return ret;
		break;
	}

	if (layout.yrgb_stride != stride)
		return -EINVAL;
	if (layout.uv_stride && layout.uv_stride != uv_stride)
		return -EINVAL;
	if (layout.v_stride && layout.v_stride != uv_stride)
		return -EINVAL;

	return 0;
}

static int
rk_rga2_validate_virtual_row_strides(
	const struct rga_img_info_t *img,
	const struct rk_rga2_format_info *fmt)
{
	/*
	 * The common validator now implements the byte-stride semantics for
	 * raster 10-bit vir_w (including the active-window byte fit), so
	 * RGA2 needs no special case.
	 */
	return rk_rga_validate_virtual_row_strides(img);
}

static int rk_rga2_validate_image(const struct rga_img_info_t *img,
				  const struct rk_rga2_format_info *fmt,
				  bool write)
{
	u32 width;
	u32 height;
	int ret;

	if (!img->act_w || !img->act_h || !img->vir_w || !img->vir_h)
		return -EINVAL;

	if (check_add_overflow((u32)img->x_offset, (u32)img->act_w, &width) ||
	    check_add_overflow((u32)img->y_offset, (u32)img->act_h, &height))
		return -EOVERFLOW;

	if (width > img->vir_w || height > img->vir_h)
		return -EINVAL;
	if (width > 8192 || height > 8192)
		return -EINVAL;

	/*
	 * Mirror the BSP rga_check_channel() gate for rga2e_data: every active
	 * window is at least 2x2 and the written window at most 4096x4096.
	 * Like the BSP, only the active size is bounded; the offset is folded
	 * into the base address and stays under the 8192 canvas bound above.
	 * These are capability verdicts, so report them as unsupported rather
	 * than invalid: a wide destination then stays eligible for RGA3, and
	 * RGA3's own verdict wins when both backends refuse.
	 */
	if (img->act_w < RK_RGA2_MIN_ACT_SIZE ||
	    img->act_h < RK_RGA2_MIN_ACT_SIZE)
		return -EOPNOTSUPP;
	if (write && (img->act_w > RK_RGA2_OUTPUT_MAX_SIZE ||
		      img->act_h > RK_RGA2_OUTPUT_MAX_SIZE))
		return -EOPNOTSUPP;

	if (fmt->y4_lut &&
	    ((img->x_offset | img->y_offset | img->act_w | img->act_h |
	      img->vir_w | img->vir_h) & 0x1))
		return -EINVAL;
	if (fmt->y4 && (img->vir_w & 0x7))
		return -EINVAL;

	ret = rk_rga2_validate_virtual_row_strides(img, fmt);
	if (ret)
		return ret;

	/*
	 * Four compact 10-bit pixels share five bytes, so a window can only
	 * start on a multiple of four; rk_rga2_image_offsets() would round any
	 * other start down and fetch shifted samples.
	 */
	if (fmt->yuv10 && (img->x_offset & 3))
		return -EINVAL;

	if (fmt->plane_width) {
		if ((img->x_offset % fmt->x_div) || (img->act_w % fmt->x_div) ||
		    (img->vir_w % fmt->x_div))
			return -EINVAL;
		if ((img->y_offset % fmt->y_div) || (img->act_h % fmt->y_div) ||
		    (img->vir_h % fmt->y_div))
			return -EINVAL;
	}
	/* A packed 4:2:2 macropixel holds two pixels and one chroma pair. */
	if (fmt->packed_yuv422 && ((img->x_offset | img->act_w) & 1))
		return -EINVAL;

	ret = rk_rga2_validate_raster_strides(img, fmt);
	if (ret)
		return ret;

	return 0;
}

/*
 * RGA2E's scaler covers 1/16x..16x per axis.  Mirror the BSP
 * rga_check_scale() policy gate so an out-of-range request drops the RGA2
 * bit from the eligible type mask instead of reaching rk_rga2_scale_factor().
 * The comparisons are strict so an exact 16x ratio stays accepted, matching
 * the BSP, except for a bilinear downscale: rk_rga2_scale_factor() refuses
 * one whose 4.12 step does not fit 16 bits, which is 16x and beyond, so the
 * gate refuses it too rather than letting the emitter fail the job later.
 */
static int rk_rga2_check_scale_axis(u32 src, u32 dst, u8 interp)
{
	if (src > dst && (src >> RK_RGA2_SCALE_SHIFT) > dst)
		return -EOPNOTSUPP;
	if (dst > src && (src << RK_RGA2_SCALE_SHIFT) < dst)
		return -EOPNOTSUPP;
	if (src > dst && dst && interp == RK_RGA2_INTERP_LINEAR &&
	    div_u64((u64)src << RK_RGA2_BILINEAR_PREC, dst) > 0xffff)
		return -EOPNOTSUPP;

	return 0;
}

/*
 * Match the pairing rk_rga2_emit_src() uses.  Its 90/270-degree swap undoes
 * the one rk_rga2_decode_transform() applied, so the scaler always pairs the
 * source window with the raw wire destination window (librga submits that
 * window pre-swapped), exactly as the BSP check does.  The canvas-oriented
 * destination from rk_rga2_normalized_dst() is the wrong operand here.
 */
static int rk_rga2_check_scale(const struct rga_req *task)
{
	int ret;

	ret = rk_rga2_check_scale_axis(task->src.act_w, task->dst.act_w,
				       task->interp.horiz);
	if (ret)
		return ret;

	return rk_rga2_check_scale_axis(task->src.act_h, task->dst.act_h,
					task->interp.verti);
}

static int rk_rga2_validate_bitblt(const struct rga_req *task,
				   struct rk_rga2_bitblt_profile *profile)
{
	struct rga_img_info_t dst;
	bool uses_alpha_bitmap = rk_rga2_task_uses_alpha_bitmap(task);
	bool uses_color_key = rk_rga2_task_uses_color_key(task);
	bool uses_quantize = rk_rga2_task_uses_quantize(task);
	bool uses_gauss = rk_rga2_task_uses_gauss(task);
	bool uses_osd = rk_rga2_task_uses_osd(task);
	bool uses_rop = !uses_alpha_bitmap && !uses_color_key &&
			!uses_quantize && !uses_gauss && !uses_osd &&
			rk_rga2_task_uses_rop(task);
	bool validated_alpha_bitmap = false;
	bool validated_color_key = false;
	bool validated_osd = false;
	int ret;

	profile->alpha_bitmap = false;
	profile->color_key = false;
	profile->osd = false;

	if (task->render_mode != RK_RGA_RENDER_BITBLT)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr)
		return -EOPNOTSUPP;
	if (task->bsfilter_flag && !uses_alpha_bitmap && !uses_osd)
		return -EOPNOTSUPP;
	if (rk_rga_img_has_addr(&task->pat) && !uses_alpha_bitmap && !uses_osd)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable) {
		if (!rk_rga2_in_place_mosaic_allowed(task))
			return -EOPNOTSUPP;
	} else if (uses_alpha_bitmap) {
		if (rk_rga_img_has_addr(&task->pat) &&
		    task->src.yrgb_addr == task->dst.yrgb_addr)
			return -EOPNOTSUPP;
	} else if (uses_osd) {
		if (!rk_rga2_osd_in_place_allowed(task))
			return -EOPNOTSUPP;
	} else if (uses_color_key) {
		if (!rk_rga_in_place_bitblt_allowed(task))
			return -EOPNOTSUPP;
	} else if (uses_rop) {
		if (!rk_rga2_rop_bitblt_allowed(task))
			return -EOPNOTSUPP;
	} else if (!rk_rga_in_place_bitblt_allowed(task)) {
		return -EOPNOTSUPP;
	}
	/*
	 * Only one arm of this chain runs, so a profile bit must record which
	 * validator approved the task rather than which flag the request set.
	 * Deriving profile->color_key from the request is what let a quantize
	 * task carry a color key past rk_rga2_validate_color_key() and still
	 * reach the color-key emitter.
	 */
	if (uses_alpha_bitmap) {
		ret = rk_rga2_validate_alpha_bitmap(task);
		if (ret)
			return ret;
		validated_alpha_bitmap = true;
	} else if (uses_quantize) {
		ret = rk_rga2_validate_quantize(task);
		if (ret)
			return ret;
	} else if (uses_color_key) {
		ret = rk_rga2_validate_color_key(task);
		if (ret)
			return ret;
		validated_color_key = true;
	} else if (uses_rop) {
		ret = rk_rga2_validate_rop(task);
		if (ret)
			return ret;
	} else if (uses_gauss) {
		ret = rk_rga2_validate_gauss(task);
		if (ret)
			return ret;
	} else if (uses_osd) {
		ret = rk_rga2_validate_osd(task);
		if (ret)
			return ret;
		validated_osd = true;
	} else {
		if (!rk_rga2_dither_flags_allowed(task) || task->PD_mode ||
		    task->feature.global_alpha_en)
			return -EOPNOTSUPP;
	}
	ret = rk_rga2_decode_transform(task, &profile->transform);
	if (ret)
		return ret;
	ret = rk_rga2_validate_full_csc(task);
	if (ret)
		return ret;
	if (task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (task->interp.horiz > RK_RGA2_INTERP_AVERAGE ||
	    task->interp.verti > RK_RGA2_INTERP_AVERAGE)
		return -EOPNOTSUPP;

	ret = rk_rga2_format_info(task->src.format, false,
				  &profile->src_fmt);
	if (ret)
		return ret;
	ret = rk_rga2_format_info(task->dst.format, true,
				  &profile->dst_fmt);
	if (ret)
		return ret;
	if (validated_alpha_bitmap || validated_osd) {
		ret = rk_rga2_format_info(task->pat.format, false,
					  &profile->pat_fmt);
		if (ret)
			return ret;
		profile->alpha_bitmap = validated_alpha_bitmap;
		profile->osd = validated_osd;
	}
	profile->color_key = validated_color_key;
	if (profile->src_fmt.yuv10 &&
	    !rk_rga_img_yuv10_compact(&task->src))
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_image(&task->src, &profile->src_fmt, false);
	if (ret)
		return ret;
	/*
	 * Validate the canvas-oriented destination: the legacy librga
	 * transform path submits the 90/270-degree window pre-swapped while
	 * the vir strides stay in canvas orientation, and the vendor driver
	 * un-swaps before checking act against vir.  The raw wire form would
	 * fail that bound for every genuine portrait rotate.
	 */
	rk_rga2_normalized_dst(task, &profile->transform, &dst);
	ret = rk_rga2_validate_image(&dst, &profile->dst_fmt, true);
	if (ret)
		return ret;
	ret = rk_rga2_check_scale(task);
	if (ret)
		return ret;
	if (uses_alpha_bitmap || uses_osd) {
		ret = rk_rga2_validate_image(&task->pat, &profile->pat_fmt,
					     false);
		if (ret)
			return ret;
	}
	if (task->mosaic_info.enable &&
	    (profile->src_fmt.yuv || profile->src_fmt.yuv400 ||
	     profile->src_fmt.yuv10 || profile->dst_fmt.yuv ||
	     profile->dst_fmt.yuv400 || profile->dst_fmt.yuv10))
		return -EOPNOTSUPP;
	if (uses_rop &&
	    (profile->src_fmt.yuv || profile->src_fmt.yuv400 ||
	     profile->src_fmt.yuv10 || profile->dst_fmt.yuv ||
	     profile->dst_fmt.yuv400 || profile->dst_fmt.yuv10))
		return -EOPNOTSUPP;
	if (uses_gauss &&
	    (profile->src_fmt.yuv || profile->src_fmt.yuv400 ||
	     profile->src_fmt.yuv10 || profile->dst_fmt.yuv ||
	     profile->dst_fmt.yuv400 || profile->dst_fmt.yuv10))
		return -EOPNOTSUPP;
	if (uses_quantize &&
	    (profile->src_fmt.yuv || profile->src_fmt.yuv400 ||
	     profile->src_fmt.yuv10 || profile->dst_fmt.yuv ||
	     profile->dst_fmt.yuv400 || profile->dst_fmt.yuv10))
		return -EOPNOTSUPP;
	if (uses_color_key &&
	    (!profile->src_fmt.alpha || !profile->dst_fmt.alpha ||
	     profile->src_fmt.yuv || profile->src_fmt.yuv400 ||
	     profile->src_fmt.yuv10 || profile->dst_fmt.yuv ||
	     profile->dst_fmt.yuv400 || profile->dst_fmt.yuv10))
		return -EOPNOTSUPP;
	if (profile->dst_fmt.y4_lut) {
		if (!rk_rga2_dither_flags_allowed(task))
			return -EOPNOTSUPP;
		if (task->PD_mode || task->feature.global_alpha_en ||
		    task->rop_code || task->alpha_rop_mode)
			return -EOPNOTSUPP;
		if (task->full_csc.flag & ~RK_RGA_FULL_CSC_ENABLE)
			return -EOPNOTSUPP;
		if (task->dither_mode > 1)
			return -EOPNOTSUPP;
		if (profile->transform.src_rot_mode ||
		    profile->transform.src_mir_mode ||
		    task->src.act_w != dst.act_w ||
		    task->src.act_h != dst.act_h)
			return -EOPNOTSUPP;
	}
	if ((uses_alpha_bitmap || uses_osd) &&
	    (profile->src_fmt.yuv || profile->src_fmt.yuv400 ||
	     profile->src_fmt.yuv10 || profile->dst_fmt.yuv ||
	     profile->dst_fmt.yuv400 || profile->dst_fmt.yuv10 ||
	     profile->pat_fmt.yuv || profile->pat_fmt.yuv400 ||
	     profile->pat_fmt.yuv10))
		return -EOPNOTSUPP;

	return 0;
}

static bool
rk_rga3_full_csc_is_r2y_bt709l_compat(const struct rga_req *task,
				      const struct rk_rga3_format_info *src_fmt,
				      const struct rk_rga3_format_info *dst_fmt)
{
	return task->full_csc.flag == RK_RGA_FULL_CSC_ENABLE &&
	       task->yuv2rgb_mode == (3 << 2) &&
	       src_fmt->rgb && dst_fmt->yuv;
}

/*
 * Whether @img, read from further up and left, can cover @dst's surface from
 * the origin to the end of its window without being scaled.  Four pixels is a
 * step every YUV layout can start at.
 */
static bool rk_rga3_img_can_be_bottom(const struct rga_img_info_t *img,
				      const struct rga_img_info_t *dst)
{
	return img->act_w == dst->act_w && img->act_h == dst->act_h &&
	       img->x_offset >= dst->x_offset &&
	       img->y_offset >= dst->y_offset &&
	       !((img->x_offset - dst->x_offset) & 3) &&
	       !((img->y_offset - dst->y_offset) & 3);
}

/*
 * A three-image blend writes the bottom layer's whole window from the surface
 * origin; OVLP_OFF only places the top layer on it.  To reach a destination
 * window that starts elsewhere, the bottom layer is read from as far above and
 * left of its own window.  Take the image the blend mode puts underneath, as
 * its surroundings are the ones worth keeping, and the other if it cannot.
 */
static int rk_rga3_choose_blend_layers(const struct rga_req *task,
				       struct rk_rga3_bitblt_profile *profile)
{
	/* The DST modes, which put the source underneath, are the even ones. */
	bool src_below = !(task->PD_mode & 1);
	bool src_fits = rk_rga3_img_can_be_bottom(&task->src, &task->dst);
	bool pat_fits = rk_rga3_img_can_be_bottom(&task->pat, &task->dst);

	profile->swap_layers = false;
	if (!profile->pattern_blend ||
	    (!task->dst.x_offset && !task->dst.y_offset))
		return 0;
	if (!src_fits && !pat_fits)
		return -EOPNOTSUPP;

	profile->swap_layers = src_fits && (src_below || !pat_fits);
	return 0;
}

static int rk_rga3_validate_bitblt(const struct rga_req *task,
				   struct rk_rga3_bitblt_profile *profile)
{
	bool full_csc_candidate =
		task->full_csc.flag == RK_RGA_FULL_CSC_ENABLE &&
		task->yuv2rgb_mode == (3 << 2);
	bool has_pat = rk_rga_img_has_addr(&task->pat);
	struct rga_img_info_t dst;
	int ret;

	if (task->render_mode != RK_RGA_RENDER_BITBLT)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr)
		return -EOPNOTSUPP;
	if (task->bsfilter_flag != has_pat)
		return -EOPNOTSUPP;
	if (!rk_rga_in_place_bitblt_allowed(task))
		return -EOPNOTSUPP;
	if ((task->full_csc.flag && !full_csc_candidate) ||
	    task->mosaic_info.enable ||
	    task->osd_info.enable || task->pre_intr_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	if (task->alpha_rop_flag & BIT(8))
		return -EOPNOTSUPP;
	if (task->rgba5551_alpha.flags)
		return -EOPNOTSUPP;

	ret = rk_rga3_validate_alpha_blend(task);
	if (ret)
		return ret;
	ret = rk_rga3_validate_color_key(task, has_pat);
	if (ret)
		return ret;

	profile->alpha_blend = rk_rga3_task_uses_alpha_blend(task);
	profile->pattern_blend = has_pat;
	profile->color_key = rk_rga3_task_uses_color_key(task);
	profile->overlap_copy = false;
	if (profile->pattern_blend && !profile->alpha_blend)
		return -EOPNOTSUPP;
	if (profile->pattern_blend && task->pat.rotate_mode)
		return -EOPNOTSUPP;
	ret = rk_rga3_choose_blend_layers(task, profile);
	if (ret)
		return ret;

	ret = rk_rga3_rotate_flags(task, &profile->rotate_flags);
	if (ret)
		return ret;
	/* The BSP wire/canvas transform for pattern blend is not established. */
	if (profile->pattern_blend &&
	    (profile->rotate_flags ||
	     (task->rotate_mode &&
	      (task->rotate_mode != 1 || task->sina ||
	       task->cosa != 65536))))
		return -EOPNOTSUPP;
	if ((profile->rotate_flags & RK_RGA3_ROT_BIT_ROT_90) &&
	    rk_rga_format_is_rga3_yuv422_rotate_blocked(task->src.format))
		return -EOPNOTSUPP;

	/*
	 * The legacy librga transform path submits the 90/270-degree
	 * destination window pre-swapped (act_w carries the canvas height)
	 * while the vir strides stay in canvas orientation, exactly as the
	 * vendor driver expects before it un-swaps.  The emitters and the
	 * scale check consume that wire form directly, but the rectangle,
	 * tile, and subsampling-alignment validators below must see the
	 * canvas orientation or every genuine rotate request fails the
	 * act-versus-vir bound the vendor explicitly exempts.  The
	 * pattern-blend rotate path keeps its historical canvas-form model;
	 * its wire-form semantics remain unresolved against the vendor.
	 */
	dst = task->dst;
	if ((profile->rotate_flags & RK_RGA3_ROT_BIT_ROT_90) &&
	    !profile->pattern_blend)
		swap(dst.act_w, dst.act_h);

	ret = rk_rga3_hw_rd_mode(task->src.rd_mode, &profile->src_mode);
	if (ret)
		return ret;
	ret = rk_rga3_hw_rd_mode(task->dst.rd_mode, &profile->dst_mode);
	if (ret)
		return ret;
	if (profile->pattern_blend) {
		ret = rk_rga3_hw_rd_mode(task->pat.rd_mode, &profile->bg_mode);
		if (ret)
			return ret;
	} else {
		profile->bg_mode = profile->dst_mode;
	}
	if (profile->src_mode == 2 || profile->dst_mode == 2 ||
	    profile->bg_mode == 2) {
		if (profile->alpha_blend || profile->pattern_blend ||
		    profile->color_key)
			return -EOPNOTSUPP;
		if (task->src.yrgb_addr == task->dst.yrgb_addr)
			return -EOPNOTSUPP;
	}
	if (profile->dst_mode == 2 &&
	    (task->dst.x_offset || task->dst.y_offset))
		return -EOPNOTSUPP;
	if (profile->alpha_blend && !profile->pattern_blend &&
	    profile->bg_mode == 1 && profile->dst_mode == 1)
		return -EOPNOTSUPP;

	ret = rk_rga3_validate_image(&task->src, false);
	if (ret)
		return ret;
	ret = rk_rga3_validate_tile_image(&task->src, true);
	if (ret)
		return ret;

	ret = rk_rga3_validate_image(&dst, true);
	if (ret)
		return ret;
	ret = rk_rga3_validate_tile_image(&dst, false);
	if (ret)
		return ret;
	if (profile->pattern_blend) {
		ret = rk_rga3_validate_image(&task->pat, false);
		if (ret)
			return ret;
		ret = rk_rga3_validate_tile_image(&task->pat, true);
		if (ret)
			return ret;
		if (task->pat.act_w != task->dst.act_w ||
		    task->pat.act_h != task->dst.act_h)
			return -EOPNOTSUPP;
	}

	ret = rk_rga3_check_scale(task, profile);
	if (ret)
		return ret;

	ret = rk_rga3_format_info(task->src.format, false,
				  &profile->src_fmt);
	if (ret)
		return ret;
	ret = rk_rga3_validate_yuv_geometry(&task->src,
						   &profile->src_fmt);
	if (ret)
		return ret;
	if (profile->src_mode == 1 &&
	    !rk_rga3_fbc_format_supported(task->src.format, false))
		return -EOPNOTSUPP;
	if (profile->src_mode == 2 &&
	    !rk_rga3_tile_format_supported(task->src.format))
		return -EOPNOTSUPP;
	ret = rk_rga3_format_info(task->dst.format, true,
				  &profile->dst_fmt);
	if (ret)
		return ret;
	ret = rk_rga3_validate_yuv_geometry(&dst, &profile->dst_fmt);
	if (ret)
		return ret;
	if (task->full_csc.flag &&
	    !rk_rga3_full_csc_is_r2y_bt709l_compat(task, &profile->src_fmt,
						      &profile->dst_fmt))
		return -EOPNOTSUPP;
	if (profile->dst_mode == 1 &&
	    !rk_rga3_fbc_format_supported(task->dst.format, true))
		return -EOPNOTSUPP;
	if (profile->dst_mode == 2 &&
	    !rk_rga3_tile_format_supported(task->dst.format))
		return -EOPNOTSUPP;
	if (profile->color_key &&
	    (profile->src_mode || profile->dst_mode ||
	     !profile->src_fmt.rgb || !profile->dst_fmt.rgb))
		return -EOPNOTSUPP;
	profile->overlap_copy = !profile->alpha_blend &&
				(task->src.yrgb_addr == task->dst.yrgb_addr ||
				 task->dst.x_offset || task->dst.y_offset);
	if (!profile->alpha_blend && !profile->overlap_copy)
		return 0;

	ret = rk_rga3_format_info(profile->pattern_blend ? task->pat.format :
				  task->dst.format, false,
				  &profile->bg_fmt);
	if (ret)
		return ret;
	ret = rk_rga3_validate_yuv_geometry(profile->pattern_blend ?
						   &task->pat : &dst,
						   &profile->bg_fmt);
	if (ret)
		return ret;
	if (profile->bg_mode == 1 &&
	    !rk_rga3_fbc_format_supported(profile->pattern_blend ?
					  task->pat.format : task->dst.format,
					  false))
		return -EOPNOTSUPP;
	if (!profile->alpha_blend)
		return 0;

	/*
	 * Keep the alpha subset to the formats emitted by librga/ffmpeg:
	 * RGB/RGBA pattern over an RGB destination, the default RKMPP overlay
	 * path where RGB/RGBA pattern data converts into a YUV write domain,
	 * and librga no-pattern A+B->B updates where foreground/background/
	 * writeback are semiplanar YUV formats.
	 */
	if (profile->pattern_blend) {
		if (!profile->bg_fmt.rgb)
			return -EOPNOTSUPP;
		if (!profile->dst_fmt.rgb &&
		    !(profile->dst_fmt.yuv &&
		      (profile->src_fmt.yuv || profile->src_fmt.rgb)))
			return -EOPNOTSUPP;
	} else if (profile->dst_fmt.yuv) {
		if (!profile->src_fmt.yuv || !profile->src_fmt.yuv_sp ||
		    !profile->dst_fmt.yuv_sp)
			return -EOPNOTSUPP;
	} else if (!profile->bg_fmt.rgb) {
		return -EOPNOTSUPP;
	}

	return 0;
}

static void rk_rga_task_plan_copy_semantics(struct rk_rga_task_plan *plan,
					    const struct rga_req *task)
{
	plan->render_mode = task->render_mode;
	plan->src = task->src;
	plan->dst = task->dst;
	plan->pat = task->pat;
	plan->alpha_rop_flag = task->alpha_rop_flag;
	plan->interp = task->interp;
	plan->color_key_max = task->color_key_max;
	plan->color_key_min = task->color_key_min;
	plan->fg_color = task->fg_color;
	plan->bg_color = task->bg_color;
	plan->gr_color = task->gr_color;
	plan->fading = task->fading;
	plan->PD_mode = task->PD_mode;
	plan->rop_code = task->rop_code;
	plan->bsfilter_flag = task->bsfilter_flag;
	plan->palette_mode = task->palette_mode;
	plan->yuv2rgb_mode = task->yuv2rgb_mode;
	plan->endian_mode = task->endian_mode;
	plan->alpha_rop_mode = task->alpha_rop_mode;
	plan->src_trans_mode = task->src_trans_mode;
	plan->dither_mode = task->dither_mode;
	plan->full_csc = task->full_csc;
	plan->mosaic_info = task->mosaic_info;
	plan->osd_info = task->osd_info;
	plan->pre_intr_info = task->pre_intr_info;
	plan->fg_global_alpha = task->fg_global_alpha;
	plan->bg_global_alpha = task->bg_global_alpha;
	plan->feature = task->feature;
	plan->full_csc_clip = task->full_csc_clip;
	plan->rgba5551_alpha = task->rgba5551_alpha;
	plan->gauss_config = task->gauss_config;
}

#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
static void rk_rga_kunit_plan_free(void *data)
{
	kfree(data);
}

/*
 * A direct-emitter fixture builds its plan on a job that is never torn down,
 * so nothing would free the last one.  Hand it to the running test instead.
 */
static void rk_rga_kunit_own_plan(struct rk_rga_task_plan *plan)
{
	struct kunit *test = kunit_get_current_test();

	if (test && !kunit_add_action(test, rk_rga_kunit_plan_free, plan))
		plan->kunit_test = test;
}
#endif

static void rk_rga_task_plan_free(struct rk_rga_task_plan *plan)
{
#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
	if (plan && plan->kunit_test) {
		kunit_release_action(plan->kunit_test, rk_rga_kunit_plan_free,
				     plan);
		return;
	}
#endif
	kfree(plan);
}

/*
 * Make the source the bottom layer.  The global alphas stay where they are:
 * they belong to the layers, not the images, in the vendor driver, and ffmpeg's
 * overlay relies on the source's value fading the image that ends up on top.
 */
static void rk_rga3_swap_blend_layers(struct rk_rga_task_plan *plan)
{
	struct rk_rga3_bitblt_profile *profile = &plan->profile.rga3_bitblt;

	swap(plan->src, plan->pat);
	swap(profile->src_fmt, profile->bg_fmt);
	swap(profile->src_mode, profile->bg_mode);
	/* SRC/DST modes come in pairs; XOR and CLEAR treat both layers alike. */
	if (plan->PD_mode >= RK_RGA_ALPHA_BLEND_SRC &&
	    plan->PD_mode < RK_RGA_ALPHA_BLEND_XOR)
		plan->PD_mode = ((plan->PD_mode - 1) ^ 1) + 1;
}

static int rk_rga_task_plan_build(struct rk_rga_job *job,
				  enum rk_rga_hw_type hw_type)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	struct rga_req validation_task;
	const struct rga_req *validate_task;
	const struct rga_req *task;
	struct rk_rga_task_plan *plan;
	int ret;

	if (!exec || !job->tasks || job->current_task >= job->task_count)
		return -EINVAL;
	if (exec->plan)
		return exec->plan->hw_type == hw_type ? 0 : -EXDEV;

	task = &job->tasks[job->current_task];
	validate_task = rk_rga_job_validation_task(job, job->current_task,
						   &validation_task);
	plan = kzalloc(sizeof(*plan), GFP_KERNEL);
	if (!plan)
		return -ENOMEM;
	plan->hw_type = hw_type;
	rk_rga_task_plan_copy_semantics(plan, task);

	if (hw_type == RK_RGA_HW_RGA3) {
		if (task->render_mode != RK_RGA_RENDER_BITBLT) {
			ret = -EOPNOTSUPP;
			goto err_free;
		}
		ret = rk_rga3_validate_bitblt(validate_task,
					      &plan->profile.rga3_bitblt);
		if (!ret && plan->profile.rga3_bitblt.swap_layers)
			rk_rga3_swap_blend_layers(plan);
	} else if (hw_type == RK_RGA_HW_RGA2) {
		switch (task->render_mode) {
		case RK_RGA_RENDER_BITBLT:
			ret = rk_rga2_validate_bitblt(
				validate_task, &plan->profile.rga2_bitblt);
			plan->uses_rop = rk_rga2_task_uses_rop(validate_task);
			plan->uses_color_key =
				rk_rga2_task_uses_color_key(validate_task);
			plan->uses_quantize =
				rk_rga2_task_uses_quantize(validate_task);
			break;
		case RK_RGA_RENDER_COLOR_FILL:
			ret = rk_rga2_validate_color_fill(
				validate_task, &plan->profile.rga2_fill);
			break;
		case RK_RGA_RENDER_COLOR_PALETTE:
			ret = rk_rga2_validate_color_palette(
				validate_task, &plan->profile.rga2_palette);
			if (!ret)
				ret = rk_rga2_palette_shift(validate_task,
							&plan->palette_shift);
			break;
		case RK_RGA_RENDER_UPDATE_PALETTE:
			ret = rk_rga2_validate_update_palette(validate_task);
			break;
		default:
			ret = -EOPNOTSUPP;
			break;
		}
	} else {
		ret = -EOPNOTSUPP;
	}
	if (ret)
		goto err_free;

	/* A fully validated immutable plan becomes visible as one publication. */
	smp_store_release(&exec->plan, plan);
	return 0;

err_free:
	kfree(plan);
	return ret;
}

static const struct rk_rga_task_plan *
rk_rga_task_exec_plan(const struct rk_rga_task_exec *exec)
{
	/* Pair with task-plan release publication after validation completes. */
	return exec ? smp_load_acquire(&exec->plan) : NULL;
}

static int rk_rga_emitter_require_plan(struct rk_rga_job *job,
				       enum rk_rga_hw_type hw_type,
				       const struct rk_rga_task_plan **plan)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	int ret;

	if (!exec)
		return -EINVAL;
#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
	/*
	 * Direct emitter fixtures deliberately mutate one synthetic request
	 * between calls and never install the execution record on hardware.
	 * Rebuild only those fixture plans; a scheduled execution keeps the
	 * single immutable plan published by backend_prepare().
	 */
	if (!exec->hw) {
		struct rk_rga_task_plan *old_plan;

		old_plan = xchg(&exec->plan, NULL);
		rk_rga_task_plan_free(old_plan);
	}
#endif
	*plan = rk_rga_task_exec_plan(exec);
	if (!*plan) {
		ret = rk_rga_task_plan_build(job, hw_type);
		if (ret)
			return ret;
#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
		if (!exec->hw)
			rk_rga_kunit_own_plan(exec->plan);
#endif
		*plan = rk_rga_task_exec_plan(exec);
	}
	if (!*plan || (*plan)->hw_type != hw_type)
		return -EUCLEAN;

	return 0;
}

static int rk_rga3_emit_read_window(struct rk_rga_job *job,
				    const struct rga_img_info_t *img,
				    const struct rk_rga3_format_info *rd_fmt,
				    const struct rk_rga3_format_info *dst_fmt,
				    u32 rd_mode, u32 rotate_flags,
				    u32 dst_w, u32 dst_h, u32 base,
				    bool align_src_size, u8 yuv2rgb_mode,
				    bool rotate_dst_size)
{
	u32 hw_src_w = img->act_w;
	u32 hw_src_h = img->act_h;
	u32 hw_dst_w = dst_w;
	u32 hw_dst_h = dst_h;
	u32 x_factor;
	u32 y_factor;
	u32 stride;
	u32 uv_stride;
	u32 src_size;
	u32 act_off;
	u32 act_size;
	u32 dst_size;
	u32 width;
	u32 height;
	u32 reg = 0;
	bool x_up;
	bool y_up;
	bool x_bypass;
	bool y_bypass;
	int ret;

	if (rotate_flags & RK_RGA3_ROT_BIT_ROT_90) {
		hw_src_w = img->act_h;
		hw_src_h = img->act_w;
		if (rotate_dst_size) {
			hw_dst_w = dst_h;
			hw_dst_h = dst_w;
		}
	}

	ret = rk_rga3_scale_axis(hw_src_w, hw_dst_w, &x_factor,
				 &x_up, &x_bypass);
	if (ret)
		return ret;
	ret = rk_rga3_scale_axis(hw_src_h, hw_dst_h, &y_factor,
				 &y_up, &y_bypass);
	if (ret)
		return ret;
	ret = rk_rga3_read_strides(img, rd_fmt, rd_mode, &stride,
				   &uv_stride);
	if (ret)
		return ret;

	if (check_add_overflow((u32)img->act_w, (u32)img->x_offset,
			       &width) ||
	    check_add_overflow((u32)img->act_h, (u32)img->y_offset,
			       &height))
		return -EOVERFLOW;
	if (align_src_size || rd_mode == 1) {
		width = ALIGN(width, 16);
		height = ALIGN(height, 16);
	}

	ret = rk_rga3_pack_pair(width, height, &src_size);
	if (ret)
		return ret;
	ret = rk_rga3_pack_pair(img->x_offset, img->y_offset, &act_off);
	if (ret)
		return ret;
	ret = rk_rga3_pack_pair(img->act_w, img->act_h, &act_size);
	if (ret)
		return ret;
	ret = rk_rga3_pack_pair(hw_dst_w, hw_dst_h, &dst_size);
	if (ret)
		return ret;

	reg = RK_RGA3_WIN0_ENABLE |
	      FIELD_PREP(RK_RGA3_WIN0_RD_MODE, rd_mode) |
	      FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, rd_fmt->pic_format) |
	      FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, rd_fmt->bus_format) |
	      FIELD_PREP(RK_RGA3_WIN0_PIX_SWAP, rd_fmt->pix_swap) |
	      FIELD_PREP(RK_RGA3_WIN0_YC_SWAP, rd_fmt->yc_swap) |
	      FIELD_PREP(RK_RGA3_WIN0_ROT,
			 !!(rotate_flags & RK_RGA3_ROT_BIT_ROT_90)) |
	      FIELD_PREP(RK_RGA3_WIN0_XMIRROR,
			 !!(rotate_flags & RK_RGA3_ROT_BIT_X_MIRROR)) |
	      FIELD_PREP(RK_RGA3_WIN0_YMIRROR,
			 !!(rotate_flags & RK_RGA3_ROT_BIT_Y_MIRROR)) |
	      FIELD_PREP(RK_RGA3_WIN0_HOR_BY, x_bypass) |
	      FIELD_PREP(RK_RGA3_WIN0_HOR_UP, x_up) |
	      FIELD_PREP(RK_RGA3_WIN0_VER_BY, y_bypass) |
	      FIELD_PREP(RK_RGA3_WIN0_VER_UP, y_up);

	if (rd_fmt->yuv10) {
		if (rd_mode == 1 || rk_rga_img_yuv10_compact(img))
			reg |= RK_RGA3_WIN0_YUV10_COMPACT;
		if (rd_mode == 0 && img->is_10b_endian)
			reg |= RK_RGA3_WIN0_ENDIAN_MODE;
	}

	if (rd_fmt->rgb && dst_fmt->yuv)
		reg |= RK_RGA3_WIN0_R2Y_EN |
		       FIELD_PREP(RK_RGA3_WIN0_CSC_MODE,
				  rk_rga3_r2y_mode(yuv2rgb_mode));
	else if (rd_fmt->yuv && dst_fmt->rgb)
		reg |= RK_RGA3_WIN0_Y2R_EN |
		       FIELD_PREP(RK_RGA3_WIN0_CSC_MODE,
				  rk_rga3_y2r_mode(yuv2rgb_mode));

	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_RD_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_Y_BASE_OFFSET,
			 lower_32_bits(img->yrgb_addr));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_U_BASE_OFFSET,
			 lower_32_bits(img->uv_addr));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_V_BASE_OFFSET,
			 lower_32_bits(img->v_addr));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_VIR_STRIDE_OFFSET,
			 stride);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_SRC_SIZE_OFFSET,
			 src_size);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_ACT_OFF_OFFSET,
			 act_off);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_ACT_SIZE_OFFSET,
			 act_size);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_DST_SIZE_OFFSET,
			 dst_size);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_SCL_FAC_OFFSET,
			 x_factor | (y_factor << 16));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET,
			 uv_stride);

	return 0;
}

static int rk_rga3_emit_win0(struct rk_rga_job *job,
			     const struct rk_rga_task_plan *task,
			     const struct rk_rga3_format_info *src_fmt,
			     const struct rk_rga3_format_info *dst_fmt,
			     u32 rd_mode, u32 rotate_flags)
{
	return rk_rga3_emit_read_window(job, &task->src, src_fmt, dst_fmt,
					rd_mode, rotate_flags,
					task->dst.act_w, task->dst.act_h,
					RK_RGA3_WIN0_RD_CTRL_OFFSET, true,
					task->yuv2rgb_mode, true);
}

/*
 * The write base is the surface's: the engine has no usable write offset, so a
 * destination window that does not start at the origin is placed by the overlay
 * unit instead (see overlap_copy).
 */
static int rk_rga3_emit_wr(struct rk_rga_job *job,
			   const struct rk_rga_task_plan *task,
			   const struct rk_rga3_format_info *dst_fmt,
			   u32 wr_mode)
{
	__u64 y_addr = task->dst.yrgb_addr;
	__u64 u_addr = task->dst.uv_addr;
	__u64 v_addr = task->dst.v_addr;
	u32 stride;
	u32 uv_stride;
	u32 reg;
	u8 pix_swap = dst_fmt->pix_swap;
	int ret;

	if (wr_mode == 1) {
		size_t header_words;
		size_t header_size;
		u32 aligned_h = ALIGN((u32)task->dst.vir_h, 16);

		ret = rk_rga_fbc_strides(&task->dst, &stride, &uv_stride);
		if (ret)
			return ret;
		if (check_mul_overflow((size_t)stride, (size_t)aligned_h,
				       &header_words))
			return -EOVERFLOW;
		header_size = header_words >> 2;
		if (check_add_overflow(u_addr, (__u64)header_size, &u_addr))
			return -EOVERFLOW;

		switch (task->dst.format) {
		case RK_RGA_FORMAT_RGBA_8888:
		case RK_RGA_FORMAT_RGBX_8888:
			pix_swap = 0;
			break;
		case RK_RGA_FORMAT_BGRA_8888:
		case RK_RGA_FORMAT_BGRX_8888:
			pix_swap = 1;
			break;
		default:
			break;
		}
	} else {
		if (wr_mode == 2) {
			ret = rk_rga3_tile_stride(task->dst.vir_w,
						  dst_fmt->pixel_width,
						  &stride);
			if (ret)
				return ret;
			uv_stride = dst_fmt->yuv420_sp ?
				    ALIGN((u32)task->dst.vir_w * 8, 16) >> 3 :
				    stride;
		} else {
			ret = rk_rga3_stride(task->dst.vir_w,
					     dst_fmt->pixel_width, &stride);
			if (ret)
				return ret;
			uv_stride = dst_fmt->yuv_sp ?
				    ALIGN((u32)task->dst.vir_w, 16) >> 2 :
				    stride;
		}
	}

	reg = FIELD_PREP(RK_RGA3_WR_MODE, wr_mode) |
	      RK_RGA3_WR_FBCE_SPARSE_EN |
	      FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, dst_fmt->pic_format) |
	      FIELD_PREP(RK_RGA3_WR_FORMAT, dst_fmt->bus_format) |
	      FIELD_PREP(RK_RGA3_WR_PIX_SWAP, pix_swap) |
	      FIELD_PREP(RK_RGA3_WR_OUTSTANDING_MAX, 0xf) |
	      FIELD_PREP(RK_RGA3_WR_YC_SWAP, dst_fmt->yc_swap);

	if (dst_fmt->yuv10) {
		if (wr_mode == 1 || rk_rga_img_yuv10_compact(&task->dst))
			reg |= RK_RGA3_WR_YUV10_COMPACT;
		if (wr_mode == 0 && task->dst.is_10b_endian)
			reg |= RK_RGA3_WR_ENDIAN_MODE;
	}

	rk_rga_cmd_write(job, RK_RGA3_WR_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, RK_RGA3_WR_FBCE_CTRL_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA3_WR_VIR_STRIDE_OFFSET, stride);
	rk_rga_cmd_write(job, RK_RGA3_WR_PL_VIR_STRIDE_OFFSET, uv_stride);
	rk_rga_cmd_write(job, RK_RGA3_WR_Y_BASE_OFFSET,
			 lower_32_bits(y_addr));
	rk_rga_cmd_write(job, RK_RGA3_WR_U_BASE_OFFSET,
			 lower_32_bits(u_addr));
	rk_rga_cmd_write(job, RK_RGA3_WR_V_BASE_OFFSET,
			 lower_32_bits(v_addr));

	return 0;
}

static int rk_rga2_stride(const struct rga_img_info_t *img,
			  const struct rk_rga2_format_info *fmt,
			  u32 *stride, u32 *uv_stride)
{
	u32 bytes;

	if (fmt->y4) {
		*stride = (u32)img->vir_w / 2;
		*uv_stride = 0;
		return 0;
	}
	if (check_mul_overflow((u32)img->vir_w, (u32)fmt->pixel_width,
			       &bytes))
		return -EOVERFLOW;

	*stride = ALIGN(bytes, 4);
	*uv_stride = 0;

	if (fmt->plane_width) {
		u32 uv_width;

		if (check_mul_overflow((u32)(img->vir_w / fmt->x_div),
				       (u32)fmt->plane_width, &uv_width))
			return -EOVERFLOW;
		*uv_stride = ALIGN(uv_width, 4);
	}

	return 0;
}

static int rk_rga2_image_offsets(const struct rga_img_info_t *img,
				 const struct rk_rga2_format_info *fmt,
				 u32 *y_offset, u32 *uv_offset)
{
	u32 stride;
	u32 uv_stride;
	u32 y;
	u32 x;
	int ret;

	ret = rk_rga2_stride(img, fmt, &stride, &uv_stride);
	if (ret)
		return ret;

	if (check_mul_overflow((u32)img->y_offset, stride, &y))
		return -EOVERFLOW;
	if (check_mul_overflow((u32)img->x_offset, (u32)fmt->pixel_width,
			       &x))
		return -EOVERFLOW;
	if (fmt->y4)
		x /= 2;
	/*
	 * x_offset is a pixel count (ABI.rst) while the row stride is a byte
	 * stride, so a compact 10-bit raster has to convert.  RGA2 rejects
	 * incompact 10-bit sources, so yuv10 here always means 10 bits per
	 * pixel -- the same x_offset * pixel_depth / 8 the BSP applies in
	 * rga2_reg_info.c.
	 */
	if (fmt->yuv10)
		x = x * 10 / 8;
	if (check_add_overflow(y, x, y_offset))
		return -EOVERFLOW;

	*uv_offset = 0;
	if (fmt->plane_width) {
		u32 uv_y;
		u32 uv_x;

		if (check_mul_overflow((u32)(img->y_offset / fmt->y_div),
				       uv_stride, &uv_y))
			return -EOVERFLOW;
		if (check_mul_overflow((u32)(img->x_offset / fmt->x_div),
				       (u32)fmt->plane_width, &uv_x))
			return -EOVERFLOW;
		if (fmt->yuv10)
			uv_x = uv_x * 10 / 8;
		if (check_add_overflow(uv_y, uv_x, uv_offset))
			return -EOVERFLOW;
	}

	return 0;
}

static int rk_rga2_addr_add_u64(__u64 base, u64 offset, __u64 *addr)
{
	if (check_add_overflow(base, offset, addr))
		return -EOVERFLOW;

	return 0;
}

static int rk_rga2_addr_add_mul(__u64 base, u32 value, u32 scale,
				__u64 *addr)
{
	u64 offset;

	if (check_mul_overflow((u64)value, (u64)scale, &offset))
		return -EOVERFLOW;

	return rk_rga2_addr_add_u64(base, offset, addr);
}

static int rk_rga2_select_dst_addresses(const struct rga_img_info_t *dst,
					const struct rk_rga2_format_info *fmt,
					const struct rk_rga2_transform *transform,
					u32 stride, u32 uv_stride,
					__u64 y_lt, __u64 u_lt, __u64 v_lt,
					__u64 *y_addr, __u64 *u_addr,
					__u64 *v_addr)
{
	__u64 y_ld;
	__u64 y_rt;
	__u64 y_rd;
	__u64 u_ld = 0;
	__u64 u_rt = 0;
	__u64 u_rd = 0;
	__u64 v_ld = 0;
	__u64 v_rt = 0;
	__u64 v_rd = 0;
	u64 offset;
	u32 right;
	u32 row;
	int ret;

	if (fmt->y4) {
		ret = rk_rga2_addr_add_mul(y_lt, dst->act_h - 1, stride,
					   &y_ld);
		if (ret)
			return ret;
		right = dst->act_w / 2 - 1;
		ret = rk_rga2_addr_add_u64(y_lt, right, &y_rt);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_u64(y_ld, right, &y_rd);
		if (ret)
			return ret;
	} else if (fmt->packed_yuv422) {
		ret = rk_rga2_addr_add_mul(y_lt, dst->act_h - 1, stride,
					   &y_ld);
		if (ret)
			return ret;
		if (check_mul_overflow((u32)dst->act_w, 2u, &right))
			return -EOVERFLOW;
		right--;
		ret = rk_rga2_addr_add_u64(y_lt, right, &y_rt);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_u64(y_ld, right, &y_rd);
		if (ret)
			return ret;
	} else if (fmt->packed_yuv420) {
		if (check_add_overflow((u32)dst->y_offset,
				       (u32)dst->act_h - 1, &row))
			return -EOVERFLOW;
		if (check_mul_overflow((u64)row, (u64)stride, &offset))
			return -EOVERFLOW;
		if (check_add_overflow(offset, (u64)dst->x_offset, &offset))
			return -EOVERFLOW;
		ret = rk_rga2_addr_add_u64(dst->yrgb_addr, offset, &y_ld);
		if (ret)
			return ret;
		if (check_mul_overflow((u32)dst->act_w, 2u, &right))
			return -EOVERFLOW;
		right--;
		ret = rk_rga2_addr_add_u64(y_lt, right, &y_rt);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_u64(y_ld, (u32)dst->act_w - 1, &y_rd);
		if (ret)
			return ret;
	} else {
		ret = rk_rga2_addr_add_mul(y_lt, dst->act_h - 1, stride,
					   &y_ld);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_mul(y_lt, dst->act_w - 1,
					   fmt->pixel_width, &y_rt);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_mul(y_ld, dst->act_w - 1,
					   fmt->pixel_width, &y_rd);
		if (ret)
			return ret;
	}

	if (fmt->plane_width) {
		u32 uv_h = dst->act_h / fmt->y_div;
		u32 uv_w = dst->act_w / fmt->x_div;

		ret = rk_rga2_addr_add_mul(u_lt, uv_h - 1, uv_stride,
					   &u_ld);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_mul(v_lt, uv_h - 1, uv_stride,
					   &v_ld);
		if (ret)
			return ret;
		if (check_mul_overflow(uv_w, (u32)fmt->plane_width, &right))
			return -EOVERFLOW;
		right--;
		ret = rk_rga2_addr_add_u64(u_lt, right, &u_rt);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_u64(v_lt, right, &v_rt);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_u64(u_ld, right, &u_rd);
		if (ret)
			return ret;
		ret = rk_rga2_addr_add_u64(v_ld, right, &v_rd);
		if (ret)
			return ret;
	}

	if (!transform->rot_90) {
		if (transform->y_mirror) {
			if (transform->x_mirror) {
				*y_addr = y_rd;
				*u_addr = u_rd;
				*v_addr = v_rd;
			} else {
				*y_addr = y_ld;
				*u_addr = u_ld;
				*v_addr = v_ld;
			}
		} else if (transform->x_mirror) {
			*y_addr = y_rt;
			*u_addr = u_rt;
			*v_addr = v_rt;
		} else {
			*y_addr = y_lt;
			*u_addr = u_lt;
			*v_addr = v_lt;
		}
	} else {
		if (transform->y_mirror) {
			if (transform->x_mirror) {
				*y_addr = y_ld;
				*u_addr = u_ld;
				*v_addr = v_ld;
			} else {
				*y_addr = y_rd;
				*u_addr = u_rd;
				*v_addr = v_rd;
			}
		} else if (transform->x_mirror) {
			*y_addr = y_lt;
			*u_addr = u_lt;
			*v_addr = v_lt;
		} else {
			*y_addr = y_rt;
			*u_addr = u_rt;
			*v_addr = v_rt;
		}
	}

	return 0;
}

static void rk_rga2_scale_down_bilinear_protect(u32 src, u32 dst,
						u32 *factor,
						u32 *active_src)
{
	u32 offset = (1 << RK_RGA2_BILINEAR_PREC) >> 1;
	u32 param = ((u64)src << RK_RGA2_BILINEAR_PREC) / dst;
	u64 final_coor;
	u64 final_limit = (u64)(src - 1) << RK_RGA2_BILINEAR_PREC;
	u32 final_steps;

	/*
	 * The last destination point must fall strictly between two source
	 * pixels, and inside the source; land on one and the step is too big.
	 */
	for (;;) {
		final_coor = offset + (u64)param * (dst - 1);
		if (final_coor < final_limit &&
		    (final_coor & ((1 << RK_RGA2_BILINEAR_PREC) - 1)))
			break;
		param--;
	}

	final_steps = DIV_ROUND_UP_ULL(final_coor,
				       1 << RK_RGA2_BILINEAR_PREC);
	*factor = param | (offset << 16);
	*active_src = final_steps + 1;
}

static u32 rk_rga2_scale_down_average_factor(u32 src, u32 dst)
{
	u32 param = div_u64((u64)dst << 16, src) + 1;

	while (param && (u64)param * (src - 1) > (u64)dst << 16)
		param--;

	return param;
}

static int rk_rga2_scale_factor(u32 src, u32 dst, u8 interp, u32 *mode,
				u32 *factor, bool *filter, u32 *active_src)
{
	u32 param;

	*filter = false;
	*active_src = src;
	if (src == dst) {
		*mode = RK_RGA2_SCALE_BYPASS;
		*factor = 0;
		return 0;
	}

	if (src > dst) {
		*mode = RK_RGA2_SCALE_DOWN;
		if (interp == RK_RGA2_INTERP_LINEAR) {
			param = ((u64)src << RK_RGA2_BILINEAR_PREC) / dst;
			if (param > 0xffff)
				return -EOPNOTSUPP;
			rk_rga2_scale_down_bilinear_protect(src, dst, factor,
							    active_src);
			*filter = true;
			return 0;
		}

		*factor = rk_rga2_scale_down_average_factor(src, dst);
		return 0;
	}

	*mode = RK_RGA2_SCALE_UP;
	if (dst <= 1)
		return -EINVAL;

	param = ((src - 1) << 16) / (dst - 1);
	*factor = param << 16;
	*filter = interp == RK_RGA2_INTERP_LINEAR;

	return 0;
}

static bool rk_rga2_format_needs_force_tile(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
	case RK_RGA_FORMAT_YCBCR_444_SP:
	case RK_RGA_FORMAT_YCRCB_444_SP:
		return true;
	default:
		return false;
	}
}

static bool rk_rga2_plan_needs_force_tile(const struct rk_rga_task_plan *task,
				     const struct rk_rga2_transform *transform,
				     u32 dst_w, u32 dst_h)
{
	if (task->src.act_w != dst_w || task->src.act_h != dst_h)
		return false;
	if (transform->src_rot_mode || transform->src_mir_mode)
		return false;

	return rk_rga2_format_needs_force_tile(task->src.format) ||
	       rk_rga2_format_needs_force_tile(task->dst.format);
}

static int rk_rga2_emit_src(struct rk_rga_job *job,
			    const struct rk_rga_task_plan *task,
			    const struct rk_rga2_format_info *src_fmt,
			    const struct rk_rga2_transform *transform)
{
	u32 stride;
	u32 uv_stride;
	u32 y_offset;
	u32 uv_offset;
	u32 dst_w = transform->rot_90 ? transform->dst_act_h :
		    transform->dst_act_w;
	u32 dst_h = transform->rot_90 ? transform->dst_act_w :
		    transform->dst_act_h;
	u32 h_mode;
	u32 v_mode;
	u32 x_factor;
	u32 y_factor;
	u32 src_info;
	__u64 y_addr;
	u32 u_addr = 0;
	u32 v_addr = 0;
	bool h_filter;
	bool v_filter;
	u32 active_w;
	u32 active_h;
	int ret;

	ret = rk_rga2_stride(&task->src, src_fmt, &stride, &uv_stride);
	if (ret)
		return ret;
	ret = rk_rga2_image_offsets(&task->src, src_fmt, &y_offset,
				    &uv_offset);
	if (ret)
		return ret;
	ret = rk_rga2_scale_factor(task->src.act_w, dst_w,
				   task->interp.horiz, &h_mode, &x_factor,
				   &h_filter, &active_w);
	if (ret)
		return ret;
	ret = rk_rga2_scale_factor(task->src.act_h, dst_h,
				   task->interp.verti, &v_mode, &y_factor,
				   &v_filter, &active_h);
	if (ret)
		return ret;
	if (rk_rga2_plan_needs_force_tile(task, transform, dst_w, dst_h)) {
		h_mode = RK_RGA2_SCALE_FORCE_TILE;
		v_mode = RK_RGA2_SCALE_FORCE_TILE;
		x_factor = 0;
		y_factor = 0;
		h_filter = false;
		v_filter = false;
		active_w = task->src.act_w;
		active_h = task->src.act_h;
	}

	/*
	 * The RGA2 vertical scale-up bicubic filter runs out of a fixed line
	 * buffer.  The BSP forces bilinear once the line feeding it reaches
	 * RK_RGA2_VSP_BICUBIC_LIMIT pixels (rga2_reg_info.c) rather than
	 * programming a mode the scaler cannot execute.  RK_RGA2_INTERP_AVERAGE
	 * is excluded because the BSP switch has no case for it and leaves the
	 * selection unclamped.  Force-tile never yields SCALE_UP, so this
	 * cannot undo the block above.
	 */
	if (v_mode == RK_RGA2_SCALE_UP && !v_filter &&
	    task->interp.verti != RK_RGA2_INTERP_AVERAGE &&
	    !((h_mode == RK_RGA2_SCALE_DOWN &&
	       dst_w < RK_RGA2_VSP_BICUBIC_LIMIT) ||
	      task->src.act_w < RK_RGA2_VSP_BICUBIC_LIMIT))
		v_filter = true;

	src_info = FIELD_PREP(RK_RGA2_SRC_RB_SWAP, src_fmt->rb_swap) |
		   FIELD_PREP(RK_RGA2_SRC_ALPHA_SWAP, src_fmt->alpha_swap) |
		   FIELD_PREP(RK_RGA2_SRC_UV_SWAP, src_fmt->uv_swap) |
		   FIELD_PREP(RK_RGA2_SRC_CSC_MODE, task->yuv2rgb_mode) |
		   FIELD_PREP(RK_RGA2_SRC_ROT_MODE,
			      transform->src_rot_mode) |
		   FIELD_PREP(RK_RGA2_SRC_MIR_MODE,
			      transform->src_mir_mode) |
		   FIELD_PREP(RK_RGA2_SRC_HSCL_MODE, h_mode) |
		   FIELD_PREP(RK_RGA2_SRC_VSCL_MODE, v_mode);
	if (h_filter) {
		if (h_mode == RK_RGA2_SCALE_UP)
			src_info |= RK_RGA2_SRC_HSP_MODE_SEL;
		else if (h_mode == RK_RGA2_SCALE_DOWN)
			src_info |= RK_RGA2_SRC_HSD_MODE_SEL;
	}
	if (v_filter) {
		if (v_mode == RK_RGA2_SCALE_UP)
			src_info |= RK_RGA2_SRC_VSP_MODE_SEL;
		else if (v_mode == RK_RGA2_SCALE_DOWN)
			src_info |= RK_RGA2_SRC_VSD_MODE_SEL;
	}
	if (src_fmt->yuv10)
		src_info |= RK_RGA2_SRC_YUV10_EN |
			    RK_RGA2_SRC_YUV10_ROUND_EN;
	if (task->uses_color_key)
		src_info |= FIELD_PREP(RK_RGA2_SRC_TRANS_MODE,
				       task->src_trans_mode) |
			    FIELD_PREP(RK_RGA2_SRC_TRANS_ENABLE,
				       task->src_trans_mode >> 1);

	src_info |= FIELD_PREP(RK_RGA2_SRC_FORMAT, src_fmt->hw_format);
	if (check_add_overflow(task->src.yrgb_addr, (__u64)y_offset,
			       &y_addr))
		return -EOVERFLOW;
	if (src_fmt->plane_width) {
		__u64 u64_addr;

		if (check_add_overflow(task->src.uv_addr,
				       (__u64)uv_offset, &u64_addr))
			return -EOVERFLOW;
		u_addr = lower_32_bits(u64_addr);
		if (check_add_overflow(task->src.v_addr,
				       (__u64)uv_offset, &u64_addr))
			return -EOVERFLOW;
		v_addr = lower_32_bits(u64_addr);
	} else if (src_fmt->yuv400) {
		u_addr = lower_32_bits(y_addr);
		v_addr = u_addr;
	}

	rk_rga_cmd_write(job, RK_RGA2_SRC_INFO_OFFSET, src_info);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE0_OFFSET,
			 lower_32_bits(y_addr));
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE1_OFFSET, u_addr);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE2_OFFSET, v_addr);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE3_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_VIR_INFO_OFFSET, stride >> 2);
	rk_rga_cmd_write(job, RK_RGA2_SRC_ACT_INFO_OFFSET,
			 (active_w - 1) | ((active_h - 1) << 16));
	rk_rga_cmd_write(job, RK_RGA2_SRC_X_FACTOR_OFFSET, x_factor);
	rk_rga_cmd_write(job, RK_RGA2_SRC_Y_FACTOR_OFFSET, y_factor);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BG_COLOR_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_TR_COLOR0_OFFSET,
			 task->uses_color_key ?
			 task->color_key_min : 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_TR_COLOR1_OFFSET,
			 task->uses_color_key ?
			 task->color_key_max : 0);

	return 0;
}

static int rk_rga2_emit_dst(struct rk_rga_job *job,
			    const struct rk_rga_task_plan *task,
			    const struct rk_rga2_format_info *dst_fmt,
			    const struct rk_rga2_format_info *pat_fmt,
			    bool src1_a1555_alpha,
			    const struct rk_rga2_transform *transform)
{
	struct rga_img_info_t dst;
	u32 stride;
	u32 uv_stride;
	u32 y_offset;
	u32 uv_offset;
	u32 dst_info;
	u32 src1_stride = 0;
	u32 src1_uv_stride;
	__u64 y_addr;
	__u64 u_addr = 0;
	__u64 v_addr = 0;
	int ret;

	dst = task->dst;
	dst.act_w = transform->dst_act_w;
	dst.act_h = transform->dst_act_h;

	ret = rk_rga2_stride(&dst, dst_fmt, &stride, &uv_stride);
	if (ret)
		return ret;
	ret = rk_rga2_image_offsets(&dst, dst_fmt, &y_offset, &uv_offset);
	if (ret)
		return ret;

	if (check_add_overflow(dst.yrgb_addr, (__u64)y_offset, &y_addr))
		return -EOVERFLOW;
	if (dst_fmt->plane_width) {
		if (check_add_overflow(dst.uv_addr, (__u64)uv_offset,
				       &u_addr))
			return -EOVERFLOW;
		if (check_add_overflow(dst.v_addr, (__u64)uv_offset,
				       &v_addr))
			return -EOVERFLOW;
	}
	ret = rk_rga2_select_dst_addresses(&dst, dst_fmt, transform, stride,
					   uv_stride, y_addr, u_addr, v_addr,
					   &y_addr, &u_addr, &v_addr);
	if (ret)
		return ret;

	dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, dst_fmt->hw_format) |
		   FIELD_PREP(RK_RGA2_DST_RB_SWAP, dst_fmt->rb_swap) |
		   FIELD_PREP(RK_RGA2_DST_ALPHA_SWAP, dst_fmt->alpha_swap) |
		   FIELD_PREP(RK_RGA2_DST_UV_SWAP, dst_fmt->uv_swap) |
		   FIELD_PREP(RK_RGA2_DST_CSC_MODE,
			      (task->yuv2rgb_mode >> 2) & 0x3) |
		   FIELD_PREP(RK_RGA2_DST_CSC_CLIP,
			      (task->yuv2rgb_mode >> 4) & 0x1);
	if (task->full_csc.flag & RK_RGA_FULL_CSC_ENABLE)
		dst_info |= RK_RGA2_DST_FULL_CSC_EN;
	if (dst_fmt->yuv400)
		dst_info |= RK_RGA2_DST_YUV400_EN;
	if (dst_fmt->y4)
		dst_info |= RK_RGA2_DST_Y4_EN;
	if (dst_fmt->y4_lut)
		dst_info |=
			FIELD_PREP(RK_RGA2_DST_DITHER_DOWN_EN,
				   task->alpha_rop_flag >> 5) |
			FIELD_PREP(RK_RGA2_DST_DITHER_MODE,
				   task->dither_mode);
	else if (rk_rga_format_is_565(task->dst.format) &&
		 (task->alpha_rop_flag & RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN))
		dst_info |= RK_RGA2_DST_DITHER_DOWN_EN;
	if (task->uses_quantize)
		dst_info |= RK_RGA2_DST_NN_QUANTIZE_EN;
	if (pat_fmt) {
		ret = rk_rga2_stride(&task->pat, pat_fmt, &src1_stride,
				     &src1_uv_stride);
		if (ret)
			return ret;

		dst_info |= FIELD_PREP(RK_RGA2_DST_SRC1_FORMAT,
				       pat_fmt->hw_format) |
			    FIELD_PREP(RK_RGA2_DST_SRC1_RB_SWAP,
				       pat_fmt->rb_swap) |
			    FIELD_PREP(RK_RGA2_DST_SRC1_ALPHA_SWAP,
				       pat_fmt->alpha_swap);
		if (src1_a1555_alpha)
			dst_info |= RK_RGA2_DST_SRC1_A1555_ALPHA_EN;
	}

	rk_rga_cmd_write(job, RK_RGA2_DST_INFO_OFFSET, dst_info);
	rk_rga_cmd_write(job, RK_RGA2_DST_BASE0_OFFSET, lower_32_bits(y_addr));
	if (dst_fmt->planar_420 && !dst_fmt->uv_swap) {
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE1_OFFSET,
				 lower_32_bits(v_addr));
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE2_OFFSET,
				 lower_32_bits(u_addr));
	} else {
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE1_OFFSET,
				 lower_32_bits(u_addr));
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE2_OFFSET,
				 lower_32_bits(v_addr));
	}
	rk_rga_cmd_write(job, RK_RGA2_DST_VIR_INFO_OFFSET,
			 (stride >> 2) | ((src1_stride >> 2) << 16));
	rk_rga_cmd_write(job, RK_RGA2_DST_ACT_INFO_OFFSET,
			 ((u32)dst.act_w - 1) |
			 (((u32)dst.act_h - 1) << 16));
	if (dst_fmt->y4_lut) {
		rk_rga_cmd_write(job, RK_RGA2_DST_Y4MAP_LUT0_OFFSET,
				 (u16)task->gr_color.gr_x_r |
				 ((u32)(u16)task->gr_color.gr_x_g << 16));
		rk_rga_cmd_write(job, RK_RGA2_DST_Y4MAP_LUT1_OFFSET,
				 (u16)task->gr_color.gr_y_r |
				 ((u32)(u16)task->gr_color.gr_y_g << 16));
	}

	return 0;
}

static u32 rk_rga2_pack_nn_quantize(__s16 r, __s16 g, __s16 b)
{
	return ((u32)r & RK_RGA2_NN_QUANTIZE_MASK) |
	       (((u32)g & RK_RGA2_NN_QUANTIZE_MASK) << 10) |
	       (((u32)b & RK_RGA2_NN_QUANTIZE_MASK) << 20);
}

static int rk_rga2_palette_src_stride(const struct rk_rga_task_plan *task,
				      u32 *stride)
{
	u32 bytes;

	bytes = DIV_ROUND_UP((u32)task->src.vir_w,
			     1U << task->palette_shift);
	*stride = ALIGN(bytes, 4);
	if (!*stride)
		return -EINVAL;

	return 0;
}

static int rk_rga2_emit_color_palette(struct rk_rga_job *job)
{
	const struct rk_rga_task_plan *task;
	const struct rk_rga2_palette_profile *profile;
	struct rk_rga2_transform transform = {
		.dst_act_w = 0,
		.dst_act_h = 0,
	};
	u32 src_stride;
	u32 src_offset;
	__u64 src_addr;
	u32 src_info;
	int ret;

	ret = rk_rga_emitter_require_plan(job, RK_RGA_HW_RGA2, &task);
	if (ret)
		return ret;
	if (task->render_mode != RK_RGA_RENDER_COLOR_PALETTE)
		return -EUCLEAN;
	profile = &task->profile.rga2_palette;
	transform.dst_act_w = task->dst.act_w;
	transform.dst_act_h = task->dst.act_h;
	ret = rk_rga2_palette_src_stride(task, &src_stride);
	if (ret)
		return ret;
	if (check_mul_overflow((u32)task->src.y_offset, src_stride,
			       &src_offset))
		return -EOVERFLOW;
	if (check_add_overflow(src_offset,
			       (u32)task->src.x_offset >>
			       (3 - task->palette_mode),
			       &src_offset))
		return -EOVERFLOW;
	if (check_add_overflow(task->src.yrgb_addr, (__u64)src_offset,
			       &src_addr))
		return -EOVERFLOW;

	src_info = FIELD_PREP(RK_RGA2_SRC_FORMAT,
			      task->palette_mode | 0xc) |
		   FIELD_PREP(RK_RGA2_SRC_CP_ENDIAN,
			      task->endian_mode & 0x1);

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA_RENDER_COLOR_PALETTE) |
			 RK_RGA2_MODE_INTR_CF_E);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE0_OFFSET,
			 lower_32_bits(src_addr));
	rk_rga_cmd_write(job, RK_RGA2_SRC_INFO_OFFSET, src_info);
	rk_rga_cmd_write(job, RK_RGA2_SRC_VIR_INFO_OFFSET, src_stride >> 2);
	rk_rga_cmd_write(job, RK_RGA2_SRC_ACT_INFO_OFFSET,
			 ((u32)task->src.act_w - 1) |
			 (((u32)task->src.act_h - 1) << 16));
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET, task->fg_color);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BG_COLOR_OFFSET, task->bg_color);

	ret = rk_rga2_emit_dst(job, task, &profile->dst_fmt, NULL, false,
			       &transform);
	if (ret)
		return ret;

	rk_rga_job_current_exec(job)->cmd_ready = true;

	return 0;
}

static int rk_rga2_emit_update_palette(struct rk_rga_job *job)
{
	const struct rk_rga_task_plan *task;
	int ret;

	ret = rk_rga_emitter_require_plan(job, RK_RGA_HW_RGA2, &task);
	if (ret)
		return ret;
	if (task->render_mode != RK_RGA_RENDER_UPDATE_PALETTE)
		return -EUCLEAN;

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA2_HW_RENDER_UPDATE_PALETTE) |
			 RK_RGA2_MODE_INTR_CF_E);
	/* Validation pins the table to 16x16 at the pattern origin. */
	rk_rga_cmd_write(job, RK_RGA2_PAT_CON_OFFSET,
			 ((u32)task->pat.act_w - 1) |
			 (((u32)task->pat.act_h - 1) << 8));
	rk_rga_cmd_write(job, RK_RGA2_FADING_CTRL_OFFSET,
			 (u32)task->fading.g << 8);
	rk_rga_cmd_write(job, RK_RGA2_MASK_BASE_OFFSET,
			 lower_32_bits(task->pat.yrgb_addr));

	rk_rga_job_current_exec(job)->cmd_ready = true;

	return 0;
}

static u32 rk_rga2_alpha_bitmap_ctrl1(void)
{
	u32 color_ctrl;
	u32 alpha_ctrl;

	color_ctrl = FIELD_PREP(GENMASK(0, 0),
				RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		     FIELD_PREP(GENMASK(1, 1),
				RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		     FIELD_PREP(GENMASK(4, 2), RK_RGA2_ALPHA_ONE) |
		     FIELD_PREP(GENMASK(7, 5),
				RK_RGA2_ALPHA_OPPOSITE_INVERSE) |
		     FIELD_PREP(GENMASK(11, 10), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(13, 12), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(14, 14), RK_RGA2_ALPHA_STRAIGHT) |
		     FIELD_PREP(GENMASK(15, 15), RK_RGA2_ALPHA_STRAIGHT);
	alpha_ctrl = FIELD_PREP(GENMASK(2, 0), RK_RGA2_ALPHA_ONE) |
		     FIELD_PREP(GENMASK(5, 3),
				RK_RGA2_ALPHA_OPPOSITE_INVERSE) |
		     FIELD_PREP(GENMASK(9, 8), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(11, 10), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(12, 12), RK_RGA2_ALPHA_STRAIGHT) |
		     FIELD_PREP(GENMASK(13, 13), RK_RGA2_ALPHA_STRAIGHT);

	return color_ctrl | (alpha_ctrl << 16);
}

static u32 rk_rga2_osd_alpha_ctrl1(void)
{
	u32 color_ctrl;
	u32 alpha_ctrl;

	color_ctrl = FIELD_PREP(GENMASK(0, 0),
				RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		     FIELD_PREP(GENMASK(1, 1), RK_RGA2_ALPHA_PRE_MULTIPLIED) |
		     FIELD_PREP(GENMASK(4, 2), RK_RGA2_ALPHA_ONE) |
		     FIELD_PREP(GENMASK(7, 5),
				RK_RGA2_ALPHA_OPPOSITE_INVERSE) |
		     FIELD_PREP(GENMASK(11, 10), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(13, 12), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(14, 14), RK_RGA2_ALPHA_STRAIGHT) |
		     FIELD_PREP(GENMASK(15, 15), RK_RGA2_ALPHA_STRAIGHT);
	alpha_ctrl = FIELD_PREP(GENMASK(2, 0), RK_RGA2_ALPHA_ONE) |
		     FIELD_PREP(GENMASK(5, 3),
				RK_RGA2_ALPHA_OPPOSITE_INVERSE) |
		     FIELD_PREP(GENMASK(9, 8), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(11, 10), RK_RGA2_ALPHA_PER_PIXEL) |
		     FIELD_PREP(GENMASK(12, 12), RK_RGA2_ALPHA_STRAIGHT) |
		     FIELD_PREP(GENMASK(13, 13), RK_RGA2_ALPHA_STRAIGHT);

	return color_ctrl | (alpha_ctrl << 16);
}

static u32
rk_rga2_color_key_alpha_ctrl1(const struct rk_rga2_bitblt_profile *profile)
{
	u32 src_blend = profile->src_fmt.alpha ? RK_RGA2_ALPHA_PER_PIXEL :
			RK_RGA2_ALPHA_GLOBAL;
	u32 dst_blend = profile->dst_fmt.alpha ? RK_RGA2_ALPHA_PER_PIXEL :
			RK_RGA2_ALPHA_GLOBAL;

	return FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_COLOR_M0,
			  RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_COLOR_M0,
			  RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M0,
			  RK_RGA2_ALPHA_ZERO) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M0,
			  RK_RGA2_ALPHA_ONE) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_CAL_M0, 0) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_CAL_M0, 0) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M0, dst_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M0, src_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M0,
			  RK_RGA2_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M0,
			  RK_RGA2_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M1,
			  RK_RGA2_ALPHA_ZERO) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M1,
			  RK_RGA2_ALPHA_ONE) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_CAL_M1, 0) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_CAL_M1, 0) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M1, dst_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M1, src_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M1,
			  RK_RGA2_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M1,
			  RK_RGA2_ALPHA_STRAIGHT);
}

static int rk_rga2_emit_src1_base(struct rk_rga_job *job,
				  const struct rga_img_info_t *img,
				  const struct rk_rga2_format_info *fmt)
{
	u32 stride;
	u32 uv_stride;
	u32 y_offset;
	u32 uv_offset;
	__u64 y_addr;
	int ret;

	ret = rk_rga2_stride(img, fmt, &stride, &uv_stride);
	if (ret)
		return ret;
	ret = rk_rga2_image_offsets(img, fmt, &y_offset, &uv_offset);
	if (ret)
		return ret;
	if (check_add_overflow(img->yrgb_addr, (__u64)y_offset, &y_addr))
		return -EOVERFLOW;

	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE3_OFFSET,
			 lower_32_bits(y_addr));

	return 0;
}

static void
rk_rga2_emit_color_key(struct rk_rga_job *job,
		       const struct rk_rga_task_plan *task,
		       const struct rk_rga2_bitblt_profile *profile)
{
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_0,
				    task->alpha_rop_flag) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL,
				    task->alpha_rop_flag >> 1) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE,
				    task->alpha_rop_mode));
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET,
			 rk_rga2_color_key_alpha_ctrl1(profile));
}

static int rk_rga2_emit_alpha_bitmap(struct rk_rga_job *job,
				     const struct rk_rga_task_plan *task,
				     const struct rk_rga2_format_info *pat_fmt)
{
	int ret;

	ret = rk_rga2_emit_src1_base(job, &task->pat, pat_fmt);
	if (ret)
		return ret;

	rk_rga_cmd_write(job, RK_RGA2_SRC_BG_COLOR_OFFSET,
			 (u32)task->rgba5551_alpha.alpha0 << 24);
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET,
			 (u32)task->rgba5551_alpha.alpha1 << 24);
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_0,
				    task->alpha_rop_flag) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL,
				    task->alpha_rop_flag >> 1) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE,
				    task->alpha_rop_mode));
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET,
			 rk_rga2_alpha_bitmap_ctrl1());

	return 0;
}

static int rk_rga2_emit_osd(struct rk_rga_job *job,
			    const struct rk_rga_task_plan *task,
			    const struct rk_rga2_format_info *pat_fmt)
{
	const struct rga_osd_mode_ctrl *mode = &task->osd_info.mode_ctrl;
	const struct rga_osd_invert_factor *cal = &task->osd_info.cal_factor;
	u32 fix_width = mode->block_fix_width / 2 - 1;
	u32 ctrl0;
	u32 ctrl1;
	int ret;

	ret = rk_rga2_emit_src1_base(job, &task->pat, pat_fmt);
	if (ret)
		return ret;

	ctrl0 = FIELD_PREP(RK_RGA2_OSD_CTRL0_MODE, mode->mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_DIRECTION,
			   mode->direction_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_WIDTH_MODE,
			   mode->width_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_BLOCK_COUNT,
			   mode->block_num - 1) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_FLAGS_INDEX,
			   mode->flags_index) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_FIX_WIDTH, fix_width);
	ctrl1 = FIELD_PREP(RK_RGA2_OSD_CTRL1_COLOR_MODE,
			   mode->color_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_FLAGS_MODE,
			   mode->invert_flags_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_DEFAULT_COLOR,
			   mode->default_color_sel) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_MODE,
			   mode->invert_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_THRESH,
			   mode->invert_thresh) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_A,
			   mode->invert_enable) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_Y,
			   mode->invert_enable >> 1) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_C,
			   mode->invert_enable >> 2) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_UNFIX_INDEX,
			   mode->unfix_index);

	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_0,
				    task->alpha_rop_flag) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL,
				    task->alpha_rop_flag >> 1) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE,
				    task->alpha_rop_mode));
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET,
			 rk_rga2_osd_alpha_ctrl1());
	rk_rga_cmd_write(job, RK_RGA2_OSD_CTRL0_OFFSET, ctrl0);
	rk_rga_cmd_write(job, RK_RGA2_OSD_CTRL1_OFFSET, ctrl1);
	rk_rga_cmd_write(job, RK_RGA2_OSD_INVERSION_CAL0_OFFSET,
			 ((u32)cal->crb_max << 24) |
			 ((u32)cal->crb_min << 16) |
			 ((u32)cal->yg_max << 8) |
			 cal->yg_min);
	rk_rga_cmd_write(job, RK_RGA2_OSD_INVERSION_CAL1_OFFSET,
			 ((u32)cal->alpha_max << 8) | cal->alpha_min);
	rk_rga_cmd_write(job, RK_RGA2_OSD_LAST_FLAGS0_OFFSET,
			 task->osd_info.last_flags0);
	rk_rga_cmd_write(job, RK_RGA2_OSD_LAST_FLAGS1_OFFSET,
			 task->osd_info.last_flags1);

	if (mode->color_mode) {
		u32 color0 = task->osd_info.bpp2_info.color0.value & 0xffffff;
		u32 color1 = task->osd_info.bpp2_info.color1.value & 0xffffff;

		rk_rga_cmd_write(job, RK_RGA2_OSD_COLOR0_OFFSET, color0);
		rk_rga_cmd_write(job, RK_RGA2_OSD_COLOR1_OFFSET, color1);
	}

	return 0;
}

static int rk_rga2_emit_simple_bitblt(struct rk_rga_job *job)
{
	const struct rk_rga_task_plan *task;
	const struct rk_rga2_bitblt_profile *profile;
	u32 quant_offset;
	u32 quant_scale;
	u32 rop_ctrl;
	int ret;

	ret = rk_rga_emitter_require_plan(job, RK_RGA_HW_RGA2, &task);
	if (ret)
		return ret;
	if (task->render_mode != RK_RGA_RENDER_BITBLT)
		return -EUCLEAN;
	profile = &task->profile.rga2_bitblt;

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA_RENDER_BITBLT) |
			 FIELD_PREP(RK_RGA2_MODE_BITBLT_MODE,
				    !!task->bsfilter_flag) |
			 /*
			  * BSP rga2_reg_info.c derives alpha_zero_key from
			  * alpha_rop_mode >> 4; librga's imcolorkey sets it
			  * through NormalRgaSetSrcTransModeInfo(zero_mode_en).
			  * Every other accepted RGA2 profile pins
			  * alpha_rop_mode to 0 or 1, so this is a no-op
			  * outside the color-key path.
			  */
			 FIELD_PREP(RK_RGA2_MODE_ALPHA_ZERO_KEY,
				    (task->alpha_rop_mode >> 4) & 0x1) |
			 RK_RGA2_MODE_INTR_CF_E |
			 FIELD_PREP(RK_RGA2_MODE_OSD_EN, profile->osd) |
			 FIELD_PREP(RK_RGA2_MODE_MOSAIC_EN,
				    !!task->mosaic_info.enable) |
			 FIELD_PREP(RK_RGA2_MODE_SRC_GAUSS_EN,
				    !!task->gauss_config.size));

	ret = rk_rga2_emit_src(job, task, &profile->src_fmt,
			       &profile->transform);
	if (ret)
		return ret;
	ret = rk_rga2_emit_dst(job, task, &profile->dst_fmt,
			       (profile->alpha_bitmap || profile->osd) ?
			       &profile->pat_fmt : NULL,
			       profile->alpha_bitmap, &profile->transform);
	if (ret)
		return ret;

	if (profile->alpha_bitmap) {
		ret = rk_rga2_emit_alpha_bitmap(job, task, &profile->pat_fmt);
		if (ret)
			return ret;
	} else if (profile->osd) {
		ret = rk_rga2_emit_osd(job, task, &profile->pat_fmt);
		if (ret)
			return ret;
	} else if (profile->color_key) {
		rk_rga2_emit_color_key(job, task, profile);
	} else if (task->uses_rop) {
		ret = rk_rga2_rop_ctrl(task->rop_code, &rop_ctrl);
		if (ret)
			return ret;
		rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
				 FIELD_PREP(RK_RGA2_ALPHA_ROP_0,
					    task->alpha_rop_flag) |
				 FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL,
					    task->alpha_rop_flag >> 1) |
				 FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE,
					    task->alpha_rop_mode) |
				 FIELD_PREP(RK_RGA2_ALPHA_ROP_ENDIAN,
					    (task->endian_mode >> 1) & 0x1));
		rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET, 0);
		rk_rga_cmd_write(job, RK_RGA2_ROP_CTRL0_OFFSET, rop_ctrl);
		rk_rga_cmd_write(job, RK_RGA2_ROP_CTRL1_OFFSET, 0);
	} else {
		u32 src_global = 0;

		/*
		 * The vendor defaults the gauss path's source global alpha to
		 * opaque when the caller does not enable a global alpha, so
		 * an unset flag cannot zero the blurred output's alpha.
		 */
		if (task->gauss_config.size)
			src_global = task->feature.global_alpha_en ?
				     task->fg_global_alpha : 0xff;

		rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
				 FIELD_PREP(RK_RGA2_ALPHA_SRC_GLOBAL,
					    src_global));
		rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET, 0);
	}
	if (task->mosaic_info.enable)
		rk_rga_cmd_write(job, RK_RGA2_MOSAIC_MODE_OFFSET,
				 task->mosaic_info.mode & 0x7);
	if (task->gauss_config.size) {
		if (!job->gauss_coeffs)
			return -EINVAL;
		rk_rga_cmd_write(job, RK_RGA2_GAUSS_COE_OFFSET,
				 job->gauss_coeffs[job->current_task]);
	}
	if (task->uses_quantize) {
		quant_scale = rk_rga2_pack_nn_quantize(task->gr_color.gr_x_r,
						       task->gr_color.gr_x_g,
						       task->gr_color.gr_x_b);
		quant_offset = rk_rga2_pack_nn_quantize(task->gr_color.gr_y_r,
							task->gr_color.gr_y_g,
							task->gr_color.gr_y_b);
		rk_rga_cmd_write(job, RK_RGA2_DST_QUANTIZE_SCALE_OFFSET,
				 quant_scale);
		rk_rga_cmd_write(job, RK_RGA2_DST_QUANTIZE_OFFSET_OFFSET,
				 quant_offset);
	}

	rk_rga_job_current_exec(job)->cmd_ready = true;

	return 0;
}

static u32 rk_rga2_pack_gr(__s16 x, __s16 y)
{
	return (u16)x | ((u32)(u16)y << 16);
}

static int rk_rga2_emit_color_fill(struct rk_rga_job *job)
{
	const struct rk_rga_task_plan *task;
	const struct rk_rga2_fill_profile *profile;
	struct rk_rga2_transform transform = {
		.dst_act_w = 0,
		.dst_act_h = 0,
	};
	u32 mode;
	int ret;

	ret = rk_rga_emitter_require_plan(job, RK_RGA_HW_RGA2, &task);
	if (ret)
		return ret;
	if (task->render_mode != RK_RGA_RENDER_COLOR_FILL)
		return -EUCLEAN;
	profile = &task->profile.rga2_fill;
	transform.dst_act_w = task->dst.act_w;
	transform.dst_act_h = task->dst.act_h;

	mode = FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
			  RK_RGA_RENDER_COLOR_FILL) |
	       RK_RGA2_MODE_INTR_CF_E;

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET, mode);
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET, task->fg_color);
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_A_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_a,
					 task->gr_color.gr_y_a));
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_B_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_b,
					 task->gr_color.gr_y_b));
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_G_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_g,
					 task->gr_color.gr_y_g));
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_R_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_r,
					 task->gr_color.gr_y_r));

	ret = rk_rga2_emit_dst(job, task, &profile->dst_fmt, NULL, false,
			       &transform);
	if (ret)
		return ret;

	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET, 0);

	rk_rga_job_current_exec(job)->cmd_ready = true;

	return 0;
}

static u32 rk_rga3_alpha_global_ctrl(void)
{
	return FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
}

static u32 rk_rga3_alpha_pass_ctrl(void)
{
	return FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			  RK_RGA3_ALPHA_PER_PIXEL) |
	       FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
			  RK_RGA3_ALPHA_NO_SATURATION);
}

static u32 rk_rga3_alpha_blend_mode(bool pixel_alpha, bool global_alpha)
{
	if (!pixel_alpha)
		return RK_RGA3_ALPHA_GLOBAL_BLEND;
	return global_alpha ? RK_RGA3_ALPHA_PER_PIXEL_GLOBAL :
			      RK_RGA3_ALPHA_PER_PIXEL;
}

static u32 rk_rga3_alpha_color_ctrl(bool pixel_alpha, bool global_alpha_en,
				    u8 global_alpha, bool pre_multiplied,
				    u32 factor)
{
	return FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			  pre_multiplied ? RK_RGA3_ALPHA_PRE_MULTIPLIED :
					   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
	       FIELD_PREP(RK_RGA3_ALPHA_MODE, RK_RGA3_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			  rk_rga3_alpha_blend_mode(pixel_alpha,
						   global_alpha_en)) |
	       FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
			  RK_RGA3_ALPHA_SATURATION) |
	       FIELD_PREP(RK_RGA3_ALPHA_FACTOR, factor) |
	       FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, global_alpha);
}

static u32 rk_rga3_alpha_factor_ctrl(bool pixel_alpha, bool global_alpha_en,
				     u32 factor)
{
	return FIELD_PREP(RK_RGA3_ALPHA_MODE, RK_RGA3_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			  rk_rga3_alpha_blend_mode(pixel_alpha,
						   global_alpha_en)) |
	       FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
			  RK_RGA3_ALPHA_SATURATION) |
	       FIELD_PREP(RK_RGA3_ALPHA_FACTOR, factor);
}

static int rk_rga3_alpha_factors(u8 pd_mode, u32 *top_factor,
				 u32 *bottom_factor)
{
	switch (pd_mode) {
	case RK_RGA_ALPHA_BLEND_SRC:
		*top_factor = RK_RGA3_ALPHA_ONE;
		*bottom_factor = RK_RGA3_ALPHA_ZERO;
		return 0;
	case RK_RGA_ALPHA_BLEND_DST:
		*top_factor = RK_RGA3_ALPHA_ZERO;
		*bottom_factor = RK_RGA3_ALPHA_ONE;
		return 0;
	case RK_RGA_ALPHA_BLEND_SRC_OVER:
		*top_factor = RK_RGA3_ALPHA_ONE;
		*bottom_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		return 0;
	case RK_RGA_ALPHA_BLEND_DST_OVER:
		*top_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		*bottom_factor = RK_RGA3_ALPHA_ONE;
		return 0;
	case RK_RGA_ALPHA_BLEND_SRC_IN:
		*top_factor = RK_RGA3_ALPHA_OPPOSITE;
		*bottom_factor = RK_RGA3_ALPHA_ZERO;
		return 0;
	case RK_RGA_ALPHA_BLEND_DST_IN:
		*top_factor = RK_RGA3_ALPHA_ZERO;
		*bottom_factor = RK_RGA3_ALPHA_OPPOSITE;
		return 0;
	case RK_RGA_ALPHA_BLEND_SRC_OUT:
		*top_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		*bottom_factor = RK_RGA3_ALPHA_ZERO;
		return 0;
	case RK_RGA_ALPHA_BLEND_DST_OUT:
		*top_factor = RK_RGA3_ALPHA_ZERO;
		*bottom_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		return 0;
	case RK_RGA_ALPHA_BLEND_SRC_ATOP:
		*top_factor = RK_RGA3_ALPHA_OPPOSITE;
		*bottom_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		return 0;
	case RK_RGA_ALPHA_BLEND_DST_ATOP:
		*top_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		*bottom_factor = RK_RGA3_ALPHA_OPPOSITE;
		return 0;
	case RK_RGA_ALPHA_BLEND_XOR:
		*top_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		*bottom_factor = RK_RGA3_ALPHA_OPPOSITE_INVERSE;
		return 0;
	case RK_RGA_ALPHA_BLEND_CLEAR:
		*top_factor = RK_RGA3_ALPHA_ZERO;
		*bottom_factor = RK_RGA3_ALPHA_ZERO;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static u32 rk_rga3_color_key_8_to_10(u32 color)
{
	return ((color & 0xff) << 22) |
	       (((color >> 8) & 0xff) << 2) |
	       (((color >> 16) & 0xff) << 12);
}

static int rk_rga3_emit_alpha_overlap(struct rk_rga_job *job,
				      const struct rk_rga_task_plan *task,
				      const struct rk_rga3_bitblt_profile *profile)
{
	bool fg_global_en = false;
	bool bg_global_en = false;
	bool pre_multiplied = !(task->alpha_rop_flag & BIT(9));
	u8 fg_global = 0xff;
	u8 bg_global = 0xff;
	u32 top_factor;
	u32 bottom_factor;
	u32 top_ctrl;
	u32 bottom_ctrl;
	u32 top_alpha;
	u32 bottom_alpha;
	u32 ovlp_off;
	u32 reg;
	int ret;

	ret = rk_rga3_alpha_factors(task->PD_mode, &top_factor,
				    &bottom_factor);
	if (ret)
		return ret;

	if (task->feature.global_alpha_en) {
		if (task->fg_global_alpha < 0xff) {
			fg_global_en = true;
			fg_global = task->fg_global_alpha;
		} else if (!profile->src_fmt.alpha) {
			fg_global_en = true;
		}

		if (task->bg_global_alpha < 0xff) {
			bg_global_en = true;
			bg_global = task->bg_global_alpha;
		} else if (!profile->bg_fmt.alpha) {
			bg_global_en = true;
		}
	}

	top_ctrl = rk_rga3_alpha_color_ctrl(profile->src_fmt.alpha,
					    fg_global_en, fg_global,
					    pre_multiplied, top_factor);
	bottom_ctrl = rk_rga3_alpha_color_ctrl(profile->bg_fmt.alpha,
					       bg_global_en, bg_global,
					       pre_multiplied,
					       bottom_factor);
	top_alpha = rk_rga3_alpha_factor_ctrl(profile->src_fmt.alpha,
					      fg_global_en, top_factor);
	bottom_alpha = rk_rga3_alpha_factor_ctrl(profile->bg_fmt.alpha,
						 bg_global_en,
						 bottom_factor);

	ret = rk_rga3_pack_pair(task->dst.x_offset, task->dst.y_offset,
				&ovlp_off);
	if (ret)
		return ret;

	reg = FIELD_PREP(RK_RGA3_OVLP_MODE, !profile->pattern_blend) |
	      RK_RGA3_OVLP_TOP_ALPHA_EN;
	if (profile->dst_fmt.yuv)
		reg |= RK_RGA3_OVLP_FIELD;
	if (profile->color_key)
		reg |= FIELD_PREP(RK_RGA3_OVLP_TOP_KEY_EN, 1);

	rk_rga_cmd_write(job, RK_RGA3_OVLP_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_OFF_OFFSET, ovlp_off);
	if (profile->color_key) {
		rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET,
				 rk_rga3_color_key_8_to_10(task->color_key_min));
		rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET,
				 rk_rga3_color_key_8_to_10(task->color_key_max));
	}
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_CTRL_OFFSET, top_ctrl);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_CTRL_OFFSET, bottom_ctrl);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_ALPHA_OFFSET, top_alpha);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_ALPHA_OFFSET, bottom_alpha);

	return 0;
}

static void rk_rga3_emit_overlap(struct rk_rga_job *job,
				 const struct rk_rga3_format_info *src_fmt,
				 const struct rk_rga3_format_info *dst_fmt)
{
	u32 bottom_ctrl;
	u32 bottom_alpha;
	u32 reg = 0;

	if (dst_fmt->yuv)
		reg |= RK_RGA3_OVLP_FIELD;

	if (src_fmt->alpha && dst_fmt->alpha) {
		bottom_ctrl = 0;
		bottom_alpha = rk_rga3_alpha_pass_ctrl();
	} else {
		bottom_ctrl = rk_rga3_alpha_global_ctrl();
		bottom_alpha = 0;
	}

	rk_rga_cmd_write(job, RK_RGA3_OVLP_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_OFF_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_CTRL_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_CTRL_OFFSET, bottom_ctrl);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_ALPHA_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_ALPHA_OFFSET, bottom_alpha);
}

static int rk_rga3_emit_alpha_bitblt(struct rk_rga_job *job,
				     const struct rk_rga_task_plan *task,
				     const struct rk_rga3_bitblt_profile *profile)
{
	struct rga_img_info_t bg = profile->pattern_blend ? task->pat :
							    task->dst;
	int ret;

	if (profile->pattern_blend) {
		/* See rk_rga3_choose_blend_layers(). */
		bg.x_offset -= task->dst.x_offset;
		bg.y_offset -= task->dst.y_offset;
		bg.act_w += task->dst.x_offset;
		bg.act_h += task->dst.y_offset;
	} else if (profile->rotate_flags & RK_RGA3_ROT_BIT_ROT_90) {
		swap(bg.act_w, bg.act_h);
	}

	/* The bottom layer is never scaled. */
	ret = rk_rga3_emit_read_window(job, &bg, &profile->bg_fmt,
				       &profile->dst_fmt, profile->bg_mode, 0,
				       bg.act_w, bg.act_h,
				       RK_RGA3_WIN0_RD_CTRL_OFFSET, true,
				       task->yuv2rgb_mode, true);
	if (ret)
		return ret;
	ret = rk_rga3_emit_read_window(job, &task->src, &profile->src_fmt,
				       &profile->dst_fmt, profile->src_mode,
				       profile->rotate_flags, task->dst.act_w,
				       task->dst.act_h,
				       RK_RGA3_WIN1_RD_CTRL_OFFSET, false,
				       task->yuv2rgb_mode,
				       !profile->pattern_blend);
	if (ret)
		return ret;
	ret = rk_rga3_emit_alpha_overlap(job, task, profile);
	if (ret)
		return ret;

	return rk_rga3_emit_wr(job, task, &profile->dst_fmt,
			       profile->dst_mode);
}

static void rk_rga3_emit_no_blend_overlap(struct rk_rga_job *job,
					  const struct rk_rga_task_plan *task,
					  const struct rk_rga3_bitblt_profile *profile)
{
	u32 top_ctrl;
	u32 top_alpha;
	u32 reg = FIELD_PREP(RK_RGA3_OVLP_MODE, 1);
	u32 ovlp_off = (u32)task->dst.x_offset |
		       ((u32)task->dst.y_offset << 16);

	if (profile->dst_fmt.yuv)
		reg |= RK_RGA3_OVLP_FIELD;

	if (profile->src_fmt.alpha && profile->dst_fmt.alpha) {
		top_ctrl = 0;
		top_alpha = rk_rga3_alpha_pass_ctrl();
	} else {
		top_ctrl = rk_rga3_alpha_global_ctrl();
		top_alpha = 0;
	}

	rk_rga_cmd_write(job, RK_RGA3_OVLP_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_OFF_OFFSET, ovlp_off);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_CTRL_OFFSET, top_ctrl);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_CTRL_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_ALPHA_OFFSET, top_alpha);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_ALPHA_OFFSET,
			 rk_rga3_alpha_pass_ctrl());
}

static int rk_rga3_emit_overlap_bitblt(struct rk_rga_job *job,
				       const struct rk_rga_task_plan *task,
				       const struct rk_rga3_bitblt_profile *profile)
{
	const struct rga_img_info_t *bg = &task->dst;
	struct rga_img_info_t rotated_bg;
	u32 bg_dst_w = task->dst.act_w;
	u32 bg_dst_h = task->dst.act_h;
	int ret;

	/*
	 * Legacy 90/270 requests arrive with the destination window
	 * pre-swapped (dstActW = rect.height), and the validators check it in
	 * canvas orientation.  WIN0 reads that window at 1:1 with no rotate
	 * flags of its own, so it has to be handed canvas geometry too --
	 * otherwise it walks act_h rows down a vir_h-row surface.  WIN1 keeps
	 * the wire form because it carries rotate_flags and swaps internally.
	 */
	if (profile->rotate_flags & RK_RGA3_ROT_BIT_ROT_90) {
		rotated_bg = task->dst;
		rotated_bg.act_w = task->dst.act_h;
		rotated_bg.act_h = task->dst.act_w;
		bg = &rotated_bg;
		bg_dst_w = task->dst.act_h;
		bg_dst_h = task->dst.act_w;
	}

	ret = rk_rga3_emit_read_window(job, bg, &profile->bg_fmt,
				       &profile->dst_fmt, profile->dst_mode, 0,
				       bg_dst_w, bg_dst_h,
				       RK_RGA3_WIN0_RD_CTRL_OFFSET, true,
				       task->yuv2rgb_mode, true);
	if (ret)
		return ret;

	ret = rk_rga3_emit_read_window(job, &task->src, &profile->src_fmt,
				       &profile->dst_fmt, profile->src_mode,
				       profile->rotate_flags, task->dst.act_w,
				       task->dst.act_h,
				       RK_RGA3_WIN1_RD_CTRL_OFFSET, false,
				       task->yuv2rgb_mode, true);
	if (ret)
		return ret;

	rk_rga3_emit_no_blend_overlap(job, task, profile);

	return rk_rga3_emit_wr(job, task, &profile->dst_fmt,
			       profile->dst_mode);
}

static int rk_rga3_emit_simple_bitblt(struct rk_rga_job *job)
{
	const struct rk_rga_task_plan *task;
	const struct rk_rga3_bitblt_profile *profile;
	int ret;

	ret = rk_rga_emitter_require_plan(job, RK_RGA_HW_RGA3, &task);
	if (ret)
		return ret;
	if (task->render_mode != RK_RGA_RENDER_BITBLT)
		return -EUCLEAN;
	profile = &task->profile.rga3_bitblt;

	if (profile->alpha_blend) {
		ret = rk_rga3_emit_alpha_bitblt(job, task, profile);
		if (ret)
			return ret;
	} else if (profile->overlap_copy) {
		ret = rk_rga3_emit_overlap_bitblt(job, task, profile);
		if (ret)
			return ret;
	} else {
		ret = rk_rga3_emit_win0(job, task, &profile->src_fmt,
					&profile->dst_fmt, profile->src_mode,
					profile->rotate_flags);
		if (ret)
			return ret;
		rk_rga3_emit_overlap(job, &profile->src_fmt,
				     &profile->dst_fmt);
		ret = rk_rga3_emit_wr(job, task, &profile->dst_fmt,
				      profile->dst_mode);
		if (ret)
			return ret;
	}

	rk_rga_job_current_exec(job)->cmd_ready = true;

	return 0;
}

static void rk_rga2_emit_mmu(struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	const struct rk_rga_task_plan *task = rk_rga_task_exec_plan(exec);
	struct rk_rga2_mmu_table *src0;
	struct rk_rga2_mmu_table *src1;
	struct rk_rga2_mmu_table *dst;
	struct rk_rga2_mmu_table *els;
	u32 ctrl = 0;

	if (!exec->rga2_mmu || !task)
		return;
	src0 = &exec->rga2_mmu[RK_RGA2_MMU_SRC0];
	src1 = &exec->rga2_mmu[RK_RGA2_MMU_SRC1];
	dst = &exec->rga2_mmu[RK_RGA2_MMU_DST];
	els = &exec->rga2_mmu[RK_RGA2_MMU_ELS];

	/* RGA2 alpha mode reads destination through the src1 MMU channel. */
	if (dst->vaddr && (task->alpha_rop_flag & BIT(0)) &&
	    !task->bsfilter_flag)
		src1 = dst;

	if (src0->vaddr)
		ctrl |= BIT(0);
	if (src1->vaddr)
		ctrl |= BIT(4);
	if (dst->vaddr)
		ctrl |= BIT(8);
	if (els->vaddr)
		ctrl |= BIT(12);

	/* Publish coherent page-table writes before the command can be queued. */
	dma_wmb();
	rk_rga_cmd_write(job, RK_RGA2_MMU_CTRL1_OFFSET, ctrl);
	rk_rga_cmd_write(job, RK_RGA2_MMU_SRC_BASE_OFFSET,
			 src0->vaddr ? lower_32_bits(src0->dma) >> 4 : 0);
	rk_rga_cmd_write(job, RK_RGA2_MMU_SRC1_BASE_OFFSET,
			 src1->vaddr ? lower_32_bits(src1->dma) >> 4 : 0);
	rk_rga_cmd_write(job, RK_RGA2_MMU_DST_BASE_OFFSET,
			 dst->vaddr ? lower_32_bits(dst->dma) >> 4 : 0);
	rk_rga_cmd_write(job, RK_RGA2_MMU_ELS_BASE_OFFSET,
			 els->vaddr ? lower_32_bits(els->dma) >> 4 : 0);
}

static int rk_rga_job_emit_cmd(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	const struct rk_rga_task_plan *plan = rk_rga_task_exec_plan(exec);
	int ret;

	if (!plan || plan->hw_type != hw->type)
		return -EUCLEAN;
	memset(exec->cmd_vaddr, 0, exec->cmd_size);
	exec->cmd_ready = false;

	if (hw->type == RK_RGA_HW_RGA3)
		return rk_rga3_emit_simple_bitblt(job);
	if (hw->type == RK_RGA_HW_RGA2) {
		if (plan->render_mode == RK_RGA_RENDER_BITBLT)
			ret = rk_rga2_emit_simple_bitblt(job);
		else if (plan->render_mode == RK_RGA_RENDER_COLOR_FILL)
			ret = rk_rga2_emit_color_fill(job);
		else if (plan->render_mode == RK_RGA_RENDER_COLOR_PALETTE)
			ret = rk_rga2_emit_color_palette(job);
		else if (plan->render_mode == RK_RGA_RENDER_UPDATE_PALETTE)
			ret = rk_rga2_emit_update_palette(job);
		else
			return -EOPNOTSUPP;
		if (ret)
			return ret;
		rk_rga2_emit_mmu(job);

		return 0;
	}

	return -EOPNOTSUPP;
}

static int rk_rga_job_prepare_hw_mappings(struct rk_rga_hw *hw,
					  struct rk_rga_job *job)
{
	struct rga_req *task;
	struct rk_rga_task_imports *task_imports;
	int ret;

	if (!job->tasks || !job->task_imports ||
	    job->current_task >= job->task_count)
		return -EINVAL;

	task = &job->tasks[job->current_task];
	task_imports = &job->task_imports[job->current_task];

	if (task->render_mode == RK_RGA_RENDER_BITBLT ||
	    task->render_mode == RK_RGA_RENDER_COLOR_PALETTE) {
		ret = rk_rga_job_rebase_img_to_hw(job, &task->src,
						  &task_imports->src, hw,
						  RK_RGA2_MMU_SRC0);
		if (ret)
			return ret;
		ret = rk_rga_job_rebase_img_to_hw(job, &task->dst,
						  &task_imports->dst, hw,
						  RK_RGA2_MMU_DST);
		if (ret)
			return ret;
		if (task_imports->pat.yrgb)
			return rk_rga_job_rebase_img_to_hw(
				job, &task->pat, &task_imports->pat, hw,
				RK_RGA2_MMU_SRC1);
		return 0;
	}

	if (task->render_mode == RK_RGA_RENDER_COLOR_FILL)
		return rk_rga_job_rebase_img_to_hw(job, &task->dst,
						   &task_imports->dst, hw,
						   RK_RGA2_MMU_DST);
	if (task->render_mode == RK_RGA_RENDER_UPDATE_PALETTE)
		return rk_rga_job_rebase_img_to_hw(job, &task->pat,
						   &task_imports->pat, hw,
						   RK_RGA2_MMU_ELS);

	return -EOPNOTSUPP;
}

static int rk_rga_task_core_valid(const struct rga_req *task)
{
	if (task->core & ~RK_RGA_CORE_MASK)
		return -EINVAL;

	return 0;
}

static bool rk_rga_task_core_allows_type(const struct rga_req *task,
					 enum rk_rga_hw_type type)
{
	u32 type_mask;

	if (!task->core)
		return true;

	if (type == RK_RGA_HW_RGA3)
		type_mask = RK_RGA_CORE_RGA3_MASK;
	else
		type_mask = RK_RGA_CORE_RGA2_MASK;

	return task->core & type_mask;
}

static bool rk_rga_job_current_task_allows_hw(struct rk_rga_job *job,
					      const struct rk_rga_hw *hw)
{
	struct rga_req *task;

	if (!job->tasks || job->current_task >= job->task_count)
		return false;

	task = &job->tasks[job->current_task];
	if (task->core && !(task->core & hw->core_mask))
		return false;

	return true;
}

static u32 rk_rga_hw_load(struct rk_rga_hw *hw)
{
	unsigned long flags;
	u32 load;

	spin_lock_irqsave(&hw->job_lock, flags);
	load = hw->queued_jobs;
	if (rk_rga_hw_active_job_locked(hw) && load < U32_MAX)
		load++;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return load;
}

/*
 * Break a tie on load.  RGA3 wins over RGA2 whatever order the cores probed
 * in: it sits behind an IOMMU, while RGA2 bounces every page above 4 GiB.
 * Cores of one type take turns.
 */
static bool rk_rga_hw_tie_better(const struct rk_rga_hw *best,
				 const struct rk_rga_hw *hw, u32 rr_start)
{
	if (!best)
		return true;
	if (hw->type != best->type)
		return hw->type == RK_RGA_HW_RGA3;

	return rk_rga_core_distance(hw->core_mask, rr_start) <
	       rk_rga_core_distance(best->core_mask, rr_start);
}

static struct rk_rga_hw *
rk_rga_find_best_hw_for_job(struct list_head *hw_list, struct rk_rga_job *job,
			    u32 type_mask, u32 rr_start)
{
	struct rk_rga_hw *best = NULL;
	struct rk_rga_hw *hw;
	u32 best_load = U32_MAX;

	if (!type_mask)
		return NULL;

	list_for_each_entry(hw, hw_list, node) {
		u32 load;

		if (!rk_rga_hw_accepting_jobs(hw) ||
		    !(type_mask & BIT(hw->type)))
			continue;
		if (!rk_rga_job_current_task_allows_hw(job, hw))
			continue;

		load = rk_rga_hw_load(hw);
		if (best) {
			if (load > best_load)
				continue;
			if (load == best_load &&
			    !rk_rga_hw_tie_better(best, hw, rr_start))
				continue;
		}

		best = hw;
		best_load = load;
	}

	return best;
}

static u32 rk_rga_find_free_core_mask(struct list_head *hw_list,
				      enum rk_rga_hw_type type)
{
	struct rk_rga_hw *hw;
	u32 free_mask;

	if (type == RK_RGA_HW_RGA3)
		free_mask = RK_RGA_CORE_RGA3_MASK;
	else if (type == RK_RGA_HW_RGA2)
		free_mask = RK_RGA_CORE_RGA2_MASK;
	else
		return 0;

	list_for_each_entry(hw, hw_list, node) {
		if (hw->type == type)
			free_mask &= ~hw->core_mask;
	}
	if (!free_mask)
		return 0;

	return BIT(__ffs(free_mask));
}

static int rk_rga_select_default_hw_type(u32 type_mask,
					 enum rk_rga_hw_type *type)
{
	if (type_mask & RK_RGA_HW_TYPE_MASK_RGA3) {
		*type = RK_RGA_HW_RGA3;
		return 0;
	}
	if (type_mask & RK_RGA_HW_TYPE_MASK_RGA2) {
		*type = RK_RGA_HW_RGA2;
		return 0;
	}

	return -EOPNOTSUPP;
}

static bool rk_rga_task_clip_is_default(const struct rga_req *task)
{
	u32 dst_w = task->dst.act_w;
	u32 dst_h = task->dst.act_h;
	u32 right;
	u32 bottom;

	/*
	 * A LUT load writes no destination window for a clip to cut, and
	 * librga's generate_update_lut_req() sends its clip uninitialized.
	 */
	if (task->render_mode == RK_RGA_RENDER_UPDATE_PALETTE)
		return true;

	if (!memchr_inv(&task->clip, 0, sizeof(task->clip)))
		return true;
	if (task->clip.xmin || task->clip.ymin)
		return false;

	/*
	 * The vendor driver never reads clip, and its uapi documents the
	 * default as the destination canvas. librga's RgaBlit sends exactly
	 * that, [0, vir_w - 1] x [0, vir_h - 1], in canvas orientation even
	 * for a 90/270 degree rotate whose dst act_w/act_h it pre-swaps, so
	 * the window check below would refuse every librga rotate. A clip
	 * covering the whole canvas cannot cut an in-bounds window.
	 */
	if (task->dst.vir_w && task->dst.vir_h &&
	    task->clip.xmax >= task->dst.vir_w - 1 &&
	    task->clip.ymax >= task->dst.vir_h - 1)
		return true;

	/*
	 * librga's RgaCollorFill sends [0, act_w - 1] x [0, act_h - 1] with no
	 * offset, so imfill/imrectangle at a non-zero offset never cover the
	 * window. The vendor driver fills the window unclipped; do the same
	 * for this exact librga form only.
	 */
	if (task->render_mode == RK_RGA_RENDER_COLOR_FILL &&
	    task->dst.act_w && task->dst.act_h &&
	    task->clip.xmax == task->dst.act_w - 1 &&
	    task->clip.ymax == task->dst.act_h - 1)
		return true;

	/*
	 * Compare the window in canvas orientation. The canvas test above
	 * cannot accept a 10-bit raster dst: im2d keeps clip in pixels but
	 * converts vir_w to a byte stride, so a 90/270 degree rotate, whose
	 * act_w/act_h arrive pre-swapped, has to pass here.
	 */
	if (rk_rga_task_rotates_90(task))
		swap(dst_w, dst_h);
	if (check_add_overflow((u32)task->dst.x_offset, dst_w, &right) ||
	    check_add_overflow((u32)task->dst.y_offset, dst_h, &bottom) ||
	    !right || !bottom)
		return false;

	/* Ignoring a clip that covers the emitted window is equivalent. */
	return task->clip.xmax >= right - 1 &&
	       task->clip.ymax >= bottom - 1;
}

static int rk_rga_task_validate_ignored_semantics(const struct rga_req *task)
{
	if (!rk_rga_task_clip_is_default(task) ||
	    memchr_inv(&task->line_draw_info, 0,
		       sizeof(task->line_draw_info)) ||
	    task->alpha_global_value || task->uvhds_mode || task->uvvds_mode)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga_task_hw_type_mask(struct rk_rga_job *job, u32 task_index,
				    u32 *type_mask)
{
	struct rk_rga3_bitblt_profile profile;
	struct rk_rga2_bitblt_profile rga2_profile;
	struct rk_rga2_fill_profile fill_profile;
	struct rk_rga2_palette_profile palette_profile;
	struct rga_req validation_task;
	const struct rga_req *task;
	int ret;

	if (!job->task_count || !job->tasks || task_index >= job->task_count)
		return -EINVAL;

	*type_mask = 0;
	task = rk_rga_job_validation_task(job, task_index, &validation_task);
	ret = rk_rga_task_validate_ignored_semantics(task);
	if (ret)
		return ret;

	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
	{
		int rga3_ret;
		int rga2_ret;
		bool allow_rga3;
		bool allow_rga2;

		if (job->import_count < 2)
			return -EOPNOTSUPP;
		ret = rk_rga_task_core_valid(task);
		if (ret)
			return ret;
		allow_rga3 = rk_rga_task_core_allows_type(task,
							  RK_RGA_HW_RGA3);
		allow_rga2 = rk_rga_task_core_allows_type(task,
							  RK_RGA_HW_RGA2);

		rga3_ret = -EOPNOTSUPP;
		if (allow_rga3) {
			rga3_ret = rk_rga3_validate_bitblt(task, &profile);
			if (!rga3_ret)
				*type_mask |= RK_RGA_HW_TYPE_MASK_RGA3;
		}

		rga2_ret = -EOPNOTSUPP;
		if (allow_rga2) {
			rga2_ret = rk_rga2_validate_bitblt(task,
							   &rga2_profile);
			if (!rga2_ret)
				*type_mask |= RK_RGA_HW_TYPE_MASK_RGA2;
		}

		/*
		 * RGA3 would refuse a USERPTR plane that is not 16-byte
		 * aligned when it maps it, so leave such a task to RGA2 when
		 * RGA2 can run it: its validator above accepted the task and
		 * its own per-format base alignment will hold. Otherwise RGA3
		 * keeps the task and refuses it at map time.
		 */
		if ((*type_mask & RK_RGA_HW_TYPE_MASK_RGA3) &&
		    (*type_mask & RK_RGA_HW_TYPE_MASK_RGA2) &&
		    rk_rga_task_rga3_misaligned(job, task_index) &&
		    rk_rga2_task_bases_aligned(job, task, task_index))
			*type_mask &= ~RK_RGA_HW_TYPE_MASK_RGA3;

		if (*type_mask)
			return 0;

		if (rga3_ret != -EOPNOTSUPP)
			ret = rga3_ret;
		else if (rga2_ret != -EOPNOTSUPP)
			ret = rga2_ret;
		else
			ret = -EOPNOTSUPP;
		/*
		 * Both backends refused, usually for two different reasons.
		 * The caller keeps one errno and the ioctl wrapper then
		 * flattens that to -EFAULT, so record both verdicts here while
		 * they still exist -- "no core matched" is the single most
		 * common thing an operator needs to explain and the hardest to
		 * distinguish from every other -EFAULT.
		 */
		rk_rga_debug_record(job->rga, RK_RGA_DEBUG_REJECT_VALIDATE,
				    job, task_index, ret, rga3_ret, rga2_ret);
		return ret;
	}
	case RK_RGA_RENDER_COLOR_FILL:
		if (!job->import_count)
			return -EOPNOTSUPP;
		ret = rk_rga_task_core_valid(task);
		if (ret)
			return ret;
		if (!rk_rga_task_core_allows_type(task, RK_RGA_HW_RGA2))
			return -EOPNOTSUPP;
		ret = rk_rga2_validate_color_fill(task, &fill_profile);
		if (ret)
			return ret;
		*type_mask = RK_RGA_HW_TYPE_MASK_RGA2;
		return 0;
	case RK_RGA_RENDER_COLOR_PALETTE:
		if (job->import_count < 2)
			return -EOPNOTSUPP;
		ret = rk_rga_task_core_valid(task);
		if (ret)
			return ret;
		if (!rk_rga_task_core_allows_type(task, RK_RGA_HW_RGA2))
			return -EOPNOTSUPP;
		ret = rk_rga2_validate_color_palette(task, &palette_profile);
		if (ret)
			return ret;
		*type_mask = RK_RGA_HW_TYPE_MASK_RGA2;
		return 0;
	case RK_RGA_RENDER_UPDATE_PALETTE:
		if (!job->import_count)
			return -EOPNOTSUPP;
		ret = rk_rga_task_core_valid(task);
		if (ret)
			return ret;
		if (!rk_rga_task_core_allows_type(task, RK_RGA_HW_RGA2))
			return -EOPNOTSUPP;
		ret = rk_rga2_validate_update_palette(task);
		if (ret)
			return ret;
		*type_mask = RK_RGA_HW_TYPE_MASK_RGA2;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int rk_rga_job_validate_tasks(struct rk_rga_job *job)
{
	u32 type_mask;
	int ret;

	if (!job->task_count || !job->tasks)
		return -EINVAL;

	for (u32 i = 0; i < job->task_count; i++) {
		ret = rk_rga_task_hw_type_mask(job, i, &type_mask);
		if (ret)
			return ret;
	}

	return 0;
}

static int rk_rga_job_hw_type_mask(struct rk_rga_job *job, u32 *type_mask)
{
	int ret;

	*type_mask = 0;
	ret = rk_rga_job_validate_tasks(job);
	if (ret)
		return ret;

	return rk_rga_task_hw_type_mask(job, job->current_task, type_mask);
}

static int rk_rga_job_sched_hw_type_mask(struct rk_rga_job *job,
					 u32 *type_mask)
{
	int ret;

	ret = rk_rga_job_hw_type_mask(job, type_mask);
	if (ret)
		return ret;

	*type_mask &= ~job->unmappable_hw_type_mask;

	return *type_mask ? 0 : -EOPNOTSUPP;
}

static int __maybe_unused rk_rga_job_hw_type(struct rk_rga_job *job,
					     enum rk_rga_hw_type *type)
{
	u32 type_mask;
	int ret;

	ret = rk_rga_job_hw_type_mask(job, &type_mask);
	if (ret)
		return ret;

	return rk_rga_select_default_hw_type(type_mask, type);
}

static struct rk_rga_hw *rk_rga_hw_get_for_job(struct rk_rga_job *job,
					       int *error)
{
	struct rk_rga_service *rga = job->session->rga;
	u32 type_mask;
	u32 rr_start;
	struct rk_rga_hw *hw;
	int ret;

	ret = rk_rga_job_sched_hw_type_mask(job, &type_mask);
	if (ret) {
		*error = ret;
		return NULL;
	}

	mutex_lock(&rga->hw_lock);
	rr_start = rga->core_select_seq;
	hw = rk_rga_find_best_hw_for_job(&rga->hw_list, job, type_mask,
					 rr_start);
	if (hw) {
		refcount_inc(&hw->refs);
		rga->core_select_seq =
			rk_rga_core_select_next(hw, rr_start);
		mutex_unlock(&rga->hw_lock);
		*error = 0;

		return hw;
	}
	mutex_unlock(&rga->hw_lock);

	*error = -ENODEV;

	return NULL;
}

static int rk_rga_backend_start(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = READ_ONCE(job->current_exec);
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (WARN_ON_ONCE(!exec || exec->hw != hw))
		return -EUCLEAN;

	/*
	 * Power the core before establishing its IOMMU mappings, and keep it
	 * powered until they are released again. The RGA IOMMU shares this
	 * core's power domain, and rk_iommu_zap_iova() skips the TLB shootdown
	 * entirely when pm_runtime_get_if_in_use() finds the IOMMU suspended.
	 * Mapping with the domain gated therefore installs page-table entries
	 * whose stale TLB lines are never invalidated. The vendor driver states
	 * the same rule: "Memory mapping needs to keep pd enabled."
	 */
	ret = rk_rga_hw_power_on(hw);
	if (ret)
		return ret;
	exec->power_owned = true;

	ret = rk_rga_job_prepare_hw_mappings(hw, job);
	if (ret)
		return ret;
	ret = rk_rga_task_plan_build(job, hw->type);
	if (ret)
		return ret;

	rk_rga_task_exec_sync_userptr_for_device(exec, hw->dev);
	exec->userptr_device_owned = true;

	ret = rk_rga_task_exec_alloc_cmd(exec, hw);
	if (ret)
		return ret;

	ret = rk_rga_job_emit_cmd(hw, job);
	if (ret) {
		atomic_inc(&hw->rga->unsupported_count);
		rk_rga_debug_record(hw->rga, RK_RGA_DEBUG_REJECT_EMIT, job,
				    job->current_task, ret, 0, 0);
		return ret;
	}
	if (!exec->cmd_ready) {
		atomic_inc(&hw->rga->unsupported_count);
		return -EOPNOTSUPP;
	}

	if (hw->type == RK_RGA_HW_RGA3)
		ret = rk_rga3_execution_publish_and_start(hw, exec);
	else
		ret = rk_rga2_execution_publish_and_start(hw, exec);
	if (ret)
		return ret;

	return RK_RGA_BACKEND_QUEUED;
}

static irqreturn_t rk_rga_irq_handler(int irq, void *data)
{
	struct rk_rga_hw *hw = data;
	struct rk_rga_task_exec *exec;
	irqreturn_t ret = IRQ_NONE;
	unsigned long flags;

	/* Teardown may briefly balance a quarantined IRQ before freeing it. */
	if (unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;

	spin_lock_irqsave(&hw->job_lock, flags);
	/*
	 * A peer on the shared level line (the RGA3 IOMMU) can refire after
	 * this core's clocks are gated, and probe registers the handler
	 * before the first power-on.  An unpowered core cannot own the
	 * interrupt, and reading its registers would stall the bus.
	 */
	if (!hw->regs_live_count) {
		spin_unlock_irqrestore(&hw->job_lock, flags);
		return IRQ_NONE;
	}
	exec = rk_rga_hw_active_exec_locked(hw);
	if (exec)
		ret = rk_rga_hw_irq_status(hw, exec);
	else
		ret = rk_rga_hw_clear_spurious_irq(hw);
	if (ret == IRQ_WAKE_THREAD) {
		if (rk_rga_task_exec_ref_empty(&hw->irq_ref)) {
			if (WARN_ON_ONCE(!rk_rga_task_exec_ref_clone(
						&hw->irq_ref, &hw->active_ref)))
				ret = IRQ_HANDLED;
		} else if (WARN_ON_ONCE(
			   hw->irq_ref.exec != hw->active_ref.exec ||
			   hw->irq_ref.generation !=
				hw->active_ref.generation)) {
			ret = IRQ_HANDLED;
		}
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (ret == IRQ_WAKE_THREAD)
		atomic_inc(&hw->rga->irq_count);

	return ret;
}

/*
 * Retire a job whose current task has just ended, and drop hw->run_lock.
 *
 * A multi-task request whose task succeeded goes back on the queue for its
 * next task; anything else completes. Both the completion IRQ and the watchdog
 * recovery path end this way. The recovery path used to complete
 * unconditionally, so a salvaged completion reported a request whose remaining
 * tasks never ran as a success.
 */
static void rk_rga_hw_finish_job_locked(struct rk_rga_hw *hw,
					struct rk_rga_job *job, int result,
					int reset_ret)
{
	struct rk_rga_session *dispatch_session = NULL;
	bool pending_tasks = job->current_task + 1 < job->task_count;
	bool requeued = false;
	int advance_ret;

	/*
	 * A failed recovery reset quarantines the core, so the remaining tasks
	 * cannot run on it and the request cannot be called successful. This
	 * is unreachable from the IRQ thread, which only resets when the task
	 * already failed, but the watchdog path resets on a salvaged
	 * completion too.
	 */
	if (reset_ret && pending_tasks && !result)
		result = -EIO;

	if (!reset_ret && !result && pending_tasks)
		rk_rga_job_release_hw(job);
	advance_ret = reset_ret ? 0 : rk_rga_job_advance_task(job, result);
	if (advance_ret < 0)
		result = advance_ret;
	if (advance_ret > 0) {
		dispatch_session = READ_ONCE(job->session);
		if (dispatch_session &&
		    rk_rga_session_begin_job_dispatch(dispatch_session)) {
			requeued = true;
		} else {
			result = -EFAULT;
		}
	}

	mutex_unlock(&hw->run_lock);

	if (requeued) {
		rk_rga_job_queue_ref(job, false);
		rk_rga_session_end_job_dispatch(dispatch_session);
	} else {
		rk_rga_job_complete_queued(job, result);
	}
	rk_rga_hw_dispatch(hw);
	/*
	 * A reset that stopped DMA can still have quarantined the core, when
	 * its MMU could not be put back into translation.  The dispatch above
	 * then failed the queue; work blocked in acquire needs the same.
	 */
	if (reset_ret || READ_ONCE(hw->recovery_failed))
		rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -EIO);
}

static irqreturn_t rk_rga_irq_thread(int irq, void *data)
{
	struct rk_rga_hw *hw = data;
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec_ref trigger = {};
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	int reset_ret = 0;
	int result;

	atomic_inc(&hw->rga->irq_thread_count);
	if (!rk_rga_hw_take_irq_ref(hw, &trigger))
		return IRQ_HANDLED;
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->active_ref.generation == trigger.generation &&
	    trigger.exec->irq_seen)
		exec = rk_rga_hw_take_active_if_locked(hw, trigger.exec,
						    &claim);
	else
		exec = NULL;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (!exec) {
		mutex_unlock(&hw->run_lock);
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&trigger));
		return IRQ_HANDLED;
	}
	WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&trigger));
	rk_rga_hw_cancel_timeout(hw);
	result = rk_rga_task_exec_terminal_result(exec, exec->irq_result);
	if (hw->type == RK_RGA_HW_RGA2 &&
	    (exec->intr_status & RK_RGA2_INT_CONFIG_ERR))
		rk_rga2_log_parse_error(hw, exec);
	if (result) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		/* Prevent a failed reset from retriggering on powered-off MMIO. */
		if (reset_ret)
			rk_rga_hw_quarantine_irq(hw);
	}
	if (reset_ret) {
		WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, false, &retirement));
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -EIO);
		return IRQ_HANDLED;
	}
	WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, true, &retirement));
	rk_rga_hw_finish_job_locked(hw, retirement.job, retirement.result,
				    reset_ret);

	return IRQ_HANDLED;
}

static bool rk_rga_hw_mark_iommu_fault(struct rk_rga_hw *hw)
{
	struct rk_rga_fault_event *event;
	struct rk_rga_fault_event *pos;
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	bool marked = false;

	event = kzalloc(sizeof(*event), GFP_ATOMIC);
	if (event)
		INIT_LIST_HEAD(&event->node);
	spin_lock_irqsave(&hw->job_lock, flags);
	if (rk_rga_task_exec_ref_valid(&hw->active_ref)) {
		exec = hw->active_ref.exec;
		exec->iommu_fault_seen = true;
		exec->iommu_fault_work_pending = true;
		marked = true;
		if (!event)
			goto unlock;
		list_for_each_entry(pos, &hw->iommu_fault_events, node) {
			if (pos->ref.exec == hw->active_ref.exec &&
			    pos->ref.generation == hw->active_ref.generation) {
				goto unlock;
			}
		}
		if (rk_rga_task_exec_ref_clone(&event->ref, &hw->active_ref)) {
			list_add_tail(&event->node, &hw->iommu_fault_events);
			event = NULL;
		}
	}
unlock:
	spin_unlock_irqrestore(&hw->job_lock, flags);
	kfree(event);

	return marked;
}

static bool
rk_rga_hw_iommu_fault_matches_locked(
	struct rk_rga_hw *hw, const struct rk_rga_task_exec_ref *fault)
{
	lockdep_assert_held(&hw->job_lock);

	return rk_rga_task_exec_ref_valid(fault) &&
	       hw->active_ref.exec == fault->exec &&
	       hw->active_ref.generation == fault->generation;
}

static bool
rk_rga_hw_take_iommu_fault_ref(struct rk_rga_hw *hw,
			       struct rk_rga_task_exec_ref *fault)
{
	struct rk_rga_fault_event *event = NULL;
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (!list_empty(&hw->iommu_fault_events)) {
		event = list_first_entry(&hw->iommu_fault_events,
					 struct rk_rga_fault_event, node);
		list_del_init(&event->node);
		taken = rk_rga_task_exec_ref_move(fault, &event->ref);
		if (taken)
			fault->exec->iommu_fault_work_pending = false;
	} else {
		/* The provider's atomic fault path may have failed allocation. */
		exec = rk_rga_hw_active_exec_locked(hw);
		if (exec && exec->iommu_fault_work_pending) {
			taken = rk_rga_task_exec_ref_get(fault, exec);
			if (taken)
				fault->exec->iommu_fault_work_pending = false;
		}
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);
	kfree(event);

	return taken;
}

static void
rk_rga_hw_recover_active(struct rk_rga_hw *hw, bool iommu_fault,
			 const struct rk_rga_task_exec_ref *trigger)
{
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	bool irq_disabled;
	bool recover;
	int reset_ret;
	int result;

	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	exec = rk_rga_hw_active_exec_locked(hw);
	if (exec && exec->iommu_fault_seen)
		iommu_fault = true;
	if (iommu_fault)
		recover = rk_rga_hw_iommu_fault_matches_locked(hw, trigger);
	else
		/*
		 * A multi-task job is re-dispatched under the same pointer, so
		 * match the exact activation this watchdog was armed for.
		 * Without the generation test a worker that lost the race with
		 * the completion IRQ would reset the job's *next* task.
		 */
		recover = rk_rga_task_exec_ref_valid(trigger) &&
			  exec == trigger->exec &&
			  rk_rga_hw_active_generation_locked(hw) ==
				trigger->generation &&
			  !exec->irq_seen;
	if (!recover) {
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return;
	}

	if (hw->type == RK_RGA_HW_RGA3)
		rk_rga3_read_irq_status(hw, exec);
	else
		rk_rga2_read_irq_status(hw, exec);

	if (WARN_ON_ONCE(rk_rga_hw_take_active_locked(hw, &claim) != exec)) {
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return;
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (iommu_fault)
		rk_rga_hw_cancel_timeout(hw);

	if (iommu_fault) {
		result = -EIO;
		dev_err(hw->dev, "job failed on IOMMU fault\n");
	} else {
		bool done = hw->type == RK_RGA_HW_RGA3 ?
			    !!(exec->intr_status & RK_RGA3_INT_DONE_MASK) :
			    !!(exec->intr_status & RK_RGA2_INT_DONE_MASK);

		atomic_inc(&hw->rga->timeout_count);
		if (done) {
			/*
			 * The blit finished while the watchdog held the IRQ
			 * line masked, so the latched completion was never
			 * delivered.  Report what the hardware actually did;
			 * the recovery reset below still clears the latch.
			 */
			result = rk_rga_irq_completion_result(hw->type, exec);
		} else {
			result = -EBUSY;
		}
	}

	reset_ret = rk_rga_hw_reset_for_recovery(hw);
	if (reset_ret) {
		WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, false, &retirement));
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -EIO);
		return;
	}
	WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, true, &retirement));
	rk_rga_hw_enable_irq(hw, irq_disabled);
	/*
	 * Completion moves after the unlock, matching the IRQ thread. The
	 * shared tail has to advance a multi-task request rather than complete
	 * it, and it must do that before dropping run_lock so the requeued job
	 * cannot be dispatched underneath this function.
	 */
	rk_rga_hw_finish_job_locked(hw, retirement.job, retirement.result,
				    reset_ret);
}

static void rk_rga_hw_timeout_work(struct work_struct *work)
{
	struct delayed_work *delayed = to_delayed_work(work);
	struct rk_rga_hw *hw = container_of(delayed, struct rk_rga_hw,
					    timeout_work);
	struct rk_rga_task_exec_ref timeout = {};

	if (!rk_rga_hw_take_timeout_ref(hw, &timeout))
		return;
	rk_rga_hw_recover_active(hw, false, &timeout);
	WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&timeout));
}

static void rk_rga_hw_iommu_fault_work(struct work_struct *work)
{
	struct rk_rga_hw *hw =
		container_of(work, struct rk_rga_hw, iommu_fault_work);
	struct rk_rga_task_exec_ref fault = {};

	while (rk_rga_hw_take_iommu_fault_ref(hw, &fault)) {
		rk_rga_hw_recover_active(hw, true, &fault);
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&fault));
	}
}

static struct rk_rga_hw *
rk_rga_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev)
{
	struct rk_rga_hw *fallback = NULL;
	struct rk_rga_hw *match = NULL;
	struct rk_rga_hw *hw;

	list_for_each_entry(hw, fault_hws, fault_node) {
		if (hw->iommu_domain != domain)
			continue;

		if (!fallback)
			fallback = hw;
		if (iommu_dev &&
		    (hw->dev == iommu_dev ||
		     (iommu_dev->of_node &&
		      hw->iommu_node == iommu_dev->of_node))) {
			match = hw;
			break;
		}
	}

	/* A reported source must match exactly within a shared domain. */
	return iommu_dev ? match : fallback;
}

static int rk_rga_iommu_fault_handler(struct iommu_domain *domain,
				      struct device *iommu_dev,
				      unsigned long iova, int status,
				      void *arg)
{
	struct rk_rga_service *rga = arg;
	struct rk_rga_hw *match = NULL;
	unsigned long flags;

	atomic_inc(&rga->iommu_fault_count);

	spin_lock_irqsave(&rga->fault_lock, flags);
	match = rk_rga_iommu_find_fault_hw(&rga->fault_hws, domain,
					   iommu_dev);
	if (match) {
		if (rk_rga_hw_mark_iommu_fault(match))
			schedule_work(&match->iommu_fault_work);
		dev_err_ratelimited(match->dev,
				    "IOMMU fault iova %#lx status %#x\n",
				    iova, status);
	}
	spin_unlock_irqrestore(&rga->fault_lock, flags);

	if (!match) {
		pr_err_ratelimited("unmatched RGA IOMMU fault iova %#lx status %#x\n",
				   iova, status);
		return -ENODEV;
	}

	return 0;
}

static int rk_rga_iommu_register_fault_handler(struct rk_rga_hw *hw)
{
	unsigned long flags;
	int ret;

	hw->iommu_domain = iommu_get_domain_for_dev(hw->dev);
	if (!hw->iommu_domain)
		return 0;

	/* Publish lookup state before the provider can deliver the first fault. */
	spin_lock_irqsave(&hw->rga->fault_lock, flags);
	list_add_tail(&hw->fault_node, &hw->rga->fault_hws);
	spin_unlock_irqrestore(&hw->rga->fault_lock, flags);

	ret = rockchip_iommu_set_fault_handler(hw->dev,
					       rk_rga_iommu_fault_handler,
					       hw->rga);
	if (ret) {
		spin_lock_irqsave(&hw->rga->fault_lock, flags);
		list_del_init(&hw->fault_node);
		spin_unlock_irqrestore(&hw->rga->fault_lock, flags);
		return dev_err_probe(hw->dev, ret,
				     "failed to register IOMMU fault handler\n");
	}
	hw->iommu_fault_handler_registered = true;

	return 0;
}

static int rk_rga_iommu_unregister_fault_handler(struct rk_rga_hw *hw)
{
	unsigned long flags;
	int ret;
	int sync_ret;

	if (!hw->iommu_fault_handler_registered)
		return 0;

	/* Provider callbacks are per IOMMU, even when the DMA domain is shared. */
	/*
	 * The clear fails only as -ENODEV, when the device has no Rockchip
	 * IOMMU: there is then no provider IRQ to mask and no stored token to
	 * invoke, so this path cannot leave a stale callback behind. MPP's
	 * equivalent teardown reports the same failure and returns.
	 */
	ret = rockchip_iommu_set_fault_handler(hw->dev, NULL, NULL);
	if (ret) {
		dev_warn(hw->dev, "failed to clear IOMMU fault handler: %pe\n",
			 ERR_PTR(ret));
		return ret;
	}
	/* rga may be freed after unbind; wait out every in-flight callback. */
	sync_ret = rockchip_iommu_sync_fault_handler(hw->dev);
	if (sync_ret) {
		dev_warn(hw->dev,
			 "failed to synchronize IOMMU fault handler: %pe\n",
			 ERR_PTR(sync_ret));
		return sync_ret;
	}

	/*
	 * Keep the lookup node reachable until callback execution is proven
	 * finished: the provider token points at rga and resolves the core by
	 * walking this list.
	 */
	spin_lock_irqsave(&hw->rga->fault_lock, flags);
	if (!list_empty(&hw->fault_node))
		list_del_init(&hw->fault_node);
	spin_unlock_irqrestore(&hw->rga->fault_lock, flags);
	hw->iommu_fault_handler_registered = false;

	return 0;
}

static void rk_rga_hw_dispatch(struct rk_rga_hw *hw)
{
	struct rk_rga_service *rga = hw->rga;

	for (;;) {
		struct rk_rga_retirement retirement = {};
		struct rk_rga_task_exec_ref claim = {};
		struct rk_rga_task_exec *exec;
		struct rk_rga_job *job;
		struct rk_rga_hw *fallback_hw;
		struct rk_rga_session *dispatch_session;
		unsigned long flags;
		bool recovery_failed;
		int fallback_error;
		int ret;

		mutex_lock(&hw->run_lock);
		spin_lock_irqsave(&hw->job_lock, flags);
		if (hw->removing || hw->suspended ||
		    rk_rga_hw_active_job_locked(hw) ||
		    list_empty(&hw->job_queue)) {
			spin_unlock_irqrestore(&hw->job_lock, flags);
			mutex_unlock(&hw->run_lock);
			return;
		}

		job = list_first_entry(&hw->job_queue, struct rk_rga_job,
				       node);
		list_del_init(&job->node);
		job->queued = false;
		hw->queued_jobs--;
		recovery_failed = hw->recovery_failed;
		exec = READ_ONCE(job->current_exec);
		if (!recovery_failed &&
		    !rk_rga_hw_install_active_locked(hw, exec))
			recovery_failed = true;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		if (recovery_failed) {
			rk_rga_job_complete_queued(job, -EIO);
			mutex_unlock(&hw->run_lock);
			continue;
		}

		atomic_inc(&rga->dispatched_job_count);
		rk_rga_count_core(rga->dispatched_core_count, hw);
		ret = rk_rga_backend_start(hw, job);
		if (ret == RK_RGA_BACKEND_QUEUED) {
			mutex_unlock(&hw->run_lock);
			return;
		}

		spin_lock_irqsave(&hw->job_lock, flags);
		exec = rk_rga_hw_take_active_if_locked(hw, exec, &claim);
		spin_unlock_irqrestore(&hw->job_lock, flags);
		if (WARN_ON_ONCE(!exec)) {
			mutex_unlock(&hw->run_lock);
			return;
		}
		if (WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, ret, true, &retirement))) {
			mutex_unlock(&hw->run_lock);
			return;
		}
		job = retirement.job;
		ret = retirement.result;

		if (ret == -EIO && hw->type == RK_RGA_HW_RGA2 &&
		    (job->unmappable_hw_type_mask &
		     RK_RGA_HW_TYPE_MASK_RGA2)) {
			dispatch_session = READ_ONCE(job->session);
			if (dispatch_session &&
			    rk_rga_session_begin_job_dispatch(dispatch_session)) {
				fallback_hw =
					rk_rga_hw_get_for_job(job, &fallback_error);
				if (fallback_hw) {
					int replace_ret;

					rk_rga_debug_record(rga,
							    RK_RGA_DEBUG_JOB_REROUTE,
							    job, job->current_task,
							    ret, 0, ret);
					atomic_inc(&rga->dmabuf_rga2_reroute_count);
					rk_rga_job_release_hw(job);
					replace_ret = rk_rga_job_replace_exec(
						job, job->current_task);
					if (replace_ret) {
						rk_rga_hw_put(fallback_hw);
						rk_rga_session_end_job_dispatch(
							dispatch_session);
						rk_rga_job_complete_queued(
							job, replace_ret);
						mutex_unlock(&hw->run_lock);
						continue;
					}
					mutex_unlock(&hw->run_lock);
					rk_rga_job_queue_on_hw(job, fallback_hw, false);
					rk_rga_session_end_job_dispatch(dispatch_session);
					/*
					 * Loop, never recurse: every queued job
					 * can take this path, and the queue
					 * length is set by userspace.
					 */
					continue;
				}
				rk_rga_session_end_job_dispatch(dispatch_session);
			}
		}

		if (ret)
			rk_rga_debug_record(rga, RK_RGA_DEBUG_JOB_FAIL, job,
					    job->current_task, ret, 0, 0);

		rk_rga_job_complete_queued(job, ret);
		mutex_unlock(&hw->run_lock);
	}
}

static void rk_rga_hw_age_jobs_after(struct rk_rga_hw *hw,
				     struct rk_rga_job *job)
{
	struct list_head *entry;

	for (entry = job->node.next; entry != &hw->job_queue;
	     entry = entry->next) {
		struct rk_rga_job *pos =
			list_entry(entry, struct rk_rga_job, node);

		if (pos->priority < RK_RGA_SCHED_PRIORITY_MAX)
			pos->priority++;
	}
}

static void rk_rga_hw_enqueue_job_locked(struct rk_rga_hw *hw,
					 struct rk_rga_job *job)
{
	struct rk_rga_job *pos;

	job->queued = true;
	if (job->priority) {
		list_for_each_entry(pos, &hw->job_queue, node) {
			if (job->priority > pos->priority) {
				list_add_tail(&job->node, &pos->node);
				rk_rga_hw_age_jobs_after(hw, job);
				goto queued;
			}
		}
	}

	list_add_tail(&job->node, &hw->job_queue);

queued:
	hw->queued_jobs++;
#if IS_ENABLED(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST)
	if (hw->kunit_job_queued)
		complete(hw->kunit_job_queued);
#endif
}

static int rk_rga_job_queue_ref(struct rk_rga_job *job, bool take_ref)
{
	struct rk_rga_hw *hw;
	int ret;

	hw = rk_rga_hw_get_for_job(job, &ret);
	if (!hw) {
		if (ret == -EOPNOTSUPP)
			atomic_inc(&job->rga->unsupported_count);
		rk_rga_job_complete(job, ret);
		if (!take_ref)
			rk_rga_job_put(job);
		return ret;
	}

	return rk_rga_job_queue_on_hw(job, hw, take_ref);
}

static int rk_rga_job_queue_on_hw(struct rk_rga_job *job, struct rk_rga_hw *hw,
				  bool take_ref)
{
	struct rk_rga_task_exec *exec = READ_ONCE(job->current_exec);
	unsigned long flags;
	int ret;

	if (WARN_ON_ONCE(!exec)) {
		rk_rga_hw_put(hw);
		return -EINVAL;
	}
	exec->hw = hw;
	if (!job->rga)
		job->rga = hw->rga;
	if (take_ref)
		rk_rga_job_get(job);

	/*
	 * A suspended core is not refused here.  Userspace is frozen while it
	 * sleeps, so this is already admitted work (the next task of a request,
	 * or a job whose acquire fence just signalled) that must wait for
	 * resume, not fail: rk_rga_hw_dispatch() leaves it queued.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->removing || hw->resume_failed || hw->recovery_failed) {
		ret = hw->removing ? -ENODEV : -EIO;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_job_complete_queued(job, ret);
		return ret;
	}

	/*
	 * Once queued, the job owns the caller's hardware reference, and
	 * another context can finish it and let an unbind free @hw before the
	 * dispatch below touches it.  Hold a reference of our own across it.
	 */
	refcount_inc(&hw->refs);
	rk_rga_hw_enqueue_job_locked(hw, job);
	atomic_inc(&hw->rga->scheduled_job_count);
	rk_rga_count_core(hw->rga->scheduled_core_count, hw);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	rk_rga_hw_dispatch(hw);
	rk_rga_hw_put(hw);

	return 0;
}

static int rk_rga_job_queue(struct rk_rga_job *job)
{
	return rk_rga_job_queue_ref(job, true);
}

static int rk_rga_job_wait(struct rk_rga_job *job)
{
	int ret;

	/*
	 * An acquire fence may never signal, and a core whose reset failed
	 * keeps its job, so this wait may never end: let a fatal signal break
	 * it.  The session still owns the job and retires it on close, exactly
	 * as it does an asynchronous one.  Any other signal has to wait: the
	 * request is consumed, so the call could not be restarted.  Stay
	 * freezable, or a fence that is late would keep the system from
	 * suspending.
	 *
	 * The acquire pairs with completion's release store before reading the
	 * result.
	 */
	ret = wait_event_state(job->wait, smp_load_acquire(&job->done),
			       (TASK_KILLABLE | TASK_FREEZABLE));
	if (ret)
		return ret;

	return READ_ONCE(job->result);
}

static void rk_rga_hw_abort_queued_jobs(struct rk_rga_hw *hw, int result)
{
	struct rk_rga_job *job, *tmp;
	unsigned long flags;
	LIST_HEAD(aborted);

	spin_lock_irqsave(&hw->job_lock, flags);
	list_splice_init(&hw->job_queue, &aborted);
	list_for_each_entry(job, &aborted, node)
		job->queued = false;
	hw->queued_jobs = 0;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	list_for_each_entry_safe(job, tmp, &aborted, node) {
		list_del_init(&job->node);
		rk_rga_job_complete_queued(job, result);
	}
}

/*
 * A core that did not come back from system sleep keeps its dispatch gate
 * closed until a later resume succeeds.  Work parked on it while it slept
 * would wait behind that gate forever, so stop parking and fail what is
 * queued.
 */
static void rk_rga_hw_fail_resume(struct rk_rga_hw *hw)
{
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->resume_failed = true;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	rk_rga_hw_abort_queued_jobs(hw, -EIO);
}

static int rk_rga_hw_abort_jobs(struct rk_rga_hw *hw, int result)
{
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec *active_exec = NULL;
	struct rk_rga_job *job, *tmp;
	struct rk_rga_job *active = NULL;
	unsigned long flags;
	bool irq_disabled;
	int reset_ret = 0;
	LIST_HEAD(aborted);

	rk_rga_hw_cancel_timeout_sync(hw);
	irq_disabled = rk_rga_hw_disable_irq(hw);

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	active_exec = rk_rga_hw_take_active_locked(hw, &claim);
	if (active_exec)
		active = active_exec->job;
	list_for_each_entry_safe(job, tmp, &hw->job_queue, node) {
		list_del_init(&job->node);
		job->queued = false;
		list_add_tail(&job->node, &aborted);
	}
	hw->queued_jobs = 0;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (active) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		if (reset_ret) {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, false, &retirement));
		} else {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, true, &retirement));
		}
	}
	rk_rga_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	rk_rga_hw_cancel_timeout_sync(hw);

	if (active && !reset_ret)
		rk_rga_job_complete_queued(active, result);

	list_for_each_entry_safe(job, tmp, &aborted, node) {
		list_del_init(&job->node);
		rk_rga_job_complete_queued(job, result);
	}

	return reset_ret;
}

static bool rk_rga_hw_abort_session_jobs(struct rk_rga_hw *hw,
					 struct rk_rga_session *session,
					 int result, int *stop_ret)
{
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec *active_exec = NULL;
	struct rk_rga_job *job, *tmp;
	struct rk_rga_job *active = NULL;
	unsigned long flags;
	bool dispatch = false;
	bool irq_disabled;
	int reset_ret = 0;
	LIST_HEAD(aborted);

	if (stop_ret)
		*stop_ret = 0;

	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	active = rk_rga_hw_active_job_locked(hw);
	if (active && active->session == session) {
		active_exec = rk_rga_hw_take_active_locked(hw, &claim);
		active = active_exec ? active_exec->job : NULL;
	} else {
		active = NULL;
	}

	list_for_each_entry_safe(job, tmp, &hw->job_queue, node) {
		if (job->session != session)
			continue;

		list_del_init(&job->node);
		job->queued = false;
		hw->queued_jobs--;
		list_add_tail(&job->node, &aborted);
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (active) {
		rk_rga_hw_cancel_timeout(hw);
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		if (reset_ret) {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, false, &retirement));
		} else {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, true, &retirement));
		}
	}
	rk_rga_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);

	if (active && !reset_ret) {
		rk_rga_job_complete_queued(active, result);
		dispatch = true;
	}
	if (stop_ret)
		*stop_ret = reset_ret;

	list_for_each_entry_safe(job, tmp, &aborted, node) {
		list_del_init(&job->node);
		rk_rga_job_complete_queued(job, result);
		dispatch = true;
	}

	return dispatch;
}

static void rk_rga_session_abort_hw_jobs(struct rk_rga_session *session,
					 int result)
{
	struct rk_rga_hw *hws[RK_RGA_CORE_COUNTER_COUNT];
	struct rk_rga_hw *hw;
	u32 count = 0;

	mutex_lock(&session->rga->hw_lock);
	list_for_each_entry(hw, &session->rga->hw_list, node) {
		if (count >= ARRAY_SIZE(hws))
			break;

		refcount_inc(&hw->refs);
		hws[count++] = hw;
	}
	mutex_unlock(&session->rga->hw_lock);

	for (u32 i = 0; i < count; i++) {
		unsigned int stop_attempt = 0;
		int stop_ret;

		hw = hws[i];
		do {
			if (rk_rga_hw_abort_session_jobs(hw, session, result,
						     &stop_ret))
				rk_rga_hw_dispatch(hw);
			if (stop_ret) {
				rk_rga_hw_abort_queued_jobs(hw, -EIO);
				rk_rga_abort_incompatible_pending_acquire_jobs(
					session->rga, -EIO);
				if (!(stop_attempt++ % 10))
					dev_crit(hw->dev,
						 "close retrying: active DMA is not yet stopped or isolated: %d\n",
						 stop_ret);
				msleep(1000);
			}
		} while (stop_ret);
		if (READ_ONCE(hw->recovery_failed))
			rk_rga_abort_incompatible_pending_acquire_jobs(
				session->rga, -EIO);
		rk_rga_hw_put(hw);
	}
}

static void rk_rga_job_acquire_work(struct work_struct *work)
{
	struct rk_rga_acquire_set *set =
		container_of(work, struct rk_rga_acquire_set, work);
	struct rk_rga_job *job = READ_ONCE(set->job);
	struct rk_rga_session *session = READ_ONCE(job->session);
	bool dispatching = false;
	int ret = READ_ONCE(set->result);

	if (!ret && session)
		dispatching =
			rk_rga_session_begin_acquire_dispatch(session, job);
	else
		rk_rga_job_set_waiting_acquire(job, false);
	if (!ret && !dispatching) {
		rk_rga_job_set_waiting_acquire(job, false);
		rk_rga_job_set_acquire_result(job, -EFAULT);
		ret = READ_ONCE(set->result);
	}

	if (ret)
		rk_rga_job_complete(job, ret);
	else
		rk_rga_job_queue(job);
	if (dispatching)
		rk_rga_session_end_job_dispatch(session);

	rk_rga_job_put(job);
}

/* Like rk_rga_job_queue(), a failure completes the job. */
static int rk_rga_job_queue_after_acquires(struct rk_rga_job *job)
{
	int ret;

	rk_rga_job_get(job);
	ret = rk_rga_job_arm_acquire_callbacks(job);
	if (ret) {
		rk_rga_job_put(job);
		rk_rga_job_complete(job, ret);
		return ret;
	}
	if (!rk_rga_pending_job_can_run_on_core_mask(
		    job, rk_rga_available_core_mask(job->rga)))
		rk_rga_job_abort_pending_acquire(job, -ENODEV);

	return 0;
}

static int rk_rga_job_submit(struct rk_rga_session *session,
			     struct rk_rga_job *job, int *release_fence_fd,
			     struct sync_file **release_sync_file)
{
	struct sync_file *sync_file = NULL;
	bool acquire_pending = false;
	int ret;

	if (release_fence_fd)
		*release_fence_fd = -1;
	if (release_sync_file)
		*release_sync_file = NULL;
	if (job->sync_mode == RGA_BLIT_ASYNC &&
	    (!release_fence_fd || !release_sync_file))
		return -EINVAL;

	ret = rk_rga_job_prepare_release_fence(job);
	if (ret)
		return ret;

	ret = rk_rga_session_track_job(session, job);
	if (ret)
		return ret;

	ret = rk_rga_job_acquire_status(job, &acquire_pending);
	if (ret) {
		rk_rga_job_complete(job, ret);
		return ret;
	}

	if (job->sync_mode == RGA_BLIT_ASYNC) {
		ret = rk_rga_fence_create_fd(job->release_fence, &sync_file);
		if (ret < 0) {
			rk_rga_job_complete(job, ret);
			return ret;
		}
		job->release_fence_fd = ret;
	}

	if (acquire_pending)
		ret = rk_rga_job_queue_after_acquires(job);
	else
		ret = rk_rga_job_queue(job);
	if (ret) {
		if (sync_file) {
			rk_rga_fence_abort_fd(job->release_fence_fd, sync_file);
			job->release_fence_fd = -1;
		}
		return ret;
	}

	if (!sync_file)
		return rk_rga_job_wait(job);

	*release_fence_fd = job->release_fence_fd;
	*release_sync_file = sync_file;

	return 0;
}

static int rk_rga_copy_user_tasks(const struct rga_user_request *user,
				  struct rga_req **tasks_out)
{
	struct rga_req *tasks;
	size_t bytes;
	u64 task_ptr;

	bytes = array_size(user->task_num, sizeof(*tasks));
	if (bytes == SIZE_MAX)
		return -EOVERFLOW;

	task_ptr = user->task_ptr;
	tasks = memdup_user(u64_to_user_ptr(task_ptr), bytes);
	if (IS_ERR(tasks))
		return PTR_ERR(tasks);

	*tasks_out = tasks;

	return 0;
}

static int rk_rga_request_config(struct rk_rga_session *session,
				 const struct rga_user_request *user,
				 struct rk_rga_job **job_out)
{
	struct rk_rga_request *request;
	struct rk_rga_request *consumed = NULL;
	struct rk_rga_acquire_fd *acquire_fds;
	struct dma_fence **fences = NULL;
	struct rk_rga_import **imports = NULL;
	struct rk_rga_task_imports *task_imports = NULL;
	struct rga_req *tasks = NULL;
	u32 *gauss_coeffs = NULL;
	u32 acquire_fd_count = 0;
	u32 fence_count = 0;
	u32 import_count = 0;
	bool close_acquire_fds = false;
	int ret;

	ret = rk_rga_copy_user_tasks(user, &tasks);
	if (ret)
		return ret;

	ret = rk_rga_copy_gauss_coeffs(tasks, user->task_num, &gauss_coeffs);
	if (ret) {
		kfree(tasks);
		return ret;
	}

	acquire_fds = kcalloc(RGA_TASK_NUM_MAX + 1, sizeof(*acquire_fds),
			      GFP_KERNEL);
	if (!acquire_fds) {
		kfree(gauss_coeffs);
		kfree(tasks);
		return -ENOMEM;
	}

	mutex_lock(&session->lock);
	request = idr_find(&session->requests, user->id);
	if (!request) {
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = rk_rga_prepare_tasks_locked(session, tasks, user->task_num,
					  (__s32)user->acquire_fence_fd,
					  &imports, &import_count,
					  &task_imports,
					  &fences, &fence_count,
					  acquire_fds, &acquire_fd_count);
	if (ret)
		goto out_unlock;

	rk_rga_request_clear_fences(request);
	kfree(request->task_imports);
	rk_rga_request_clear_imports(request);
	rk_rga_request_clear_gauss(request);
	kfree(request->tasks);
	request->tasks = tasks;
	request->rga = session->rga;
	request->task_imports = task_imports;
	request->imports = imports;
	request->acquire_fences = fences;
	request->gauss_coeffs = gauss_coeffs;
	request->import_count = import_count;
	request->acquire_fence_count = fence_count;
	request->task_count = user->task_num;
	request->sync_mode = user->sync_mode;
	request->mpi_config_flags = user->mpi_config_flags;
	request->acquire_fence_fd = user->acquire_fence_fd;
	request->release_fence_fd = -1;
	request->configured = true;
	tasks = NULL;
	task_imports = NULL;
	imports = NULL;
	fences = NULL;
	gauss_coeffs = NULL;
	import_count = 0;
	fence_count = 0;
	close_acquire_fds = true;

	if (job_out) {
		ret = rk_rga_job_clone_request_locked(request, job_out);
		if (ret)
			goto out_unlock;
		/*
		 * A terminal submit consumes the request while its identity is
		 * protected by session->lock.  Removing it after submission by
		 * integer id allowed cancel/create in another thread to reuse the id
		 * and have this submit free the replacement request instead.
		 */
		consumed = idr_remove(&session->requests, user->id);
		WARN_ON_ONCE(consumed != request);
	}

out_unlock:
	mutex_unlock(&session->lock);
	if (consumed)
		rk_rga_request_free(consumed);
	if (close_acquire_fds)
		rk_rga_close_kernel_acquire_fds(acquire_fds,
						acquire_fd_count);
	rk_rga_put_import_array(imports, import_count);
	rk_rga_put_fence_array(fences, fence_count);
	kfree(task_imports);
	kfree(gauss_coeffs);
	kfree(tasks);
	kfree(acquire_fds);

	return ret;
}

static int rk_rga_import_buffer_size(const struct rga_external_buffer *buffer,
				     size_t *size)
{
	struct rk_rga_img_layout layout;
	struct rga_img_info_t img = {};
	int ret;

	if (buffer->memory_parm.size) {
		*size = buffer->memory_parm.size;
		return 0;
	}

	/*
	 * The geometry fields are u32 in the import ABI but u16 everywhere the
	 * image is described, so anything wider cannot be represented.  Reject
	 * it: truncating instead would silently size the import from the low
	 * 16 bits and pin a fraction of the buffer the caller asked for.
	 */
	if (buffer->memory_parm.width > U16_MAX ||
	    buffer->memory_parm.height > U16_MAX)
		return -EINVAL;

	img.vir_w = buffer->memory_parm.width;
	img.vir_h = buffer->memory_parm.height;
	img.format = buffer->memory_parm.format;

	ret = rk_rga_img_layout(&img, &layout);
	if (ret)
		return ret;

	*size = layout.total_size;

	return 0;
}

static int rk_rga_map_userptr_sgt_iommu(struct rk_rga_import *import,
					struct device *dev,
					enum dma_data_direction dma_dir,
					struct sg_table *sgt,
					dma_addr_t *iova_out,
					struct iommu_domain **domain_out,
					size_t *iova_size_out)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	struct sg_table aligned_sgt;
	size_t data_size;
	size_t map_size;
	dma_addr_t iova;
	ssize_t mapped;
	int prot;
	int ret;

	if (!domain || !(domain->type & __IOMMU_DOMAIN_PAGING))
		return -EOPNOTSUPP;

	memset(&aligned_sgt, 0, sizeof(aligned_sgt));
	ret = rk_rga_alloc_aligned_sgt(sgt, &aligned_sgt, &data_size,
				       &map_size);
	if (ret)
		return ret;

	ret = rk_rga_alloc_iommu_iova(domain, dev, map_size, &iova);
	if (ret)
		goto err_free_aligned_sgt;

	prot = rk_rga_iommu_prot(dev, dma_dir);
	if (!prot) {
		ret = -EINVAL;
		goto err_free_iova;
	}

	mapped = iommu_map_sg(domain, iova, aligned_sgt.sgl,
			      aligned_sgt.orig_nents, prot, GFP_KERNEL);
	if (mapped < 0) {
		ret = mapped;
		goto err_free_iova;
	}
	if ((size_t)mapped < map_size) {
		if (mapped)
			iommu_unmap(domain, iova, mapped);
		ret = -EIO;
		goto err_free_iova;
	}

	*iova_out = iova + import->page_offset;
	ret = rk_rga_check_iova_span(*iova_out, data_size,
				     "driver-owned userptr IOMMU", true);
	if (ret)
		goto err_unmap_iova;

	sg_free_table(&aligned_sgt);
	*domain_out = domain;
	*iova_size_out = map_size;

	return 0;

err_unmap_iova:
	iommu_unmap(domain, iova, map_size);
err_free_iova:
	rk_rga_free_iommu_iova(domain, iova, map_size);
err_free_aligned_sgt:
	sg_free_table(&aligned_sgt);
	return ret;
}

static int rk_rga_map_userptr_sgt(struct rk_rga_import *import,
				  struct device *dev,
				  enum dma_data_direction dma_dir,
				  struct sg_table **sgt_out,
				  struct rk_rga_userptr_view **view_out,
				  dma_addr_t *iova_out,
				  struct iommu_domain **domain_out,
				  size_t *iova_size_out,
				  bool *iommu_mapped_out,
				  bool allow_rga2_mmu,
				  bool *rga2_mmu_out)
{
	struct rk_rga_userptr_view *view;
	struct sg_table *sgt;
	bool force_iommu;
	int ret;

	*sgt_out = NULL;
	*view_out = NULL;
	*domain_out = NULL;
	*iova_size_out = 0;
	*iommu_mapped_out = false;
	*rga2_mmu_out = false;

	ret = rk_rga_userptr_view_create(import, dev, dma_dir, &view);
	if (ret)
		return ret;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt) {
		ret = -ENOMEM;
		goto err_release_view;
	}

	/*
	 * RGA2 is limited to 32-bit DMA on a system with memory above 4 GiB, so
	 * dma_map_sgtable() may bounce USERPTR pages through SWIOTLB.  SWIOTLB has
	 * a strict per-mapping limit even when its pool is otherwise empty.  Do
	 * not coalesce physically adjacent pages into an entry larger than the
	 * selected DMA backend can map; RGA2's internal MMU already consumes the
	 * resulting multi-entry view.
	 */
	ret = sg_alloc_table_from_pages_segment(sgt, view->pages,
						import->page_count,
						import->page_offset,
						import->size,
						rk_rga_dma_max_segment_size(dev),
						GFP_KERNEL);
	if (ret)
		goto err_free_sgt;

	ret = dma_map_sgtable(dev, sgt, dma_dir, 0);
	if (ret)
		goto err_free_table;

	force_iommu = READ_ONCE(import->rga->route_b_force_remap);
	ret = rk_rga_check_dma_sgt(sgt, "userptr", import->size, iova_out,
				   false);
	if (!ret && !force_iommu) {
		dma_sync_sgtable_for_cpu(dev, sgt, dma_dir);
		view->cpu_owned = true;
		*sgt_out = sgt;
		*view_out = view;
		return 0;
	}
	if (!force_iommu && allow_rga2_mmu &&
	    (ret == -EOPNOTSUPP || ret == -EOVERFLOW) &&
	    !rk_rga_check_dma_sgt_coverage(sgt, import->size, iova_out)) {
		/*
		 * Keep the RGA2 DMA mapping alive. Its mapped DMA entries may
		 * include SWIOTLB storage, and the internal RGA MMU page table
		 * must point at exactly those device-visible addresses.
		 */
		dma_sync_sgtable_for_cpu(dev, sgt, dma_dir);
		view->cpu_owned = true;
		*iova_out = 0;
		*sgt_out = sgt;
		*view_out = view;
		*rga2_mmu_out = true;
		return 0;
	}

	/*
	 * Route B maps the pinned pages under a driver-owned IOVA, so the
	 * DMA-API mapping is abandoned here.  Release it and clear its
	 * bookkeeping before remapping: leaving a SWIOTLB-bounced mapping
	 * alive would point the later dma_sync_sgtable_*() calls at the bounce
	 * buffer instead of the pages the device reads and writes, and the
	 * copy-back in dma_unmap_sgtable() would overwrite the device's output
	 * with a pre-job snapshot.
	 */
	dma_unmap_sgtable(dev, sgt, dma_dir, 0);
	rk_rga_reset_sgt_dma_state(sgt);

	if (ret && ret != -EOPNOTSUPP && ret != -EOVERFLOW)
		goto err_free_table;

	atomic_inc(&import->rga->route_b_attempt_count);
	ret = rk_rga_map_userptr_sgt_iommu(import, dev, dma_dir, sgt, iova_out,
					   domain_out, iova_size_out);
	if (ret)
		goto err_free_table;

	atomic_inc(&import->rga->route_b_ok_count);
	atomic_inc(&import->rga->route_b_active_count);

	*sgt_out = sgt;
	*view_out = view;
	*iommu_mapped_out = true;
	view->cpu_owned = true;

	return 0;

err_free_table:
	sg_free_table(sgt);
err_free_sgt:
	kfree(sgt);
err_release_view:
	rk_rga_userptr_view_release(view);
	return ret;
}

/*
 * Consume @dmabuf on every path. On success its reference belongs to the
 * returned import; on failure it is dropped here.
 */
static int rk_rga_import_dmabuf_object(struct rk_rga_service *rga,
				       struct dma_buf *dmabuf, int fd,
				       struct rk_rga_import **import_out)
{
	struct rk_rga_import *import;

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	if (!import) {
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}
	rk_rga_import_init(import, rga, RK_RGA_IMPORT_DMABUF);
	import->fd = fd;
	import->dmabuf = dmabuf;
	import->size = dmabuf->size;
	/*
	 * A persistent DMA_TO_DEVICE attachment disagrees with later destination
	 * CPU access, while a persistent bidirectional SWIOTLB mapping could copy
	 * an unused stale snapshot over output written through the selected job's
	 * attachment. The common import identity remains in iova until the job
	 * path knows the selected core and data direction.
	 */
	mutex_lock(&rga->import_lock);
	rk_rga_import_register_locked(import);
	mutex_unlock(&rga->import_lock);
	*import_out = import;

	return 0;
}

static int rk_rga_import_dmabuf(struct rk_rga_service *rga,
				struct rga_external_buffer *buffer,
				struct rk_rga_import **import_out)
{
	struct dma_buf *dmabuf;
	int fd;
	int ret;

	ret = rk_rga_import_dmabuf_fd(buffer, &fd);
	if (ret)
		return ret;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	return rk_rga_import_dmabuf_object(rga, dmabuf, fd, import_out);
}

/*
 * Decide whether a pinned USERPTR range could share memory with a DMA-BUF.
 *
 * This asks the pages themselves, not the address range that produced them.
 * The pages are already pinned, so the answer cannot go stale, and it needs
 * no mmap_lock and no untagging of the user address -- a VMA scan would have
 * to re-derive both and would race the pin that follows it.
 *
 * The DMA-BUF exporters reachable on this platform allocate their own pages
 * (dma-heap, DRM/GEM) or wrap page-cache folios (udmabuf over memfd/shmem);
 * none of those is anonymous, so an all-anonymous pin cannot overlap one.
 * This is a platform property, not a Linux-wide guarantee: a driver that
 * pins the caller's anonymous pages and exports them as a DMA-BUF, such as
 * etnaviv's userptr GEM (amdgpu explicitly refuses that export), would
 * defeat it.  No such exporter probes on RK3588.  The residual is a
 * corrupted blit into the caller's own memory, not a kernel-safety problem,
 * and the vendor driver performs no aliasing check at all.
 */
static bool rk_rga_userptr_pages_are_anon(struct page **pages,
					  unsigned int page_count)
{
	unsigned int i;

	if (!pages || !page_count)
		return false;

	for (i = 0; i < page_count; i++) {
		if (!pages[i] || !PageAnon(pages[i]))
			return false;
	}

	return true;
}

static int rk_rga_import_userptr(struct rk_rga_service *rga,
				 struct rga_external_buffer *buffer,
				 struct rk_rga_import **import_out)
{
	struct rk_rga_import *import;
	struct page **pages;
	unsigned long start;
	unsigned long addr;
	unsigned int page_count;
	unsigned int page_offset;
	size_t nr_pages;
	size_t span;
	size_t size;
	int pinned;
	bool anon_backed;
	int ret;

	if ((u64)(unsigned long)buffer->memory != buffer->memory)
		return -EINVAL;

	ret = rk_rga_import_buffer_size(buffer, &size);
	if (ret)
		return ret;
	if (!size)
		return -EINVAL;
	if (!access_ok(u64_to_user_ptr(buffer->memory), size))
		return -EFAULT;

	addr = (unsigned long)buffer->memory;
	start = addr & PAGE_MASK;
	page_offset = offset_in_page(addr);
	if (check_add_overflow(size, (size_t)page_offset, &span))
		return -EOVERFLOW;
	nr_pages = DIV_ROUND_UP(span, (size_t)PAGE_SIZE);
	if (!nr_pages || nr_pages > INT_MAX)
		return -EOVERFLOW;
	page_count = nr_pages;
	if (!rk_rga_charge_userptr_pages(rga, page_count))
		return -ENOMEM;

	/*
	 * The page count comes from an unbounded u32 buffer size and is sized
	 * before anything is pinned, so a bogus size costs the caller nothing
	 * and must not turn into a huge contiguous kernel allocation: a 4 GiB
	 * request alone asks for an 8 MiB array, past MAX_PAGE_ORDER, which
	 * would warn rather than fail cleanly.  Let it fall back to vmalloc.
	 */
	pages = kvcalloc(page_count, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		rk_rga_uncharge_userptr_pages(rga, page_count);
		return -ENOMEM;
	}

	pinned = pin_user_pages_fast(start, page_count,
				     FOLL_WRITE | FOLL_LONGTERM, pages);
	if (pinned != page_count) {
		if (pinned > 0)
			unpin_user_pages(pages, pinned);
		kvfree(pages);
		rk_rga_uncharge_userptr_pages(rga, page_count);
		return pinned < 0 ? pinned : -EFAULT;
	}
	anon_backed = rk_rga_userptr_pages_are_anon(pages, page_count);

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	if (!import) {
		unpin_user_pages(pages, page_count);
		kvfree(pages);
		rk_rga_uncharge_userptr_pages(rga, page_count);
		return -ENOMEM;
	}

	rk_rga_import_init(import, rga, RK_RGA_IMPORT_USERPTR);
	import->pages = pages;
	import->size = size;
	import->page_count = page_count;
	import->pinned_pages = page_count;
	import->userptr_pages_charged = true;
	import->page_offset = page_offset;
	import->userptr_anon_backed = anon_backed;

	ret = rk_rga_userptr_build_extents(import);
	if (ret) {
		rk_rga_import_put(import);
		return ret;
	}

	/*
	 * Do not map against an arbitrary core here. Legacy requests synthesize
	 * these imports before scheduling, while Rockchip IOMMU invalidation is
	 * effective only with the selected core's power domain enabled. The job
	 * path maps the pinned pages after rk_rga_hw_power_on() and releases that
	 * mapping before the matching power-off.
	 */
	mutex_lock(&rga->import_lock);
	rk_rga_import_register_locked(import);
	mutex_unlock(&rga->import_lock);
	*import_out = import;

	return 0;
}

static int rk_rga_import_one(struct rk_rga_session *session,
			     struct rga_external_buffer *buffer,
			     struct rk_rga_import **import_out)
{
	struct rk_rga_import *import;
	int handle;
	int ret;

	switch (buffer->type) {
	case RGA_DMA_BUFFER:
		ret = rk_rga_import_dmabuf(session->rga, buffer, &import);
		break;
	case RGA_VIRTUAL_ADDRESS:
		ret = rk_rga_import_userptr(session->rga, buffer, &import);
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (ret)
		return ret;

	mutex_lock(&session->lock);
	handle = idr_alloc(&session->imports, import, 1, 0, GFP_KERNEL);
	if (handle >= 0) {
		import->counted = true;
		atomic_inc(&session->rga->import_count);
		/* Keep rollback identity stable even if another thread releases it. */
		refcount_inc(&import->refs);
	}
	mutex_unlock(&session->lock);
	if (handle < 0) {
		rk_rga_import_put(import);
		return handle;
	}

	buffer->handle = handle;
	*import_out = import;

	return handle;
}

static long rk_rga_ioctl_import_buffer(unsigned long arg,
				       struct rk_rga_session *session)
{
	struct rk_rga_import *imported_obj[RGA_BUFFER_POOL_SIZE_MAX];
	struct rga_buffer_pool pool;
	struct rga_external_buffer *buffers;
	int imported[RGA_BUFFER_POOL_SIZE_MAX];
	u32 imported_count = 0;
	size_t bytes;
	int ret = 0;

	if (copy_from_user(&pool, (void __user *)arg, sizeof(pool)))
		return -EFAULT;
	if (pool.size > RGA_BUFFER_POOL_SIZE_MAX)
		return -EFBIG;
	if (!pool.buffers_ptr)
		return -EFAULT;

	bytes = sizeof(*buffers) * pool.size;
	buffers = memdup_user(u64_to_user_ptr(pool.buffers_ptr), bytes);
	if (IS_ERR(buffers))
		return PTR_ERR(buffers);

	for (u32 i = 0; i < pool.size; i++) {
		struct rk_rga_import *import = NULL;

		ret = rk_rga_import_one(session, &buffers[i], &import);
		if (ret < 0)
			goto rollback;
		imported_obj[imported_count] = import;
		imported[imported_count++] = ret;
	}

	if (copy_to_user(u64_to_user_ptr(pool.buffers_ptr), buffers, bytes)) {
		ret = -EFAULT;
		goto rollback;
	}
	while (imported_count)
		rk_rga_import_put(imported_obj[--imported_count]);

out:
	kfree(buffers);
	return ret;

rollback:
	while (imported_count) {
		void *ptr = NULL;
		int handle;

		imported_count--;
		handle = imported[imported_count];
		/*
		 * Another thread sharing this fd may have released one of these
		 * handles and imported its own buffer in the window since we
		 * allocated it, and idr_alloc() hands out the lowest free id,
		 * so the same id can already belong to somebody else.  Undo the
		 * slot only while it still holds the import this call put
		 * there, or the rollback frees an unrelated live buffer.
		 */
		mutex_lock(&session->lock);
		if (idr_find(&session->imports, handle) ==
		    imported_obj[imported_count])
			ptr = idr_remove(&session->imports, handle);
		mutex_unlock(&session->lock);
		if (ptr)
			rk_rga_import_put(ptr);
		rk_rga_import_put(imported_obj[imported_count]);
	}
	goto out;
}

static long rk_rga_ioctl_release_buffer(unsigned long arg,
					struct rk_rga_session *session)
{
	struct rga_buffer_pool pool;
	struct rga_external_buffer *buffers;
	size_t bytes;
	int ret = 0;

	if (copy_from_user(&pool, (void __user *)arg, sizeof(pool)))
		return -EFAULT;
	if (pool.size > RGA_BUFFER_POOL_SIZE_MAX)
		return -EFBIG;
	if (!pool.buffers_ptr)
		return -EFAULT;

	bytes = sizeof(*buffers) * pool.size;
	buffers = memdup_user(u64_to_user_ptr(pool.buffers_ptr), bytes);
	if (IS_ERR(buffers))
		return PTR_ERR(buffers);

	for (u32 i = 0; i < pool.size; i++) {
		void *ptr;

		mutex_lock(&session->lock);
		ptr = idr_remove(&session->imports, buffers[i].handle);
		mutex_unlock(&session->lock);
		if (!ptr) {
			ret = -EINVAL;
			goto out;
		}
		rk_rga_import_put(ptr);
	}

out:
	kfree(buffers);
	return ret;
}

static long rk_rga_ioctl_request_create(unsigned long arg,
					struct rk_rga_session *session)
{
	struct rk_rga_request *request;
	__u32 flags;
	int id;

	if (copy_from_user(&flags, (void __user *)arg, sizeof(flags)))
		return -EFAULT;

	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	request->flags = flags;
	request->rga = session->rga;

	mutex_lock(&session->lock);
	id = idr_alloc(&session->requests, request, 1, 0, GFP_KERNEL);
	if (id < 0) {
		mutex_unlock(&session->lock);
		kfree(request);
		return id;
	}

	if (copy_to_user((void __user *)arg, &id, sizeof(id))) {
		idr_remove(&session->requests, id);
		mutex_unlock(&session->lock);
		kfree(request);
		return -EFAULT;
	}
	mutex_unlock(&session->lock);

	return 0;
}

static int rk_rga_request_check(const struct rga_user_request *user)
{
	if (!user->id)
		return -EINVAL;
	if (!user->task_ptr)
		return -EINVAL;
	if (!user->task_num)
		return -EINVAL;
	if (user->task_num > RGA_TASK_NUM_MAX)
		return -EFBIG;
	if (user->sync_mode != RGA_BLIT_SYNC &&
	    user->sync_mode != RGA_BLIT_ASYNC)
		return -EINVAL;

	return 0;
}

static int rk_rga_request_ioctl_ret(int ret)
{
	return ret ? -EFAULT : 0;
}

static long rk_rga_ioctl_request_submit(unsigned long arg,
					struct rk_rga_session *session,
					bool run)
{
	struct rk_rga_job *job = NULL;
	struct sync_file *release_sync_file = NULL;
	struct rga_user_request user;
	int release_fence_fd = -1;
	int ret;

	if (copy_from_user(&user, (void __user *)arg, sizeof(user)))
		return -EFAULT;

	ret = rk_rga_request_check(&user);
	if (ret)
		return ret;

	ret = rk_rga_request_config(session, &user, run ? &job : NULL);
	if (ret) {
		/*
		 * ABI.rst normalizes preparation failures to the BSP wrapper's
		 * -EFAULT, which is deliberate and stays. Record the real
		 * errno first: after the wrapper it is the only thing that
		 * could have distinguished ~340 rejection causes, and it is
		 * gone.
		 */
		rk_rga_debug_record(session->rga, RK_RGA_DEBUG_REJECT_CONFIG,
				    NULL, 0, ret, 0, 0);
		return rk_rga_request_ioctl_ret(ret);
	}

	if (run) {
		ret = rk_rga_job_submit(session, job, &release_fence_fd,
					user.sync_mode == RGA_BLIT_ASYNC ?
					&release_sync_file : NULL);
		if (ret) {
			rk_rga_debug_record(session->rga,
					    RK_RGA_DEBUG_REJECT_SUBMIT, NULL,
					    0, ret, 0, 0);
			ret = rk_rga_request_ioctl_ret(ret);
		} else if (user.sync_mode == RGA_BLIT_ASYNC) {
			if (release_fence_fd < 0 || !release_sync_file) {
				ret = -EFAULT;
			} else {
				user.release_fence_fd = release_fence_fd;
				if (copy_to_user((void __user *)arg, &user,
						 sizeof(user))) {
					rk_rga_job_abort_fd(job, release_sync_file);
					ret = -EFAULT;
				} else {
					rk_rga_job_install_fd(job, release_sync_file);
				}
			}
		}
		rk_rga_job_put(job);
		return ret;
	}

	return 0;
}

static long rk_rga_ioctl_request_cancel(unsigned long arg,
					struct rk_rga_session *session)
{
	__u32 id;

	if (copy_from_user(&id, (void __user *)arg, sizeof(id)))
		return -EFAULT;

	if (!rk_rga_request_remove_free(session, id))
		return -EINVAL;

	return 0;
}

static long rk_rga_ioctl_get_version(struct rk_rga_service *rga,
				      unsigned long arg)
{
	char version[RGA_VERSION_SIZE] = "0.00";

	mutex_lock(&rga->hw_lock);
	if (rga->hw_versions.size) {
		struct rga_version_t *first = &rga->hw_versions.version[0];

		snprintf(version, sizeof(version), "%x.%02x",
			 first->major, first->minor);
	}
	mutex_unlock(&rga->hw_lock);

	if (copy_to_user((void __user *)arg, version, sizeof(version)))
		return -EFAULT;

	return 0;
}

static long rk_rga_ioctl_get_rga2_version(struct rk_rga_service *rga,
					   unsigned long arg)
{
	struct rga_version_t version = {};
	struct rk_rga_hw *hw;
	bool found = false;

	mutex_lock(&rga->hw_lock);
	list_for_each_entry(hw, &rga->hw_list, node) {
		if (hw->type == RK_RGA_HW_RGA2) {
			rk_rga_set_version(&version,
					   hw->version.major,
					   hw->version.minor,
					   hw->version.revision);
			found = true;
			break;
		}
	}
	mutex_unlock(&rga->hw_lock);

	if (!found)
		return -EFAULT;
	if (copy_to_user((void __user *)arg, version.str, sizeof(version.str)))
		return -EFAULT;

	/* BSP/librga compatibility: success is reported as a positive result. */
	return true;
}

static long rk_rga_ioctl_get_hw_versions(struct rk_rga_service *rga,
					  unsigned long arg)
{
	struct rga_hw_versions_t versions;

	mutex_lock(&rga->hw_lock);
	versions = rga->hw_versions;
	mutex_unlock(&rga->hw_lock);

	if (copy_to_user((void __user *)arg, &versions, sizeof(versions)))
		return -EFAULT;

	return true;
}

static long rk_rga_ioctl_get_driver_version(unsigned long arg)
{
	struct rga_version_t version = {
		.major = DRIVER_MAJOR_VERISON,
		.minor = DRIVER_MINOR_VERSION,
		.revision = DRIVER_REVISION_VERSION,
	};

	strscpy((char *)version.str, DRIVER_VERSION, sizeof(version.str));

	if (copy_to_user((void __user *)arg, &version, sizeof(version)))
		return -EFAULT;

	return true;
}

static long rk_rga_ioctl_blit(unsigned long arg, struct rk_rga_session *session,
			      __u32 sync_mode)
{
	struct rk_rga_job *job = NULL;
	struct rk_rga_acquire_fd *acquire_fds;
	struct dma_fence **fences = NULL;
	struct rk_rga_import **imports = NULL;
	struct rk_rga_task_imports *task_imports = NULL;
	struct sync_file *release_sync_file = NULL;
	struct rga_req *task;
	struct rga_req *reply = NULL;
	u32 *gauss_coeffs = NULL;
	int release_fence_fd = -1;
	u32 acquire_fd_count = 0;
	u32 fence_count = 0;
	u32 import_count = 0;
	bool close_acquire_fds = false;
	int ret;

	task = memdup_user((void __user *)arg, sizeof(*task));
	if (IS_ERR(task))
		return PTR_ERR(task);

	if (sync_mode == RGA_BLIT_ASYNC) {
		/*
		 * Snapshot the request before rk_rga_prepare_tasks_locked()
		 * resolves handles in place.  The legacy async reply carries
		 * the caller's own request back with only out_fence_fd filled
		 * in: replying out of job->tasks instead would hand userspace
		 * the kernel-resolved DMA addresses and would race the
		 * dispatcher, which rewrites those same fields when the job
		 * starts on a core.
		 */
		reply = kmemdup(task, sizeof(*task), GFP_KERNEL);
		if (!reply) {
			kfree(task);
			return -ENOMEM;
		}
	}

	ret = rk_rga_copy_gauss_coeffs(task, 1, &gauss_coeffs);
	if (ret) {
		kfree(reply);
		kfree(task);
		return ret;
	}

	acquire_fds = kcalloc(RGA_TASK_NUM_MAX + 1, sizeof(*acquire_fds),
			      GFP_KERNEL);
	if (!acquire_fds) {
		kfree(gauss_coeffs);
		kfree(reply);
		kfree(task);
		return -ENOMEM;
	}

	mutex_lock(&session->lock);
	ret = rk_rga_prepare_tasks_locked(session, task, 1, -1,
					  &imports, &import_count,
					  &task_imports,
					  &fences, &fence_count,
					  acquire_fds, &acquire_fd_count);
	if (!ret) {
		close_acquire_fds = true;
		ret = rk_rga_job_take_prepared(session->rga, task, 1,
					       task_imports,
					       sync_mode, imports,
					       import_count, fences, fence_count,
					       gauss_coeffs,
					       &job);
		if (!ret) {
			task = NULL;
			task_imports = NULL;
			imports = NULL;
			fences = NULL;
			gauss_coeffs = NULL;
			import_count = 0;
			fence_count = 0;
		}
	}
	mutex_unlock(&session->lock);
	if (close_acquire_fds)
		rk_rga_close_kernel_acquire_fds(acquire_fds,
						acquire_fd_count);
	rk_rga_put_import_array(imports, import_count);
	rk_rga_put_fence_array(fences, fence_count);
	kfree(task_imports);
	kfree(gauss_coeffs);
	kfree(task);
	if (ret) {
		kfree(acquire_fds);
		kfree(reply);
		return ret;
	}

	ret = rk_rga_job_submit(session, job, &release_fence_fd,
				sync_mode == RGA_BLIT_ASYNC ?
				&release_sync_file : NULL);
	if (!ret && sync_mode == RGA_BLIT_ASYNC) {
		if (release_fence_fd < 0 || !release_sync_file) {
			ret = -EIO;
		} else {
			reply->out_fence_fd = release_fence_fd;
			if (copy_to_user((void __user *)arg, reply,
					 sizeof(*reply))) {
				rk_rga_job_abort_fd(job, release_sync_file);
				ret = -EFAULT;
			} else {
				rk_rga_job_install_fd(job, release_sync_file);
			}
		}
	}
	rk_rga_job_put(job);
	kfree(acquire_fds);
	kfree(reply);

	return ret;
}

static long rk_rga_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct rk_rga_session *session = file->private_data;

	if (!session)
		return -EINVAL;

	atomic_inc(&session->rga->ioctl_count);

	switch (cmd) {
	case RGA_BLIT_SYNC:
	case RGA_BLIT_ASYNC:
		return rk_rga_ioctl_blit(arg, session, cmd);
	case RGA_CACHE_FLUSH:
	case RGA_FLUSH:
	case RGA2_FLUSH:
	case RGA_GET_RESULT:
	case RGA2_GET_RESULT:
		return 0;
	case RGA_GET_VERSION:
		rk_rga_refresh_hw_versions(session->rga);
		return rk_rga_ioctl_get_version(session->rga, arg);
	case RGA2_GET_VERSION:
		rk_rga_refresh_hw_versions(session->rga);
		return rk_rga_ioctl_get_rga2_version(session->rga, arg);
	case RGA_IOC_GET_HW_VERSION:
		rk_rga_refresh_hw_versions(session->rga);
		return rk_rga_ioctl_get_hw_versions(session->rga, arg);
	case RGA_IOC_GET_DRVIER_VERSION:
		return rk_rga_ioctl_get_driver_version(arg);
	case RGA_IOC_IMPORT_BUFFER:
		return rk_rga_ioctl_import_buffer(arg, session);
	case RGA_IOC_RELEASE_BUFFER:
		return rk_rga_ioctl_release_buffer(arg, session);
	case RGA_IOC_REQUEST_CREATE:
		return rk_rga_ioctl_request_create(arg, session);
	case RGA_IOC_REQUEST_SUBMIT:
		return rk_rga_ioctl_request_submit(arg, session, true);
	case RGA_IOC_REQUEST_CONFIG:
		return rk_rga_ioctl_request_submit(arg, session, false);
	case RGA_IOC_REQUEST_CANCEL:
		return rk_rga_ioctl_request_cancel(arg, session);
	case RGA_IMPORT_DMA:
	case RGA_RELEASE_DMA:
	default:
		return -EINVAL;
	}
}

static const struct rk_rga_hw_match rk_rga2_match = {
	.type = RK_RGA_HW_RGA2,
	.name = "rga2",
	.version_major = 3,
	.version_minor = 2,
	.version_revision = 0x63318,
	.min_reg_size = RK_RGA2_MIN_REG_SIZE,
	.quirks = RK_RGA_QUIRK_RGA2_DISABLE_AUTO_RST,
};

static const struct rk_rga_hw_match rk_rga3_match = {
	.type = RK_RGA_HW_RGA3,
	.name = "rga3",
	.version_major = 3,
	.version_minor = 0,
	.version_revision = 0x76831,
	.min_reg_size = RK_RGA3_MIN_REG_SIZE,
	.quirks = RK_RGA_QUIRK_RGA3_LOGIC_CLK_ON |
		  RK_RGA_QUIRK_SHARED_IOMMU_IRQ,
};

static const struct of_device_id rk_rga_of_match[] = {
	{ .compatible = "rockchip,rga2", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rga2_core0", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rk3588-rga", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rk3288-rga", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rga3", .data = &rk_rga3_match },
	{ .compatible = "rockchip,rga3_core0", .data = &rk_rga3_match },
	{ .compatible = "rockchip,rga3_core1", .data = &rk_rga3_match },
	{ .compatible = "rockchip,rk3588-rga3", .data = &rk_rga3_match },
	{ }
};
MODULE_DEVICE_TABLE(of, rk_rga_of_match);

static int rk_rga_hw_detect_version(struct rk_rga_hw *hw, u32 *raw_version)
{
	int ret;

	ret = rk_rga_hw_power_on_internal(hw, false);
	if (ret)
		return ret;

	*raw_version = rk_rga_read(hw,
				   hw->type == RK_RGA_HW_RGA3 ?
				   RK_RGA3_VERSION_NUM : RK_RGA2_VERSION_NUM);
	rk_rga_hw_power_off(hw);

	return rk_rga_validate_hw_version(hw->match, *raw_version,
					  &hw->version);
}

static int rk_rga_hw_probe(struct platform_device *pdev)
{
	const struct rk_rga_hw_match *match;
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct rk_rga_hw *hw;
	u32 raw_version = 0;
	unsigned long irq_flags;
	int irq;
	int ret;

	match = of_device_get_match_data(dev);
	if (!match)
		return -EINVAL;

	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	ret = rk_rga_validate_mmio_size(match->min_reg_size,
					res ? resource_size(res) : 0);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%s register window is missing or too small\n",
				     match->name);

	hw->regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(hw->regs))
		return PTR_ERR(hw->regs);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	hw->irq = irq;

	ret = rk_rga_validate_clock_count(devm_clk_bulk_get_all(dev,
								&hw->clks));
	if (ret < 0)
		return ret;
	hw->num_clks = ret;

	hw->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(hw->resets))
		return PTR_ERR(hw->resets);

	hw->dev = dev;
	hw->rga = &rk_rga;
	hw->type = match->type;
	hw->match = match;
	ret = rk_rga_hw_reset_controls(hw);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to reset %s hardware\n",
				     match->name);

	ret = dma_set_mask(dev, hw->type == RK_RGA_HW_RGA3 ?
			   DMA_BIT_MASK(40) : DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/*
	 * RGA2's internal MMU consumes page-granular entries. Preserve a
	 * USERPTR segment's page offset when SWIOTLB bounces it, so adjacent
	 * source pages still end and begin on RGA2 page-table boundaries.
	 */
	if (hw->type == RK_RGA_HW_RGA2)
		dma_set_min_align_mask(dev,
				       rk_rga_hw_min_dma_align_mask(hw->type));

	if (hw->type == RK_RGA_HW_RGA2) {
		size_t sink_size = RK_RGA2_MMU_SINK_PAGES * PAGE_SIZE;

		hw->rga2_mmu_sink = dmam_alloc_coherent(dev, sink_size,
							&hw->rga2_mmu_sink_dma,
							GFP_KERNEL);
		if (!hw->rga2_mmu_sink)
			return -ENOMEM;
		if (upper_32_bits(hw->rga2_mmu_sink_dma + sink_size - 1))
			return dev_err_probe(dev, -EOVERFLOW,
					     "RGA2 MMU sink above 4 GiB\n");
		memset(hw->rga2_mmu_sink, RK_RGA2_MMU_SINK_POISON, sink_size);
	}

	/*
	 * Contiguous dma-buf imports routinely exceed the 64 KiB default
	 * segment size; leaving it in place makes dma_map_sgtable() refuse to
	 * merge a multi-entry table into the single IOVA span the import path
	 * requires (and trips DMA-debug on any single span above 64 KiB).
	 * Advertise a 4 GiB segment ceiling instead.
	 */
	dma_set_max_seg_size(dev, DMA_BIT_MASK(32));

	if (hw->type == RK_RGA_HW_RGA3)
		rk_rga_set_iommu_dma_limit(dev);

	refcount_set(&hw->refs, 1);
	atomic_set(&hw->irq_disable_depth, 0);
	init_waitqueue_head(&hw->idle);
	spin_lock_init(&hw->job_lock);
	mutex_init(&hw->run_lock);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_rga_hw_timeout_work);
	INIT_WORK(&hw->iommu_fault_work, rk_rga_hw_iommu_fault_work);
	INIT_LIST_HEAD(&hw->iommu_fault_events);
	INIT_LIST_HEAD(&hw->fault_node);
	INIT_LIST_HEAD(&hw->job_queue);
	platform_set_drvdata(pdev, hw);

	hw->iommu_node = of_parse_phandle(dev->of_node, "iommus", 0);
	if (hw->iommu_node) {
		ret = devm_add_action_or_reset(dev, rk_rga_of_node_put,
					       hw->iommu_node);
		if (ret)
			return ret;
	}
	/*
	 * RK3588 RGA3 shares its level IRQ with the external IOMMU. The hard
	 * handler clears RGA status before waking the completion thread, so
	 * masking the entire shared line until that thread exits is unnecessary
	 * and conflicts with rockchip-iommu's non-oneshot IRQ registration.
	 */
	irq_flags = rk_rga_irq_flags(match->quirks);

	ret = devm_request_threaded_irq(dev, hw->irq, rk_rga_irq_handler,
					rk_rga_irq_thread, irq_flags,
					dev_name(dev), hw);
	if (ret)
		return ret;
	hw->irq_registered = true;

	pm_runtime_enable(dev);
	ret = rk_rga_hw_detect_version(hw, &raw_version);
	if (ret) {
		pm_runtime_disable(dev);
		if (ret == -ENODEV)
			return dev_err_probe(dev, ret,
				"unsupported %s hardware version %#010x (%s)\n",
				match->name, raw_version,
				(char *)hw->version.str);
		return dev_err_probe(dev, ret,
				     "failed to read %s hardware version\n",
				     match->name);
	}

	ret = rk_rga_iommu_register_fault_handler(hw);
	if (ret) {
		pm_runtime_disable(dev);
		return ret;
	}

	mutex_lock(&hw->rga->hw_lock);
	hw->core_mask =
		rk_rga_find_free_core_mask(&hw->rga->hw_list, hw->type);
	if (!hw->core_mask) {
		mutex_unlock(&hw->rga->hw_lock);
		ret = -ENOSPC;
		goto err_unregister_fault_handler;
	}
	hw->index = __ffs(hw->core_mask);
	list_add_tail(&hw->node, &hw->rga->hw_list);
	rk_rga_refresh_hw_versions_locked(hw->rga);
	mutex_unlock(&hw->rga->hw_lock);

	dev_info(dev,
		 "registered %s %s core %d mask %#x irq %d clocks %d\n",
		 match->name, (char *)hw->version.str, hw->index,
		 hw->core_mask, hw->irq, hw->num_clks);

	return 0;

err_unregister_fault_handler:
	while (rk_rga_iommu_unregister_fault_handler(hw))
		msleep(1000);
	cancel_work_sync(&hw->iommu_fault_work);
	pm_runtime_disable(dev);

	return dev_err_probe(dev, ret, "no free public core slot\n");
}

static void rk_rga_hw_remove(struct platform_device *pdev)
{
	struct rk_rga_hw *hw = platform_get_drvdata(pdev);
	unsigned long flags;
	unsigned int stop_attempt = 0;
	int stop_ret;

	mutex_lock(&hw->rga->hw_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	hw->removing = true;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	list_del_init(&hw->node);
	rk_rga_refresh_hw_versions_locked(hw->rga);
	mutex_unlock(&hw->rga->hw_lock);

	rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -ENODEV);
	do {
		stop_ret = rk_rga_hw_abort_jobs(hw, -ENODEV);
		if (stop_ret) {
			if (!(stop_attempt++ % 10))
				dev_crit(hw->dev,
					 "unbind retrying: active DMA is not yet stopped or isolated: %d\n",
					 stop_ret);
			msleep(1000);
		}
	} while (stop_ret);
	while ((stop_ret = rk_rga_iommu_unregister_fault_handler(hw))) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "unbind retrying until IOMMU callback ownership is released: %d\n",
				 stop_ret);
		msleep(1000);
	}
	cancel_work_sync(&hw->iommu_fault_work);
	wait_event(hw->idle, rk_rga_hw_unreferenced(hw));
	/* The fail-fast handler makes balancing safe before devres frees the IRQ. */
	rk_rga_hw_restore_irq_depth(hw);
	devm_free_irq(&pdev->dev, hw->irq, hw);
	hw->irq_registered = false;
	pm_runtime_disable(&pdev->dev);
}

static bool rk_rga_hw_suspend_busy(struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool busy;

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	busy = rk_rga_hw_active_job_locked(hw) || hw->queued_jobs ||
	       hw->regs_live_count;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);

	return busy;
}

static int rk_rga_hw_suspend(struct device *dev)
{
	struct rk_rga_hw *hw = dev_get_drvdata(dev);
	int ret;

	if (!hw)
		return 0;

	/*
	 * Close the dispatch gate before proving the core idle.  Work that
	 * becomes runnable from here on parks on the queue: it either turns
	 * a busy check below into -EBUSY or waits for resume.
	 */
	WRITE_ONCE(hw->suspended, true);
	if (rk_rga_hw_suspend_busy(hw)) {
		ret = -EBUSY;
		goto restore_admission;
	}

	rk_rga_hw_cancel_timeout_sync(hw);
	flush_work(&hw->iommu_fault_work);
	if (hw->iommu_fault_handler_registered) {
		ret = rockchip_iommu_sync_fault_handler(hw->dev);
		if (ret)
			goto restore_admission;
		flush_work(&hw->iommu_fault_work);
	}
	/* A callback already in flight may have published work after snapshot 1. */
	if (rk_rga_hw_suspend_busy(hw)) {
		ret = -EBUSY;
		goto restore_admission;
	}

	ret = rk_rga_iommu_unregister_fault_handler(hw);
	if (ret) {
		rk_rga_hw_mark_recovery_failed(hw, ret);
		goto restore_admission;
	}
	hw->suspend_fault_handler_unregistered = true;
	hw->suspend_irq_disabled = rk_rga_hw_disable_irq(hw);
	ret = pm_runtime_force_suspend(dev);
	if (ret) {
		int register_ret;

		rk_rga_hw_enable_irq(hw, hw->suspend_irq_disabled);
		hw->suspend_irq_disabled = false;
		register_ret = rk_rga_iommu_register_fault_handler(hw);
		if (!register_ret)
			hw->suspend_fault_handler_unregistered = false;
		else
			rk_rga_hw_mark_recovery_failed(hw, register_ret);
		goto restore_admission;
	}

	return 0;

restore_admission:
	WRITE_ONCE(hw->suspended, false);
	/* Starts parked work; a core quarantined above fails it instead. */
	rk_rga_hw_dispatch(hw);
	return ret;
}

static int rk_rga_hw_resume(struct device *dev)
{
	struct rk_rga_hw *hw = dev_get_drvdata(dev);
	unsigned long flags;
	int ret;

	if (!hw)
		return 0;

	ret = pm_runtime_force_resume(dev);
	if (ret) {
		rk_rga_hw_fail_resume(hw);
		return ret;
	}
	if (hw->suspend_fault_handler_unregistered) {
		ret = rk_rga_iommu_register_fault_handler(hw);
		if (ret) {
			rk_rga_hw_mark_recovery_failed(hw, ret);
			rk_rga_hw_fail_resume(hw);
			return ret;
		}
		hw->suspend_fault_handler_unregistered = false;
	}
	rk_rga_hw_enable_irq(hw, hw->suspend_irq_disabled);
	hw->suspend_irq_disabled = false;
	spin_lock_irqsave(&hw->job_lock, flags);
	hw->resume_failed = false;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	WRITE_ONCE(hw->suspended, false);
	/* Starts the work that parked while the core slept. */
	rk_rga_hw_dispatch(hw);

	return 0;
}

static void rk_rga_hw_shutdown(struct platform_device *pdev)
{
	struct rk_rga_hw *hw = platform_get_drvdata(pdev);
	unsigned long flags;
	unsigned int stop_attempt = 0;
	int ret;

	if (!hw)
		return;

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->removing = true;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -ESHUTDOWN);

	do {
		ret = rk_rga_hw_abort_jobs(hw, -ESHUTDOWN);
		if (ret) {
			if (!(stop_attempt++ % 10))
				dev_crit(hw->dev,
					 "shutdown retrying until active DMA is stopped or isolated: %d\n",
					 ret);
			msleep(1000);
		}
	} while (ret);

	rk_rga_hw_disable_irq(hw);
	while ((ret = rk_rga_iommu_unregister_fault_handler(hw))) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "shutdown retrying until IOMMU callback ownership is released: %d\n",
				 ret);
		msleep(1000);
	}
	cancel_work_sync(&hw->iommu_fault_work);
}

static DEFINE_SIMPLE_DEV_PM_OPS(rk_rga_hw_pm_ops,
				rk_rga_hw_suspend, rk_rga_hw_resume);

static struct platform_driver rk_rga_platform_driver = {
	.probe = rk_rga_hw_probe,
	.remove = rk_rga_hw_remove,
	.shutdown = rk_rga_hw_shutdown,
	.driver = {
		.name = "rockchip-rga-rewrite",
		.of_match_table = rk_rga_of_match,
		.pm = pm_ptr(&rk_rga_hw_pm_ops),
	},
};

static int rk_rga_open(struct inode *inode, struct file *file)
{
	struct rk_rga_session *session;

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session)
		return -ENOMEM;

	rk_rga_session_init(session, &rk_rga);
	rk_rga_session_link(session);
	file->private_data = session;

	return nonseekable_open(inode, file);
}

static bool rk_rga_session_jobs_empty(struct rk_rga_session *session)
{
	unsigned long flags;
	bool empty;

	spin_lock_irqsave(&session->job_lock, flags);
	empty = list_empty(&session->jobs);
	spin_unlock_irqrestore(&session->job_lock, flags);

	return empty;
}

static int rk_rga_release(struct inode *inode, struct file *file)
{
	struct rk_rga_session *session = file->private_data;
	struct rk_rga_import *import;
	struct rk_rga_request *request;
	int id;

	if (!session)
		return 0;

	rk_rga_session_unlink(session);
	rk_rga_session_mark_closing(session);
	wait_event(session->job_wait,
		   rk_rga_session_dispatches_idle(session));

	rk_rga_session_abort_pending_acquire_jobs(session, -EFAULT);
	rk_rga_session_abort_hw_jobs(session, -EFAULT);
	wait_event(session->job_wait, rk_rga_session_jobs_empty(session));

	idr_for_each_entry(&session->imports, import, id)
		rk_rga_import_put(import);
	idr_for_each_entry(&session->requests, request, id)
		rk_rga_request_free(request);
	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
	kfree(session);
	file->private_data = NULL;

	return 0;
}

static const struct file_operations rk_rga_fops = {
	.owner		= THIS_MODULE,
	.open		= rk_rga_open,
	.release	= rk_rga_release,
	.unlocked_ioctl	= rk_rga_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= rk_rga_ioctl,
#endif
	.llseek		= noop_llseek,
};

static void
rk_rga_debugfs_create_core_counts(const char *prefix,
				  atomic_t counters[RK_RGA_CORE_COUNTER_COUNT])
{
	static const char * const core_names[RK_RGA_CORE_COUNTER_COUNT] = {
		"rga3_core0",
		"rga3_core1",
		"rga2_core0",
		"rga2_core1",
	};
	char name[48];

	for (u32 i = 0; i < ARRAY_SIZE(core_names); i++) {
		snprintf(name, sizeof(name), "%s_%s_count", prefix,
			 core_names[i]);
		debugfs_create_atomic_t(name, 0444, rk_rga.debugfs_root,
					&counters[i]);
	}
}

static void
rk_rga_debugfs_create_core_times(const char *prefix,
				 atomic64_t counters[RK_RGA_CORE_COUNTER_COUNT])
{
	static const char * const core_names[RK_RGA_CORE_COUNTER_COUNT] = {
		"rga3_core0",
		"rga3_core1",
		"rga2_core0",
		"rga2_core1",
	};
	char name[48];

	for (u32 i = 0; i < ARRAY_SIZE(core_names); i++) {
		snprintf(name, sizeof(name), "%s_%s", prefix,
			 core_names[i]);
		rk_rga_debugfs_create_atomic64(name, &counters[i]);
	}
}

static int rk_rga_debug_events_show(struct seq_file *sf, void *unused)
{
	struct rk_rga_service *rga = sf->private;
	struct rk_rga_debug_event *snapshot;
	unsigned long flags;
	u32 count;
	u32 head;
	u32 i;

	if (!rga->debug_events)
		return 0;

	/*
	 * Copy under the lock and format outside it: the ring is written from
	 * hard-IRQ context, and seq_printf() into a userspace-sized buffer is
	 * not something to do with a raw spinlock held.
	 */
	snapshot = kcalloc(RK_RGA_DEBUG_EVENT_COUNT, sizeof(*snapshot),
			   GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;

	raw_spin_lock_irqsave(&rga->debug_lock, flags);
	count = rga->debug_event_count;
	head = rga->debug_event_head;
	memcpy(snapshot, rga->debug_events,
	       RK_RGA_DEBUG_EVENT_COUNT * sizeof(*snapshot));
	raw_spin_unlock_irqrestore(&rga->debug_lock, flags);

	seq_puts(sf,
		 "seq\ttime_ns\tevent\tresult\trga3\trga2\ttask\trender\tjob\tsession\thw\n");
	for (i = 0; i < count; i++) {
		u32 idx = (head + RK_RGA_DEBUG_EVENT_COUNT - count + i) %
			  RK_RGA_DEBUG_EVENT_COUNT;
		struct rk_rga_debug_event *e = &snapshot[idx];

		seq_printf(sf,
			   "%llu\t%llu\t%s\t%d\t%d\t%d\t%u\t%u\t%p\t%p\t%s\n",
			   e->seq, e->timestamp_ns,
			   rk_rga_debug_event_name(e->type), e->result,
			   e->rga3_result, e->rga2_result, e->task_index,
			   e->render_mode, e->job, e->session,
			   e->hw_name[0] ? e->hw_name : "-");
	}
	kfree(snapshot);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(rk_rga_debug_events);

static void rk_rga_debugfs_create_route_b(void)
{
	struct dentry *dir;

	dir = debugfs_create_dir("route_b", rk_rga.debugfs_root);
	debugfs_create_atomic_t("attempt", 0444, dir,
				&rk_rga.route_b_attempt_count);
	debugfs_create_atomic_t("ok", 0444, dir, &rk_rga.route_b_ok_count);
	debugfs_create_atomic_t("active", 0444, dir,
				&rk_rga.route_b_active_count);
	debugfs_create_bool("force_remap", 0600, dir, &rk_rga.route_b_force_remap);
}

static int rk_rga_runtime_register(void)
{
	int ret;

	rk_rga_service_state_init(&rk_rga);

	/*
	 * Allocated before the platform driver so a core probing immediately
	 * can already record. A failure here is not fatal: rk_rga_debug_record()
	 * tolerates a NULL ring and the driver simply runs without rejection
	 * diagnostics.
	 */
	rk_rga.debug_events = kcalloc(RK_RGA_DEBUG_EVENT_COUNT,
				      sizeof(*rk_rga.debug_events), GFP_KERNEL);

	ret = platform_driver_register(&rk_rga_platform_driver);
	if (ret) {
		kfree(rk_rga.debug_events);
		rk_rga.debug_events = NULL;
		return ret;
	}

	rk_rga.miscdev.minor = MISC_DYNAMIC_MINOR;
	rk_rga.miscdev.name = "rga";
	rk_rga.miscdev.fops = &rk_rga_fops;

	ret = misc_register(&rk_rga.miscdev);
	if (ret)
		goto err_unregister_platform;

	rk_rga.debugfs_root = debugfs_create_dir("rk_rga_rewrite", NULL);
	debugfs_create_file("events", 0444, rk_rga.debugfs_root, &rk_rga,
			    &rk_rga_debug_events_fops);
	debugfs_create_u32("trace_mask", 0644, rk_rga.debugfs_root,
			   &rk_rga.debug_trace_mask);
	debugfs_create_u32("hw_count", 0444, rk_rga.debugfs_root,
			   &rk_rga.hw_count);
	debugfs_create_atomic_t("ioctl_count", 0444, rk_rga.debugfs_root,
				&rk_rga.ioctl_count);
	debugfs_create_atomic_t("import_count", 0444, rk_rga.debugfs_root,
				&rk_rga.import_count);
	debugfs_create_atomic_t("prepared_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.prepared_job_count);
	debugfs_create_atomic_t("release_fence_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.release_fence_count);
	debugfs_create_atomic_t("completed_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.completed_job_count);
	debugfs_create_atomic_t("scheduled_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.scheduled_job_count);
	rk_rga_debugfs_create_core_counts("scheduled",
					  rk_rga.scheduled_core_count);
	debugfs_create_atomic_t("dispatched_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.dispatched_job_count);
	rk_rga_debugfs_create_core_counts("dispatched",
					  rk_rga.dispatched_core_count);
	debugfs_create_atomic_t("started_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.started_job_count);
	rk_rga_debugfs_create_core_counts("started",
					  rk_rga.started_core_count);
	rk_rga_debugfs_create_atomic64("hw_total_ns", &rk_rga.hw_total_ns);
	rk_rga_debugfs_create_atomic64("hw_max_ns", &rk_rga.hw_max_ns);
	rk_rga_debugfs_create_core_times("hw_total_ns",
					 rk_rga.hw_total_core_ns);
	rk_rga_debugfs_create_core_times("hw_max_ns",
					 rk_rga.hw_max_core_ns);
	debugfs_create_atomic_t("cmd_alloc_count", 0444, rk_rga.debugfs_root,
				&rk_rga.cmd_alloc_count);
	debugfs_create_atomic_t("power_cycle_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.power_cycle_count);
	debugfs_create_atomic_t("irq_count", 0444, rk_rga.debugfs_root,
				&rk_rga.irq_count);
	debugfs_create_atomic_t("irq_thread_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.irq_thread_count);
	debugfs_create_atomic_t("irq_error_count", 0444, rk_rga.debugfs_root,
				&rk_rga.irq_error_count);
	debugfs_create_atomic_t("irq_spurious_count", 0444, rk_rga.debugfs_root,
				&rk_rga.irq_spurious_count);
	debugfs_create_atomic_t("misaligned_base_reject_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.misaligned_base_reject_count);
	debugfs_create_atomic_t("rga2_mmu_sink_hit_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_mmu_sink_hit_count);
	debugfs_create_atomic_t("rga2_config_error_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_config_error_count);
	debugfs_create_atomic_t("rga2_last_config_intr", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_last_config_intr);
	debugfs_create_atomic_t("rga2_last_parse_status", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_last_parse_status);
	debugfs_create_atomic_t("timeout_count", 0444, rk_rga.debugfs_root,
				&rk_rga.timeout_count);
	debugfs_create_atomic_t("iommu_fault_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.iommu_fault_count);
	debugfs_create_atomic_t("iommu_refresh_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.iommu_refresh_count);
	debugfs_create_atomic_t("recovery_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.recovery_failure_count);
	rk_rga_debugfs_create_route_b();
	debugfs_create_atomic_t("dmabuf_rga2_map_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.dmabuf_rga2_map_failure_count);
	debugfs_create_atomic_t("dmabuf_rga2_reroute_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.dmabuf_rga2_reroute_count);
	debugfs_create_atomic_t("userptr_rga2_map_attempt_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_map_attempt_count);
	debugfs_create_atomic_t("userptr_rga2_map_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_map_failure_count);
	debugfs_create_atomic_t("userptr_rga2_mmu_mapping_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_mmu_mapping_count);
	debugfs_create_atomic_t("userptr_rga2_mmu_prepare_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_mmu_prepare_failure_count);
	debugfs_create_atomic_t("shadow_head_active_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.shadow_head_active_count);
	debugfs_create_atomic_t("shadow_tail_active_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.shadow_tail_active_count);
	debugfs_create_atomic_t("shadow_setup_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.shadow_setup_failure_count);
	rk_rga_debugfs_create_atomic64("shadow_copy_to_bytes",
				       &rk_rga.shadow_copy_to_bytes);
	rk_rga_debugfs_create_atomic64("shadow_copy_from_bytes",
				       &rk_rga.shadow_copy_from_bytes);
	debugfs_create_atomic_t("unsupported_count", 0444, rk_rga.debugfs_root,
				&rk_rga.unsupported_count);

	pr_info("registered /dev/rga (%s), hw_count=%u\n",
		RK_RGA_REWRITE_VERSION, rk_rga.hw_versions.size);

	rk_rga_runtime_registered = true;
	return 0;

err_unregister_platform:
	platform_driver_unregister(&rk_rga_platform_driver);
	kfree(rk_rga.debug_events);
	rk_rga.debug_events = NULL;
	return ret;
}

static void rk_rga_runtime_unregister(void)
{
	if (!rk_rga_runtime_registered)
		return;

	rk_rga_runtime_registered = false;
	debugfs_remove_recursive(rk_rga.debugfs_root);
	misc_deregister(&rk_rga.miscdev);
	platform_driver_unregister(&rk_rga_platform_driver);
	/* After the driver is gone nothing can reach the ring. */
	kfree(rk_rga.debug_events);
	rk_rga.debug_events = NULL;
}

static int __init rk_rga_init(void)
{
	return rk_rga_runtime_register();
}

static void __exit rk_rga_exit(void)
{
	rk_rga_runtime_unregister();
}

module_init(rk_rga_init);
module_exit(rk_rga_exit);

MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Minimal Rockchip RGA compatibility rewrite");
MODULE_AUTHOR("Yi Ding <yi.s.ding@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION(RK_RGA_REWRITE_VERSION);
