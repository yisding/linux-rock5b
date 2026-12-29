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

/* An import that fails leaves no page pinned and nothing counted. */
static void rk_rga_import_unwind_kunit(struct kunit *test)
{
	struct rk_rga_service *rga = rk_rga_kunit_alloc_service(test);
	struct rga_external_buffer buffer = {
		.memory_parm.size = 2 * PAGE_SIZE,
	};
	struct rk_rga_import *import = NULL;
	u8 __user *user;
	struct page *page;

	KUNIT_ASSERT_NOT_NULL(test, rga);
	user = rk_rga_kunit_user_buffer(test, 2 * PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, user);
	buffer.memory = (uintptr_t)user;

	/* One page more than the caller may pin. */
	atomic_long_set(&rga->pinned_userptr_pages,
			rk_rga_userptr_pin_limit_pages() - 1);
	KUNIT_EXPECT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rga->pinned_userptr_pages),
			(long)rk_rga_userptr_pin_limit_pages() - 1);
	atomic_long_set(&rga->pinned_userptr_pages, 0);

	/* The second page is gone, so only the first can be pinned. */
	KUNIT_ASSERT_EQ(test,
			vm_munmap((uintptr_t)user + PAGE_SIZE, PAGE_SIZE), 0);
	KUNIT_EXPECT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import),
			-EFAULT);
	KUNIT_ASSERT_EQ(test,
			get_user_pages_fast((uintptr_t)user, 1, 0, &page), 1);
	KUNIT_EXPECT_FALSE(test, folio_maybe_dma_pinned(page_folio(page)));
	put_page(page);

	KUNIT_EXPECT_NULL(test, import);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.import_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rga->pinned_userptr_pages), 0L);

	/* What is left can be imported, and goes with the import. */
	buffer.memory_parm.size = PAGE_SIZE;
	KUNIT_ASSERT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.import_count), 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rga->pinned_userptr_pages), 1L);
	KUNIT_EXPECT_TRUE(test,
			  folio_maybe_dma_pinned(page_folio(import->pages[0])));
	rk_rga_import_put(import);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.import_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rga->pinned_userptr_pages), 0L);
}

/*
 * What the pages are decides whether the import can be used: a buffer must not
 * have one of them twice, and only anonymous ones are known not to be the
 * memory of a DMA-BUF as well.
 */
static void rk_rga_import_pages_kunit(struct kunit *test)
{
	struct rk_rga_service *rga = rk_rga_kunit_alloc_service(test);
	struct rga_external_buffer buffer = {
		.memory_parm.size = PAGE_SIZE,
	};
	const unsigned long prot = PROT_READ | PROT_WRITE;
	struct rk_rga_import *import = NULL, *other = NULL;
	struct file *file;
	unsigned long user;
	struct page *page;

	KUNIT_ASSERT_NOT_NULL(test, rga);
	user = (uintptr_t)rk_rga_kunit_user_buffer(test, 2 * PAGE_SIZE);
	KUNIT_ASSERT_NE(test, user, 0UL);
	buffer.memory = user;
	KUNIT_ASSERT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import), 0);
	KUNIT_EXPECT_TRUE(test, import->userptr_anon_backed);

	/* The engine may have written to it, which the page tables do not say. */
	page = import->pages[0];
	get_page(page);
	folio_clear_dirty(page_folio(page));
	rk_rga_import_put(import);
	KUNIT_EXPECT_TRUE(test, PageDirty(page));
	put_page(page);

	/* Two parts of one page are two buffers. */
	buffer.memory_parm.size = SZ_1K;
	KUNIT_ASSERT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import), 0);
	buffer.memory = user + SZ_1K;
	KUNIT_ASSERT_EQ(test, rk_rga_import_userptr(rga, &buffer, &other), 0);
	KUNIT_EXPECT_FALSE(test, rk_rga_import_same_memory(import, other));
	rk_rga_import_put(import);
	rk_rga_import_put(other);
	buffer.memory = user;
	buffer.memory_parm.size = PAGE_SIZE;

	/* Shared memory is a file, whose first page can be in both places. */
	KUNIT_ASSERT_EQ(test,
			kunit_vm_mmap(test, NULL, user, PAGE_SIZE, prot,
				      MAP_SHARED | MAP_FIXED | MAP_ANONYMOUS, 0),
			user);
	mmap_read_lock(current->mm);
	file = get_file(vma_lookup(current->mm, user)->vm_file);
	mmap_read_unlock(current->mm);
	KUNIT_EXPECT_EQ(test,
			kunit_vm_mmap(test, file, user + PAGE_SIZE, PAGE_SIZE,
				      prot, MAP_SHARED | MAP_FIXED, 0),
			user + PAGE_SIZE);
	fput(file);
	KUNIT_ASSERT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import), 0);
	KUNIT_EXPECT_FALSE(test, import->userptr_anon_backed);
	rk_rga_import_put(import);

	buffer.memory_parm.size = 2 * PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.import_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&rga->pinned_userptr_pages), 0L);
}

static struct kunit_case rk_rga_import_test_cases[] = {
	KUNIT_CASE(rk_rga_import_buffer_size_kunit),
	KUNIT_CASE(rk_rga_import_dmabuf_fd_kunit),
	KUNIT_CASE(rk_rga_import_unwind_kunit),
	KUNIT_CASE(rk_rga_import_pages_kunit),
	{ }
};

static struct kunit_suite rk_rga_import_test_suite = {
	.name = "rk_rga_rewrite_import",
	.test_cases = rk_rga_import_test_cases,
};

kunit_test_suite(rk_rga_import_test_suite);
