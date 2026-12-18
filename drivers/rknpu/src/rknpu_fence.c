// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 * Author: Felix Zeng <felix.zeng@rock-chips.com>
 */

#include <linux/slab.h>
#include <linux/file.h>
#include <linux/dma-fence.h>
#include <linux/sync_file.h>

#include "rknpu_drv.h"
#include "rknpu_job.h"

#include "rknpu_fence.h"

static const char *rknpu_fence_get_name(struct dma_fence *fence)
{
	return DRIVER_NAME;
}

static const struct dma_fence_ops rknpu_fence_ops = {
	.get_driver_name = rknpu_fence_get_name,
	.get_timeline_name = rknpu_fence_get_name,
};

/*
 * opi5: a fence outlives the module when a process keeps its fd after closing the device and
 * the module reloads. 6.18 still takes its lock and reads its ops then, so both go in the
 * fence, which dma_fence_free() frees whole, and the lock's lockdep class is the kernel's, not
 * the module's. The names are only read before it signals.
 */
struct rknpu_fence {
	struct dma_fence base;
	struct dma_fence_ops ops;
	spinlock_t lock;
};
static_assert(offsetof(struct rknpu_fence, base) == 0);

int rknpu_fence_context_alloc(struct rknpu_device *rknpu_dev)
{
	struct rknpu_fence_context *fence_ctx = NULL;

	fence_ctx =
		devm_kzalloc(rknpu_dev->dev, sizeof(*fence_ctx), GFP_KERNEL);
	if (!fence_ctx)
		return -ENOMEM;

	fence_ctx->context = dma_fence_context_alloc(1);
	atomic_set(&fence_ctx->seqno, 0);

	rknpu_dev->fence_ctx = fence_ctx;

	return 0;
}

int rknpu_fence_alloc(struct rknpu_job *job)
{
	struct rknpu_fence_context *fence_ctx = job->rknpu_dev->fence_ctx;
	struct rknpu_fence *fence;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (!fence)
		return -ENOMEM;

	fence->ops = rknpu_fence_ops;
	spin_lock_init(&fence->lock);
	lockdep_set_novalidate_class(&fence->lock);
	dma_fence_init(&fence->base, &fence->ops, &fence->lock,
		       fence_ctx->context,
		       (u64)(u32)atomic_inc_return(&fence_ctx->seqno));

	job->fence = &fence->base;

	return 0;
}

int rknpu_fence_get_fd(struct rknpu_job *job)
{
	struct sync_file *sync_file = NULL;
	int fence_fd = -1;

	if (!job->fence)
		return -EINVAL;

	fence_fd = get_unused_fd_flags(O_CLOEXEC);
	if (fence_fd < 0)
		return fence_fd;

	sync_file = sync_file_create(job->fence);
	if (!sync_file) {
		put_unused_fd(fence_fd);
		return -ENOMEM;
	}

	fd_install(fence_fd, sync_file->file);

	return fence_fd;
}
