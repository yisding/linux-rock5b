/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Contains the virtual decoder logic. The functions here control the
 * tracing/TPG on a per-frame basis
 */

#ifndef _VISL_DEC_H_
#define _VISL_DEC_H_

#include "linux/v4l2-controls.h"
#include "visl.h"

struct visl_fwht_run {
	const struct v4l2_ctrl_fwht_params *params;
};

struct visl_mpeg2_run {
	const struct v4l2_ctrl_mpeg2_picture *pic;
};

struct visl_vp8_run {
	const struct v4l2_ctrl_vp8_frame *frame;
};

struct visl_vp9_run {
	const struct v4l2_ctrl_vp9_frame *frame;
};

struct visl_h264_run {
	const struct v4l2_ctrl_h264_decode_params *dpram;
};

struct visl_hevc_run {
	const struct v4l2_ctrl_hevc_decode_params *dpram;
};

struct visl_av1_run {
	const struct v4l2_ctrl_av1_frame *frame;
};

struct visl_run {
	struct vb2_v4l2_buffer	*src;
	struct vb2_v4l2_buffer	*dst;

	union {
		struct visl_fwht_run	fwht;
		struct visl_mpeg2_run	mpeg2;
		struct visl_vp8_run	vp8;
		struct visl_vp9_run	vp9;
		struct visl_h264_run	h264;
		struct visl_hevc_run	hevc;
		struct visl_av1_run	av1;
	};
};

int visl_dec_start(struct visl_ctx *ctx);
int visl_dec_stop(struct visl_ctx *ctx);
int visl_job_ready(void *priv);
void visl_device_run(void *priv);

#endif /* _VISL_DEC_H_ */
