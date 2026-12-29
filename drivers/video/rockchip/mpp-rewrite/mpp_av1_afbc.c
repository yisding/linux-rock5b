// SPDX-License-Identifier: GPL-2.0-only
/*
 * AV1's AFBC output block: deriving its setup, programming and acknowledging it.
 *
 * Locking: irq.aux_lock (raw) covers its status register and observation state.
 * Does not: start the decoder.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_av1_afbc.h"
#include "mpp_av1_regs.h"
#include "mpp_debug.h"
#include "mpp_image.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_run.h"

int rk_mpp_av1_required_word(
	const struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	u32 index, u32 *value)
{
	const u32 *word;
	int ret;

	if (IS_ERR_OR_NULL(image))
		return image ? PTR_ERR(image) : -EINVAL;
	ret = rk_mpp_reg_image_word(job, image, index, &word);
	if (ret)
		return ret;
	if (!word)
		return -EINVAL;

	*value = *word;
	return 0;
}

VISIBLE_IF_KUNIT int
rk_mpp_av1_afbc_required_span(u32 width, u32 height, u32 bits_per_pixel,
			      u64 header_size, u64 *required_span)
{
	u64 payload_block_size;
	u64 grid_header_size;
	u64 payload_size;
	u64 block_count;
	u64 pixels;

	if (!width || !height || !bits_per_pixel || !required_span)
		return -EINVAL;

	width = ALIGN(width, 16);
	height = ALIGN(height, 16);
	if (check_mul_overflow((u64)width, (u64)height, &pixels))
		return -EOVERFLOW;
	block_count = div_u64(pixels, RK_MPP_AV1_AFBC_BLOCK_PIXELS);

	/*
	 * The caller's header_size follows the BSP formula, which uses the
	 * unaligned width and (height + 28) where the payload model below uses
	 * the 16-aligned block grid. The two disagree whenever
	 * vir_top + vir_bottom exceeds 28 or the padded width is not
	 * 16-aligned, and they disagree in the unsafe direction: 3840x2160
	 * with vir_left 1 and vir_top = vir_bottom = 15 gives 525,248 against
	 * a grid header of 528,352, so the payload would be placed 3 KB inside
	 * a region the extent check believed it had covered.
	 *
	 * Which model the silicon follows is a hardware question that source
	 * reading cannot settle -- two reviewers reached opposite conclusions.
	 * Size the check by whichever is larger, which can only reject buffers
	 * a smaller estimate would have accepted, and note once when they
	 * differ so a board run says which one is right. The note is not a
	 * WARN: this runs under the validation ioctl, so userspace geometry
	 * alone reaches it. The value programmed to hardware is unaffected:
	 * this only widens the extent demanded of the imported buffer.
	 */
	grid_header_size = ALIGN(div_u64(pixels, 16),
				 RK_MPP_AV1_AFBC_HEADER_ALIGN);
	if (grid_header_size > header_size) {
		pr_info_once(KBUILD_MODNAME ": AV1 AFBC header models disagree (bsp=%llu grid=%llu for %ux%u); using the larger\n",
			     header_size, grid_header_size, width, height);
		header_size = grid_header_size;
	}
	payload_block_size =
		ALIGN((u64)bits_per_pixel * RK_MPP_AV1_AFBC_BLOCK_PIXELS / 8,
		      RK_MPP_AV1_AFBC_PAYLOAD_ALIGN);
	if (check_mul_overflow(block_count, payload_block_size,
			       &payload_size) ||
	    check_add_overflow(header_size, payload_size, required_span))
		return -EOVERFLOW;

	return 0;
}

/*
 * Work out what the compressor needs to know about the picture of @job, and check
 * that its buffer is large enough.  Return: 0, or why the job must be refused
 */
