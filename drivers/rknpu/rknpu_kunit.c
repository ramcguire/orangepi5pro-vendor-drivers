// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the NPU driver (rknpu): the userspace ABI librknnrt is built against,
 * which task ranges a submit may name, what a rejected submit does, and that a buffer
 * handle finds only its own client's buffer.
 *
 * Expected values are literals, not the driver's macros, so a changed macro fails here.
 */
#include <kunit/test.h>
#include <linux/stddef.h>

#include "rknpu_ioctl.h"
#include "rknpu_drv.h"
#include "rknpu_job.h"
#include "rknpu_mem.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

static void rknpu_uapi_layout(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, sizeof(struct rknpu_action), (size_t)8);

	KUNIT_EXPECT_EQ(test, sizeof(struct rknpu_mem_create), (size_t)48);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_create, size), (size_t)8);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_create, obj_addr), (size_t)16);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_create, dma_addr), (size_t)24);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_create, iommu_domain_id), (size_t)40);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_create, core_mask), (size_t)44);

	KUNIT_EXPECT_EQ(test, sizeof(struct rknpu_mem_destroy), (size_t)16);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_destroy, obj_addr), (size_t)8);

	KUNIT_EXPECT_EQ(test, sizeof(struct rknpu_mem_sync), (size_t)32);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_sync, obj_addr), (size_t)8);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_mem_sync, size), (size_t)24);

	/* Packed: the task buffer is an array of them. */
	KUNIT_EXPECT_EQ(test, sizeof(struct rknpu_task), (size_t)40);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_task, regcmd_addr), (size_t)32);

	KUNIT_EXPECT_EQ(test, sizeof(struct rknpu_submit), (size_t)104);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_submit, task_obj_addr), (size_t)24);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_submit, task_base_addr), (size_t)40);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_submit, core_mask), (size_t)56);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_submit, fence_fd), (size_t)60);
	KUNIT_EXPECT_EQ(test, offsetof(struct rknpu_submit, subcore_task), (size_t)64);
}

/* Read and write, magic 'r', the struct's size. */
static void rknpu_uapi_ioctls(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, IOCTL_RKNPU_ACTION, 0xc0087200u);
	KUNIT_EXPECT_EQ(test, IOCTL_RKNPU_SUBMIT, 0xc0687201u);
	KUNIT_EXPECT_EQ(test, IOCTL_RKNPU_MEM_CREATE, 0xc0307202u);
	KUNIT_EXPECT_EQ(test, IOCTL_RKNPU_MEM_DESTROY, 0xc0107204u);
	KUNIT_EXPECT_EQ(test, IOCTL_RKNPU_MEM_SYNC, 0xc0207205u);
}

static struct kunit_case rknpu_uapi_cases[] = {
	KUNIT_CASE(rknpu_uapi_layout),
	KUNIT_CASE(rknpu_uapi_ioctls),
	{}
};

static struct kunit_suite rknpu_uapi_suite = {
	.name = "rknpu_uapi",
	.test_cases = rknpu_uapi_cases,
};

static void rknpu_task_ranges(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, rknpu_task_range_ok(0, 1, 1));
	KUNIT_EXPECT_TRUE(test, rknpu_task_range_ok(0, 10, 10));
	KUNIT_EXPECT_TRUE(test, rknpu_task_range_ok(9, 1, 10));
	/* No tasks, or past the end of the buffer. */
	KUNIT_EXPECT_FALSE(test, rknpu_task_range_ok(0, 0, 10));
	KUNIT_EXPECT_FALSE(test, rknpu_task_range_ok(10, 1, 10));
	KUNIT_EXPECT_FALSE(test, rknpu_task_range_ok(9, 2, 10));
	KUNIT_EXPECT_FALSE(test, rknpu_task_range_ok(0, 1, 0));
	/* The end must fit an int, where the commit keeps it, and not wrap. */
	KUNIT_EXPECT_TRUE(test, rknpu_task_range_ok(0x7ffffffe, 1, 0x100000000));
	KUNIT_EXPECT_FALSE(test, rknpu_task_range_ok(0x7fffffff, 1, 0x100000000));
	KUNIT_EXPECT_FALSE(test, rknpu_task_range_ok(0xffffffff, 2, 0x200000000));
}

struct rknpu_fake {
	struct rknpu_device *dev;
	struct rknpu_config *config;
	struct rknpu_mem_buf *task;
	struct rknpu_submit *args;
};

