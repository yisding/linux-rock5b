# SPDX-License-Identifier: GPL-2.0

obj-$(CONFIG_ROCKCHIP_RGA_REWRITE) += rockchip-rga-rewrite.o

rockchip-rga-rewrite-y := \
	rga2.o rga2_emit.o rga2_format.o rga2_mmu.o rga2_validate.o \
	rga3.o rga3_emit.o rga3_format.o rga3_validate.o rga_core.o \
	rga_debugfs.o rga_dma.o rga_drv.o rga_fence.o rga_format.o \
	rga_import.o rga_ioctl.o rga_job.o rga_map.o rga_resolve.o \
	rga_run.o rga_sched.o rga_task.o rga_userptr.o \
	rga_userptr_iommu.o

rockchip-rga-rewrite-$(CONFIG_ROCKCHIP_RGA_REWRITE_KUNIT_TEST) += \
	rga2_emit_kunit.o rga2_kunit.o rga2_mmu_kunit.o \
	rga2_validate_kunit.o rga3_emit_kunit.o rga3_validate_kunit.o \
	rga_core_kunit.o rga_debugfs_kunit.o rga_dma_kunit.o \
	rga_drv_kunit.o rga_fence_kunit.o rga_format_kunit.o \
	rga_import_kunit.o rga_ioctl_kunit.o rga_job_kunit.o rga_kunit.o \
	rga_map_kunit.o rga_resolve_kunit.o rga_run_kunit.o \
	rga_sched_kunit.o rga_task_kunit.o rga_userptr_kunit.o \
	rga_workloads_kunit.o