int rk_mpp_av1_build_afbc_config(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_av1_afbc_config *config = &job->av1.afbc;
	const struct rk_mpp_reg_binding *binding = NULL;
	dma_addr_t header_iova;
	dma_addr_t payload_iova;
	u64 header_size;
	u64 pixels;
	u64 required_span;
	u32 bits_per_pixel;
	u32 dimensions;
	u32 bit_depth;
	u32 pp_config;
	u32 padding;
	u32 output;
	u32 width;
	u32 height;
	u32 padded_width;
	u32 padded_height;
	u32 payload_offset;
	u32 stride;
	const u32 *word;
	int ret;

	memset(config, 0, sizeof(*config));
	ret = rk_mpp_reg_image_word(job, image, RK_MPP_AV1_PP_CONFIG_WORD,
				    &word);
	if (ret)
		return ret;
	if (!word)
		return 0;
	pp_config = *word;
	if ((pp_config & RK_MPP_AV1_PP_TILE_MASK) !=
	    RK_MPP_AV1_PP_TILE_16X16)
		return 0;

	ret = rk_mpp_av1_required_word(job, image,
				       RK_MPP_AV1_DIMENSIONS_WORD,
				       &dimensions);
	if (ret)
		return ret;
	ret = rk_mpp_av1_required_word(job, image,
				       RK_MPP_AV1_BIT_DEPTH_WORD,
				       &bit_depth);
	if (ret)
		return ret;
	ret = rk_mpp_av1_required_word(job, image, RK_MPP_AV1_PADDING_WORD,
				       &padding);
	if (ret)
		return ret;
	ret = rk_mpp_av1_required_word(job, image,
				       RK_MPP_AV1_AFBC_OUTPUT_WORD,
				       &output);
	if (ret)
		return ret;

	width = (dimensions >> 19) * 8;
	height = ((dimensions >> 6) & 0x1fff) * 8;
	if (!width || !height)
		return -EINVAL;
	if (check_add_overflow(width, (padding >> 20) & 0xf,
			       &padded_width) ||
	    check_add_overflow(padded_width, (padding >> 28) & 0xf,
			       &padded_width) ||
	    check_add_overflow(height, (padding >> 16) & 0xf,
			       &padded_height) ||
	    check_add_overflow(padded_height, (padding >> 24) & 0xf,
			       &padded_height))
		return -EOVERFLOW;
	if (padded_width > GENMASK(14, 0) ||
	    padded_height > GENMASK(16, 0))
		return -ERANGE;

	if ((((bit_depth >> 6) & 0x3) + 8) == 8 &&
	    (((bit_depth >> 4) & 0x3) + 8) == 8) {
		config->format = 9;
		stride = padded_width;
		bits_per_pixel = RK_MPP_AV1_AFBC_8BIT_BPP;
	} else {
		config->format = 3;
		if (check_mul_overflow(padded_width, 2U, &stride))
			return -EOVERFLOW;
		bits_per_pixel = RK_MPP_AV1_AFBC_10BIT_BPP;
	}

	if (check_add_overflow(height, 28U, &height))
		return -EOVERFLOW;
	pixels = (u64)padded_width * height;
	/* Preserve the BSP's integer division before the 64-byte alignment. */
	header_size = div_u64(pixels, 16);
	header_size = ALIGN(header_size, RK_MPP_AV1_AFBC_HEADER_ALIGN);
	if (header_size > U32_MAX)
		return -EOVERFLOW;

	for (u32 i = 0; i < image->binding_count; i++) {
		if (image->bindings[i].index == RK_MPP_AV1_AFBC_OUTPUT_WORD) {
			binding = &image->bindings[i];
			break;
		}
	}
	if (!binding || !binding->import)
		return -ERANGE;
	ret = rk_mpp_import_iova_at_offset(binding->import, binding->offset,
					   &header_iova);
	if (ret)
		return ret;
	if (output != lower_32_bits(header_iova))
		return -EINVAL;
	ret = rk_mpp_av1_afbc_required_span(padded_width, padded_height,
					    bits_per_pixel, header_size,
					    &required_span);
	if (ret)
		return ret;
	if (!binding->import->dmabuf ||
	    binding->offset > binding->import->dmabuf->size ||
	    required_span >
	    binding->import->dmabuf->size - binding->offset)
		return -ERANGE;
	if (check_add_overflow(binding->offset, (u32)header_size,
			       &payload_offset))
		return -EOVERFLOW;
	ret = rk_mpp_import_iova_at_offset(binding->import, payload_offset,
					   &payload_iova);
	if (ret)
		return ret;

	config->header_base = output;
	config->payload_base = lower_32_bits(payload_iova);
	config->input_base = output;
	config->input_stride = stride;
	config->input_size = (padded_height << 15) | padded_width;
	config->enabled = true;

	return 0;
}

bool
rk_mpp_av1_afbc_ack_locked(struct rk_mpp_hw *hw)
{
	void __iomem *afbc = hw->regs[2];
	struct rk_mpp_service *srv = hw->srv;
	atomic64_t *observed_max_ns;
	u32 control;
	u32 status;
	u64 status_delta;
	u64 status_ns;

	lockdep_assert_held(&hw->irq.aux_lock);
	status = readl(afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	if (!(status & BIT(0)))
		return false;

	control = readl(afbc + RK_MPP_AV1_AFBC_CONTROL);
	writel(control | BIT(0), afbc + RK_MPP_AV1_AFBC_CONTROL);
	readl(afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	if (hw->av1->armed_generation && hw->av1->start_ns) {
		if (hw->av1->status_generation !=
		    hw->av1->armed_generation) {
			status_ns = ktime_get_mono_fast_ns();
			hw->av1->status_generation =
				hw->av1->armed_generation;
			if (srv && hw->av1->vcd_irq_ns) {
				atomic_inc(&srv->counters.av1_afbc_after_vcd_count);
				observed_max_ns =
					&srv->counters.av1_vcd_to_afbc_observed_max_ns;
				if (status_ns > hw->av1->vcd_irq_ns) {
					status_delta =
						status_ns - hw->av1->vcd_irq_ns;
					rk_mpp_atomic64_max(observed_max_ns,
							    status_delta);
				}
			} else if (srv) {
				atomic_inc(&srv->counters.av1_afbc_before_vcd_count);
			}
		}
	} else if (srv) {
		atomic_inc(&srv->counters.av1_afbc_prestart_status_count);
	}

	return true;
}

bool rk_mpp_av1_afbc_ack(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	bool observed;

	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw);
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);

	return observed;
}