/* Three cores, a 10-task buffer with a reference to spare, and a submit that fits it. */
static struct rknpu_fake rknpu_fake(struct kunit *test, int num_irqs)
{
	struct rknpu_fake f = {
		.dev = kunit_kzalloc(test, sizeof(*f.dev), GFP_KERNEL),
		.config = kunit_kzalloc(test, sizeof(*f.config), GFP_KERNEL),
		.task = kunit_kzalloc(test, sizeof(*f.task), GFP_KERNEL),
		.args = kunit_kzalloc(test, sizeof(*f.args), GFP_KERNEL),
	};
	int i;

	KUNIT_ASSERT_NOT_NULL(test, f.dev);
	KUNIT_ASSERT_NOT_NULL(test, f.config);
	KUNIT_ASSERT_NOT_NULL(test, f.task);
	KUNIT_ASSERT_NOT_NULL(test, f.args);
	f.config->num_irqs = num_irqs;
	f.dev->config = f.config;
	f.dev->core_mask = 0x7;
	spin_lock_init(&f.dev->lock);
	f.task->mem.size = 10 * sizeof(struct rknpu_task);
	kref_init(&f.task->ref);
	kref_get(&f.task->ref);

	f.args->flags = 0x1; /* PC */
	f.args->task_number = 10;
	f.args->core_mask = 0x1;
	for (i = 0; i < ARRAY_SIZE(f.args->subcore_task); i++) {
		f.args->subcore_task[i].task_start = 0;
		f.args->subcore_task[i].task_number = 10;
	}
	return f;
}

static int rknpu_check(struct rknpu_fake *f)
{
	return rknpu_check_tasks(f->dev, f->args, f->task->mem.size);
}

/* With one IRQ, task_start and task_number; subcore_task isn't used. */
static void rknpu_tasks_one_irq(struct kunit *test)
{
	struct rknpu_fake f = rknpu_fake(test, 1);

	f.args->subcore_task[0].task_start = 100;
	KUNIT_EXPECT_EQ(test, rknpu_check(&f), 0);
	f.args->task_start = 5;
	f.args->task_number = 5;
	KUNIT_EXPECT_EQ(test, rknpu_check(&f), 0);
	f.args->task_number = 6;
	KUNIT_EXPECT_EQ(test, rknpu_check(&f), -EINVAL);
}

/*
 * With three IRQs: subcore_task[core] for one or two cores, [core + 2] for all three,
 * and for the auto mask whichever single core it picks.
 */
static void rknpu_tasks_per_core(struct kunit *test)
{
	static const struct {
		u32 core_mask;
		u8 used;	/* bit i: subcore_task[i] */
	} cases[] = {
		{ 0x1, 0x01 }, { 0x2, 0x02 }, { 0x4, 0x04 },
		{ 0x3, 0x03 }, { 0x5, 0x05 }, { 0x6, 0x06 },
		{ 0x7, 0x1c }, { 0x0, 0x07 },
	};
	struct rknpu_fake f = rknpu_fake(test, 3);
	int i, j;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		f.args->core_mask = cases[i].core_mask;
		KUNIT_EXPECT_EQ_MSG(test, rknpu_check(&f), 0, "core mask %#x", cases[i].core_mask);
		for (j = 0; j < ARRAY_SIZE(f.args->subcore_task); j++) {
			int want = cases[i].used & BIT(j) ? -EINVAL : 0;

			f.args->subcore_task[j].task_number = 11;
			KUNIT_EXPECT_EQ_MSG(test, rknpu_check(&f), want,
					    "core mask %#x, subcore_task[%d] too long",
					    cases[i].core_mask, j);
			f.args->subcore_task[j].task_number = 0;
			KUNIT_EXPECT_EQ_MSG(test, rknpu_check(&f), want,
					    "core mask %#x, subcore_task[%d] empty",
					    cases[i].core_mask, j);
			f.args->subcore_task[j].task_number = 10;
		}
	}
}

