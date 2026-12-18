// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the multi-RGA driver (rga3): the request filter, who may use physical
 * addresses, which handles are valid, when an image needs RGA2's MMU, the rule that an
 * IOMMU-type core gets one base address per buffer, and which kept mappings go.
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

/* refs counts the session's reference; file_refs counts the mapping's hold on the dma-buf. */
static void rga_mm_kept_mappings(struct kunit *test)
{
	const unsigned long mb = 1UL << 20;

	/* The process still has it: kept, up to 64 and 512 MB. */
	KUNIT_EXPECT_FALSE(test, rga_mm_kept_drop(1, 2, 1, mb));
	KUNIT_EXPECT_FALSE(test, rga_mm_kept_drop(1, 2, 63, mb));
	KUNIT_EXPECT_TRUE(test, rga_mm_kept_drop(1, 2, 64, mb));
	KUNIT_EXPECT_FALSE(test, rga_mm_kept_drop(1, 2, 1, 512 * mb));
	KUNIT_EXPECT_TRUE(test, rga_mm_kept_drop(1, 2, 1, 512 * mb + 1));
	/* The process freed it: dropped at once, not pinned. */
	KUNIT_EXPECT_TRUE(test, rga_mm_kept_drop(1, 1, 1, mb));
	/* A job uses it: never dropped, freed or not, past the cap or budget or not. */
	KUNIT_EXPECT_FALSE(test, rga_mm_kept_drop(2, 1, 1, mb));
	KUNIT_EXPECT_FALSE(test, rga_mm_kept_drop(3, 2, 100, 4096 * mb));
}

static struct kunit_case rga_mm_sgt_cases[] = {
	KUNIT_CASE(rga_mm_sgt_segments),
	KUNIT_CASE(rga_mm_kept_mappings),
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

static void rga_mm_rop_mask_needs_rawio(struct kunit *test)
{
	struct rga_req *req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	struct rga_session *session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, req);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_EXPECT_EQ(test, rga_mm_check_rop_mask(req, NULL), 0);
	KUNIT_EXPECT_EQ(test, rga_mm_check_rop_mask(req, session), 0);

	req->rop_mask_addr = 0x10000000;
	KUNIT_EXPECT_EQ(test, rga_mm_check_rop_mask(req, NULL), -EPERM);
	KUNIT_EXPECT_EQ(test, rga_mm_check_rop_mask(req, session), -EPERM);
	/* The register takes only the low half. */
	req->rop_mask_addr = 0x100000000;
	KUNIT_EXPECT_EQ(test, rga_mm_check_rop_mask(req, session), -EPERM);

	session->allow_phys = true;
	KUNIT_EXPECT_EQ(test, rga_mm_check_rop_mask(req, session), 0);
}

static void rga_mm_handles_are_ints(struct kunit *test)
{
	struct rga_req *req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	struct rga_img_info_t *imgs[3];
	int i;

	KUNIT_ASSERT_NOT_NULL(test, req);
	imgs[0] = &req->src;
	imgs[1] = &req->dst;
	imgs[2] = &req->pat;

	for (i = 0; i < 3; i++) {
		struct rga_img_info_t *img = imgs[i];

		/* Not handles: buffers are mapped from fds and addresses instead. */
		req->handle_flag = 0;
		img->yrgb_addr = 0xffff000012345678;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);

		req->handle_flag = 1;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), -EINVAL);
		img->yrgb_addr = 0x80000000;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), -EINVAL);
		img->yrgb_addr = 0x100000000;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), -EINVAL);
		img->yrgb_addr = 0x7fffffff;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);

		/* Without uv_addr, v_addr isn't used. */
		img->v_addr = 0x80000000;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);
		img->uv_addr = 2;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), -EINVAL);
		img->v_addr = 3;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);
		img->uv_addr = 0x80000000;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), -EINVAL);

		/* Nor is anything without yrgb_addr. */
		img->yrgb_addr = 0;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);
	}
}

