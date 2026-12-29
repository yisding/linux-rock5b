# SPDX-License-Identifier: GPL-2.0

obj-$(CONFIG_ROCKCHIP_MPP_REWRITE) += rockchip-mpp-rewrite.o

rockchip-mpp-rewrite-y := \
	mpp_av1.o mpp_av1_afbc.o mpp_debug.o mpp_debugfs.o mpp_drv.o \
	mpp_hw.o mpp_image.o mpp_import.o mpp_ioctl.o mpp_iommu.o \
	mpp_irq.o mpp_job.o mpp_poll.o mpp_power.o mpp_regio.o \
	mpp_reset.o mpp_rkvdec2.o mpp_rkvdec2_hard_ccu.o \
	mpp_rkvdec2_link.o mpp_rkvenc2.o mpp_rkvenc2_dchs.o mpp_run.o \
	mpp_sched.o mpp_session.o mpp_topology.o
rockchip-mpp-rewrite-$(CONFIG_PROC_FS) += mpp_procfs.o

rockchip-mpp-rewrite-$(CONFIG_ROCKCHIP_MPP_REWRITE_KUNIT_TEST) += \
	mpp_av1_kunit.o mpp_debug_kunit.o mpp_fixtures_kunit.o \
	mpp_hw_kunit.o mpp_image_kunit.o mpp_import_kunit.o \
	mpp_ioctl_kunit.o mpp_iommu_kunit.o mpp_job_kunit.o \
	mpp_poll_kunit.o mpp_power_kunit.o mpp_regio_kunit.o \
	mpp_reset_kunit.o mpp_rkvdec2_hard_ccu_kunit.o \
	mpp_rkvdec2_kunit.o mpp_rkvdec2_link_kunit.o \
	mpp_rkvenc2_dchs_kunit.o mpp_rkvenc2_kunit.o mpp_run_kunit.o \
	mpp_sched_kunit.o mpp_session_kunit.o mpp_topology_kunit.o