/* Rejected before a job exists: -EINVAL, and the task buffer's reference dropped. */
static void rknpu_submit_rejects(struct kunit *test)
{
	static const struct {
		const char *what;
		u32 flags, task_number, core_mask, subcore_start;
	} cases[] = {
		{ "no tasks", 0x1, 0, 0x1, 0 },
		{ "not PC mode", 0x0, 10, 0x1, 0 },
		{ "nonblocking", 0x3, 10, 0x1, 0 },
		{ "a core it doesn't have", 0x1, 10, 0x8, 0 },
		{ "tasks past the buffer", 0x1, 10, 0x1, 1 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rknpu_fake f = rknpu_fake(test, 3);

		f.args->flags = cases[i].flags;
		f.args->task_number = cases[i].task_number;
		f.args->core_mask = cases[i].core_mask;
		f.args->subcore_task[0].task_start = cases[i].subcore_start;
		KUNIT_EXPECT_EQ_MSG(test, rknpu_submit(f.dev, f.args, &f.task->mem), -EINVAL,
				    "%s", cases[i].what);
		KUNIT_EXPECT_EQ_MSG(test, kref_read(&f.task->ref), 1, "%s", cases[i].what);
	}
}

/* Clamped to 100 ms - 10 s before the task range is checked. */
static void rknpu_submit_timeout(struct kunit *test)
{
	static const u32 cases[][2] = {
		{ 0, 100 }, { 99, 100 }, { 6000, 6000 }, { 10001, 10000 }, { 0xffffffff, 10000 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rknpu_fake f = rknpu_fake(test, 3);

		f.args->timeout = cases[i][0];
		f.args->subcore_task[0].task_start = 1;
		KUNIT_EXPECT_EQ(test, rknpu_submit(f.dev, f.args, &f.task->mem), -EINVAL);
		KUNIT_EXPECT_EQ(test, f.args->timeout, cases[i][1]);
	}
}

static struct kunit_case rknpu_submit_cases[] = {
	KUNIT_CASE(rknpu_task_ranges),
	KUNIT_CASE(rknpu_tasks_one_irq),
	KUNIT_CASE(rknpu_tasks_per_core),
	KUNIT_CASE(rknpu_submit_rejects),
	KUNIT_CASE(rknpu_submit_timeout),
	{}
};

static struct kunit_suite rknpu_submit_suite = {
	.name = "rknpu_submit",
	.test_cases = rknpu_submit_cases,
};

static struct rknpu_mem_buf *rknpu_add_buf(struct kunit *test, struct rknpu_session *session)
{
	struct rknpu_mem_buf *buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	/* The session's reference, and one so no put here frees it. */
	kref_init(&buf->ref);
	kref_get(&buf->ref);
	buf->mem.handle = ++session->last_handle;
	list_add_tail(&buf->mem.head, &session->list);
	return buf;
}

static void rknpu_mem_handles(struct kunit *test)
{
	struct rknpu_device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	struct rknpu_session *a = kunit_kzalloc(test, sizeof(*a), GFP_KERNEL);
	struct rknpu_session *b = kunit_kzalloc(test, sizeof(*b), GFP_KERNEL);
	struct rknpu_mem_buf *a1, *a2, *b1;

	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_NOT_NULL(test, b);
	spin_lock_init(&dev->lock);
	INIT_LIST_HEAD(&a->list);
	INIT_LIST_HEAD(&b->list);
	a1 = rknpu_add_buf(test, a);
	a2 = rknpu_add_buf(test, a);
	b1 = rknpu_add_buf(test, b);

	KUNIT_EXPECT_PTR_EQ(test, rknpu_mem_get(dev, a, 1), &a1->mem);
	KUNIT_EXPECT_EQ(test, kref_read(&a1->ref), 3);
	rknpu_mem_put(&a1->mem);
	KUNIT_EXPECT_EQ(test, kref_read(&a1->ref), 2);
	KUNIT_EXPECT_PTR_EQ(test, rknpu_mem_get(dev, a, 2), &a2->mem);
	rknpu_mem_put(&a2->mem);
	/* Each client's handles count from 1: b's 1 is its own buffer, not a's. */
	KUNIT_EXPECT_PTR_EQ(test, rknpu_mem_get(dev, b, 1), &b1->mem);
	rknpu_mem_put(&b1->mem);
	KUNIT_EXPECT_NULL(test, rknpu_mem_get(dev, b, 2));

	/* Not handles: 0, ones never given out, kernel addresses, no session. */
	KUNIT_EXPECT_NULL(test, rknpu_mem_get(dev, a, 0));
	KUNIT_EXPECT_NULL(test, rknpu_mem_get(dev, a, 3));
	KUNIT_EXPECT_NULL(test, rknpu_mem_get(dev, a, (unsigned long)&a1->mem));
	KUNIT_EXPECT_NULL(test, rknpu_mem_get(dev, NULL, 1));
	KUNIT_EXPECT_EQ(test, kref_read(&a1->ref), 2);
	KUNIT_EXPECT_EQ(test, kref_read(&a2->ref), 2);
	KUNIT_EXPECT_EQ(test, kref_read(&b1->ref), 2);
}

static struct kunit_case rknpu_mem_cases[] = {
	KUNIT_CASE(rknpu_mem_handles),
	{}
};

static struct kunit_suite rknpu_mem_suite = {
	.name = "rknpu_mem",
	.test_cases = rknpu_mem_cases,
};

kunit_test_suites(&rknpu_uapi_suite, &rknpu_submit_suite, &rknpu_mem_suite);

MODULE_DESCRIPTION("KUnit tests for the Rockchip NPU driver");
MODULE_LICENSE("GPL");