static void rga_mm_third_plane_needed(struct kunit *test)
{
	static const u32 three[] = { 0x9, 0xb, 0xd, 0xf };	/* YUV 422 and 420 planar */
	static const u32 fewer[] = { 0x0, 0x8, 0xa, 0xc, 0xe, 0x20 };	/* RGBA, NV16, NV12... */
	struct rga_req *req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, req);
	req->handle_flag = 1;
	req->dst.yrgb_addr = 1;

	for (i = 0; i < ARRAY_SIZE(three); i++) {
		req->dst.format = three[i];
		/* One handle for the whole image. */
		req->dst.uv_addr = 0;
		req->dst.v_addr = 0;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);
		req->dst.uv_addr = 2;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), -EINVAL);
		req->dst.v_addr = 3;
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);
	}

	req->dst.v_addr = 0;
	for (i = 0; i < ARRAY_SIZE(fewer); i++) {
		req->dst.format = fewer[i];
		KUNIT_EXPECT_EQ(test, rga_mm_check_handles(req), 0);
	}
}

static void rga_mm_any_plane_needs_mmu(struct kunit *test)
{
	struct rga_hw_data *data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
	struct rga_scheduler_t *scheduler = kunit_kzalloc(test, sizeof(*scheduler), GFP_KERNEL);
	struct rga_job *job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	struct rga_internal_buffer *whole = kunit_kzalloc(test, sizeof(*whole), GFP_KERNEL);
	struct rga_internal_buffer *pieces = kunit_kzalloc(test, sizeof(*pieces), GFP_KERNEL);
	struct rga_job_buffer buf = {};

	KUNIT_ASSERT_NOT_NULL(test, data);
	KUNIT_ASSERT_NOT_NULL(test, scheduler);
	KUNIT_ASSERT_NOT_NULL(test, job);
	KUNIT_ASSERT_NOT_NULL(test, whole);
	KUNIT_ASSERT_NOT_NULL(test, pieces);
	data->mmu = RGA_MMU;
	scheduler->data = data;
	job->scheduler = scheduler;
	whole->mm_flag = RGA_MEM_NEED_USE_IOMMU | RGA_MEM_PHYSICAL_CONTIGUOUS;
	pieces->mm_flag = RGA_MEM_NEED_USE_IOMMU;

	KUNIT_EXPECT_FALSE(test, rga_mm_image_needs_mmu(job, &buf));
	buf.y_addr = whole;
	KUNIT_EXPECT_FALSE(test, rga_mm_image_needs_mmu(job, &buf));
	buf.uv_addr = pieces;
	KUNIT_EXPECT_TRUE(test, rga_mm_image_needs_mmu(job, &buf));
	buf.uv_addr = whole;
	buf.v_addr = whole;
	KUNIT_EXPECT_FALSE(test, rga_mm_image_needs_mmu(job, &buf));
	buf.v_addr = pieces;
	KUNIT_EXPECT_TRUE(test, rga_mm_image_needs_mmu(job, &buf));
	buf.v_addr = NULL;
	buf.y_addr = pieces;
	KUNIT_EXPECT_TRUE(test, rga_mm_image_needs_mmu(job, &buf));

	data->mmu = RGA_IOMMU;
	KUNIT_EXPECT_FALSE(test, rga_mm_image_needs_mmu(job, &buf));
}

static struct kunit_case rga_mm_phys_cases[] = {
	KUNIT_CASE(rga_mm_any_plane_needs_mmu),
	KUNIT_CASE(rga_mm_handles_are_ints),
	KUNIT_CASE(rga_mm_phys_needs_rawio),
	KUNIT_CASE(rga_mm_rop_mask_needs_rawio),
	KUNIT_CASE(rga_mm_third_plane_needed),
	{}
};

static struct kunit_suite rga_mm_phys_suite = {
	.name = "rga_mm_phys",
	.test_cases = rga_mm_phys_cases,
};

kunit_test_suites(&rga_request_suite, &rga_mm_sgt_suite, &rga_mm_phys_suite);

MODULE_DESCRIPTION("KUnit tests for the Rockchip multi-RGA driver");
MODULE_LICENSE("GPL");
