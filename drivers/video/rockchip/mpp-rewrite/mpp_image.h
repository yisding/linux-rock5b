/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_IMAGE_H__
#define __MPP_IMAGE_H__

#include "mpp.h"

#define RK_MPP_MAX_REG_IMAGE_BYTES	RK_MPP_MAX_JOB_PAYLOAD

/* A block of registers: its place in the offsets that userspace uses, its size. */
struct rk_mpp_reg_region_desc {
	u32 abi_offset;
	u32 size;
};

/* The blocks of registers that one kind of core has. */
struct rk_mpp_reg_layout {
	u32 region_count;
	struct rk_mpp_reg_region_desc regions[RK_MPP_MAX_REGIONS];
};

/* What userspace wants added to the address in register @index. */
struct rk_mpp_reg_offset {
	u32 index;
	u32 offset;
};

/* The address the kernel put in one register, and what keeps it valid. */
struct rk_mpp_reg_binding {
	u32 index;
	u32 offset;
	struct rk_mpp_import *import;	/* owned; NULL for the core's RCB memory */
	dma_addr_t iova;
};

/*
 * The values for one block.  @reg_bytes is what userspace needs, @reg_words what
 * is allocated; the words in between are zero.
 */
struct rk_mpp_reg_region {
	u32 *regs;
	u32 reg_words;
	u32 reg_bytes;
};

/**
 * struct rk_mpp_reg_image - every register value that a job wants written
 * @regions: the values, by block.  Block 0 also has the names @regs, @reg_words
 *	     and @reg_bytes: encoder and decoder have no other.
 * @regs: values of block 0
 * @reg_words: its allocated size
 * @reg_bytes: how much of it the job uses
 * @read_reqs: what userspace wants to read back
 * @read_req_count: how many
 * @offsets: offsets to add to addresses
 * @offset_count: how many
 * @bindings: the addresses that the kernel put in
 * @binding_count: how many
 * @binding_capacity: how many fit
 * @rcb_descs: row buffers that the job wants
 * @rcb_count: how many
 * @translated: every file descriptor has been replaced by an address
 * @fail_index: the register that made the job invalid, or -1.  The event of a
 *		rejected job names it.
 */
struct rk_mpp_reg_image {
	union {
		struct rk_mpp_reg_region regions[RK_MPP_MAX_REGIONS];
		struct {
			u32 *regs;
			u32 reg_words;
			u32 reg_bytes;
		};
	};
	struct rk_mpp_request read_reqs[RK_MPP_MAX_REG_REQS];
	u32 read_req_count;
	struct rk_mpp_reg_offset offsets[RK_MPP_MAX_REG_TRANS_NUM];
	u32 offset_count;
	struct rk_mpp_reg_binding *bindings;
	u32 binding_count;
	u32 binding_capacity;
	struct rk_mpp_rcb_desc rcb_descs[RK_MPP_MAX_RCB_ELEMS];
	u32 rcb_count;
	bool translated;
	s32 fail_index;
};

/* What was read back: the registers, and the decoder's performance counters. */
struct rk_mpp_reg_result {
	struct rk_mpp_reg_region regions[RK_MPP_MAX_REGIONS];
	u32 rkvdec_perf_sel[RK_MPP_RKVDEC_PERF_SEL_NUM];
};

struct rk_mpp_trans_table {
	const u16 *regs;
	u32 count;
	u32 base_words;
};

enum rk_mpp_rkvdec_fmt {
	RK_MPP_RKVDEC_FMT_H265D	= 0,
	RK_MPP_RKVDEC_FMT_H264D	= 1,
	RK_MPP_RKVDEC_FMT_VP9D	= 2,
	RK_MPP_RKVDEC_FMT_AVS2	= 3,
};

typedef int (*rk_mpp_reg_fn)(struct rk_mpp_job *job, u32 index, void *ctx);

extern const struct rk_mpp_reg_layout rk_mpp_rkvenc2_reg_layout;
extern const struct rk_mpp_reg_layout rk_mpp_rkvdec2_reg_layout;
extern const struct rk_mpp_reg_layout rk_mpp_av1_reg_layout;
extern const struct rk_mpp_trans_table rk_mpp_av1_afbc_geometry;
int rk_mpp_job_request_reg_region(struct rk_mpp_job *job,
				  const struct rk_mpp_request *req,
				  u32 *region_index, u32 *region_offset);
bool rk_mpp_job_is_rkvdec_perf_read(struct rk_mpp_job *job,
				    const struct rk_mpp_request *req);
int rk_mpp_request_check_rkvdec_perf_span(const struct rk_mpp_request *req);
int rk_mpp_job_walk_table(struct rk_mpp_job *job,
			  const struct rk_mpp_trans_table *table,
			  rk_mpp_reg_fn fn, void *ctx);
int rk_mpp_job_walk_custom_addresses(struct rk_mpp_job *job,
				     rk_mpp_reg_fn fn, void *ctx);
int rk_mpp_job_walk_codec_addresses(struct rk_mpp_job *job,
				    rk_mpp_reg_fn fn, void *ctx);
void rk_mpp_job_sync_rkvenc_inputs(const struct rk_mpp_job *job);
int rk_mpp_job_translate_reg_image(struct rk_mpp_job *job);
int rk_mpp_job_materialize_request(struct rk_mpp_job *job,
				   const struct rk_mpp_job_req *job_req);
int rk_mpp_reg_image_word(const struct rk_mpp_job *job,
			  const struct rk_mpp_reg_image *image,
			  u32 index, const u32 **word);

#if IS_ENABLED(CONFIG_KUNIT)
int
rk_mpp_reg_region_for_span(const struct rk_mpp_reg_layout *layout,
			   u32 offset, u32 size, u32 *region_index,
			   u32 *region_offset);
extern const struct rk_mpp_trans_table rk_mpp_rkvdec_tables[4];
extern const u16 rk_mpp_av1_vcd_regs[67];
extern const u16 rk_mpp_av1_cache_regs[24];
extern const u16 rk_mpp_av1_afbc_regs[12];
extern const struct rk_mpp_trans_table rk_mpp_av1_tables[3];
int rk_mpp_request_check_reg_span(const struct rk_mpp_request *req);
int rk_mpp_job_ensure_reg_bytes(struct rk_mpp_job *job, u32 reg_bytes);
int rk_mpp_job_store_reg_write(struct rk_mpp_job *job,
			       const struct rk_mpp_job_req *job_req);
int rk_mpp_job_store_reg_offsets(struct rk_mpp_job *job,
				 const struct rk_mpp_job_req *job_req);
struct rk_mpp_reg_binding *
rk_mpp_job_find_reg_binding(struct rk_mpp_job *job, u32 index);
int rk_mpp_job_bind_reg(struct rk_mpp_job *job, u32 index,
			struct rk_mpp_import *import, u32 offset,
			dma_addr_t iova);
int rk_mpp_job_hold_explicit_iova(struct rk_mpp_job *job, u32 index,
				  void *unused);
int rk_mpp_job_apply_reg_offsets(struct rk_mpp_job *job);
bool rk_mpp_job_rkvdec_rcb_enabled(struct rk_mpp_job *job);
int rk_mpp_job_apply_rcb_info(struct rk_mpp_job *job);
int rk_mpp_job_validate_explicit_iovas(struct rk_mpp_job *job);
#endif

#endif /* __MPP_IMAGE_H__ */
