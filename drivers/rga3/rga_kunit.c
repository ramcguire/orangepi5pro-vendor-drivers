// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the multi-RGA driver (rga3): the request filter, who may use physical
 * addresses, and the rule that an IOMMU-type core gets one base address per buffer.
 *
 * Expected values are literals, not the driver's macros, so a changed macro fails here.
 */
#include <kunit/test.h>
#include <linux/scatterlist.h>
#include <linux/string.h>

#include "rga.h"
#include "rga_job.h"
#include "rga_mm.h"

struct rga_request_case {
	const char *name;
	u64 task_ptr;
	u32 task_num, id;
	int ret;
};

static const struct rga_request_case rga_request_cases[] = {
	{ "one task", 0x1000, 1, 1, 0 },
	{ "256 tasks", 0x1000, 256, 7, 0 },
	{ "id 0", 0x1000, 1, 0, -EINVAL },
	{ "no tasks", 0x1000, 0, 1, -EINVAL },
	{ "no task pointer", 0, 1, 1, -EINVAL },
	{ "257 tasks", 0x1000, 257, 1, -EFBIG },
	{ "0xffffffff tasks", 0x1000, 0xffffffff, 1, -EFBIG },
};

static void rga_request_desc(const struct rga_request_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(rga_request, rga_request_cases, rga_request_desc);

static void rga_request_filter(struct kunit *test)
{
	const struct rga_request_case *c = test->param_value;
	struct rga_user_request req = {
		.task_ptr = c->task_ptr,
		.task_num = c->task_num,
		.id = c->id,
	};

	KUNIT_EXPECT_EQ(test, rga_request_check(&req), c->ret);
}

static struct kunit_case rga_request_test_cases[] = {
	KUNIT_CASE_PARAM(rga_request_filter, rga_request_gen_params),
	{}
};

static struct kunit_suite rga_request_suite = {
	.name = "rga_request",
	.test_cases = rga_request_test_cases,
};

static void rga_mm_sgt_segments(struct kunit *test)
{
	struct sg_table sgt;

	KUNIT_ASSERT_EQ(test, sg_alloc_table(&sgt, 1, GFP_KERNEL), 0);
	KUNIT_EXPECT_EQ(test, rga_mm_check_sgt_single_base(&sgt), 0);
	sg_free_table(&sgt);

	KUNIT_ASSERT_EQ(test, sg_alloc_table(&sgt, 2, GFP_KERNEL), 0);
	KUNIT_EXPECT_EQ(test, rga_mm_check_sgt_single_base(&sgt), -EOPNOTSUPP);
	/* Two pages that dma_map_sg() merged into one IOVA run have one base again. */
	sgt.nents = 1;
	KUNIT_EXPECT_EQ(test, rga_mm_check_sgt_single_base(&sgt), 0);
	sg_free_table(&sgt);
}

static struct kunit_case rga_mm_sgt_cases[] = {
	KUNIT_CASE(rga_mm_sgt_segments),
	{}
};

static struct kunit_suite rga_mm_sgt_suite = {
	.name = "rga_mm_sgt",
	.test_cases = rga_mm_sgt_cases,
};

static void rga_mm_phys_needs_rawio(struct kunit *test)
{
	struct rga_external_buffer buf = { .memory = 0x10000000, .type = RGA_PHYSICAL_ADDRESS };
	struct rga_session *session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_EXPECT_EQ(test, rga_mm_check_phys(&buf, NULL), -EPERM);
	KUNIT_EXPECT_EQ(test, rga_mm_check_phys(&buf, session), -EPERM);
	session->allow_phys = true;
	KUNIT_EXPECT_EQ(test, rga_mm_check_phys(&buf, session), 0);

	session->allow_phys = false;
	buf.type = RGA_VIRTUAL_ADDRESS;
	KUNIT_EXPECT_EQ(test, rga_mm_check_phys(&buf, session), 0);
	buf.type = RGA_DMA_BUFFER_PTR;
	KUNIT_EXPECT_EQ(test, rga_mm_check_phys(&buf, session), 0);
}

static struct kunit_case rga_mm_phys_cases[] = {
	KUNIT_CASE(rga_mm_phys_needs_rawio),
	{}
};

static struct kunit_suite rga_mm_phys_suite = {
	.name = "rga_mm_phys",
	.test_cases = rga_mm_phys_cases,
};

kunit_test_suites(&rga_request_suite, &rga_mm_sgt_suite, &rga_mm_phys_suite);

MODULE_DESCRIPTION("KUnit tests for the Rockchip multi-RGA driver");
MODULE_LICENSE("GPL");
