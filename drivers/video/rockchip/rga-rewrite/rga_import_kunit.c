// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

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

static void rk_rga_import_dmabuf_fd_kunit(struct kunit *test)
{
	struct rga_external_buffer buffer = { .memory = INT_MAX };
	struct rk_rga_import *import = NULL;

	KUNIT_EXPECT_EQ(test, rk_rga_import_dmabuf(NULL, &buffer, &import),
			-EBADF);

	/* A value that no fd can have is refused, not truncated to one. */
	buffer.memory = (u64)INT_MAX + 1;
	KUNIT_EXPECT_EQ(test, rk_rga_import_dmabuf(NULL, &buffer, &import),
			-EINVAL);
	buffer.memory = U64_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_import_dmabuf(NULL, &buffer, &import),
			-EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, import, NULL);
}

static struct kunit_case rk_rga_import_test_cases[] = {
	KUNIT_CASE(rk_rga_import_buffer_size_kunit),
	KUNIT_CASE(rk_rga_import_dmabuf_fd_kunit),
	{ }
};

static struct kunit_suite rk_rga_import_test_suite = {
	.name = "rk_rga_rewrite_import",
	.test_cases = rk_rga_import_test_cases,
};

kunit_test_suite(rk_rga_import_test_suite);