void rk_mpp_av1_quiesce_aux_irqs(struct rk_mpp_hw *hw)
{
	void __iomem *afbc = hw->regs[2];
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	bool observed;

	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	/*
	 * Stop the level source while clocks are still available.  The read
	 * flushes the mask before the acknowledge and before the generic path
	 * publishes irq.aux_active=false.
	 */
	writel(0, afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	readl(afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	rk_mpp_av1_afbc_ack_locked(hw);
	observed = hw->av1->armed_generation &&
		   hw->av1->status_generation ==
		   hw->av1->armed_generation;
	if (hw->av1->armed_generation) {
		if (observed)
			atomic_inc(&srv->counters.av1_afbc_observed_at_quiesce_count);
		else
			atomic_inc(&srv->counters.av1_afbc_not_observed_at_quiesce_count);
	}
	hw->av1->armed_generation = 0;
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
}

irqreturn_t rk_mpp_av1_afbc_irq(struct rk_mpp_hw *hw)
{
	bool handled;

	handled = READ_ONCE(hw->irq.aux_active) &&
		  rk_mpp_av1_afbc_ack(hw);
	if (handled) {
		atomic_inc(&hw->srv->counters.irq_count);
		atomic_inc(&hw->srv->counters.av1_afbc_irq_count);
		rk_mpp_debug_record_active(hw, RK_MPP_DEBUG_IRQ, 0,
					   BIT(0), 2);
	}

	/*
	 * The line is dedicated. A VCD-thread maintenance ACK can consume the
	 * level status after GIC latches it but before this handler runs.
	 */
	return IRQ_HANDLED;
}

void
rk_mpp_av1_program_afbc(struct rk_mpp_hw *hw,
			const struct rk_mpp_av1_afbc_config *config)
{
	void __iomem *afbc = hw->regs[2];
	unsigned long flags;
	u32 i;

	if (!config->enabled)
		return;

	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	writel_relaxed(RK_MPP_AV1_AFBC_CONTROL_STREAMS,
		       afbc + RK_MPP_AV1_AFBC_CONTROL);
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
	for (i = 0; i < 2; i++) {
		u32 offset = i * sizeof(u32);

		writel_relaxed(config->format,
			       afbc + RK_MPP_AV1_AFBC_FORMAT + offset);
		writel_relaxed(1, afbc +
			       RK_MPP_AV1_AFBC_COMPRESS_ENABLE + offset);
		writel_relaxed(config->header_base,
			       afbc + RK_MPP_AV1_AFBC_HEADER_BASE + offset);
		writel_relaxed(config->payload_base,
			       afbc + RK_MPP_AV1_AFBC_PAYLOAD_BASE + offset);
		writel_relaxed(config->input_size,
			       afbc + RK_MPP_AV1_AFBC_INPUT_SIZE + offset);
		writel_relaxed(config->input_base,
			       afbc + RK_MPP_AV1_AFBC_INPUT_BASE + offset);
		writel_relaxed(config->input_stride,
			       afbc + RK_MPP_AV1_AFBC_INPUT_STRIDE + offset);
	}

	/* Publish every AFBC parameter before pulsing the update latch. */
	wmb();
	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	writel(RK_MPP_AV1_AFBC_CONTROL_STREAMS |
	       RK_MPP_AV1_AFBC_CONTROL_UPDATE,
	       afbc + RK_MPP_AV1_AFBC_CONTROL);
	writel(RK_MPP_AV1_AFBC_CONTROL_STREAMS,
	       afbc + RK_MPP_AV1_AFBC_CONTROL);
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
}

void rk_mpp_av1_disarm_afbc(struct rk_mpp_hw *hw)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	hw->av1->armed_generation = 0;
	hw->av1->status_generation = 0;
	hw->av1->start_ns = 0;
	hw->av1->vcd_irq_ns = 0;
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
}

void rk_mpp_av1_observe_afbc_at_vcd(struct rk_mpp_hw *hw)
{
	const u64 generation = rk_mpp_hw_generation(hw);
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	bool done;

	/*
	 * ACK bit 0 is not documented as a final per-frame DMA fence and the
	 * BSP does not use it as one.  Record ordering evidence without
	 * promoting an ambiguous UPDATE/frame status into a completion proof.
	 */
	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	done = hw->av1->status_generation == generation;
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
	if (!done) {
		atomic_inc(&srv->counters.av1_afbc_not_observed_at_vcd_count);
		return;
	}

	atomic_inc(&srv->counters.av1_afbc_observed_at_vcd_count);
}
