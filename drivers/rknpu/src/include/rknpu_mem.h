/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 * Author: Felix Zeng <felix.zeng@rock-chips.com>
 */

#ifndef __LINUX_RKNPU_MEM_H
#define __LINUX_RKNPU_MEM_H

#include <linux/iosys-map.h>
#include <linux/kref.h>
#include <linux/mm_types.h>
#include <linux/version.h>

/*
 * rknpu DMA buffer structure.
 *
 * @flags: indicate memory type to allocated buffer and cache attribute.
 * @size: size requested from user, in bytes and this size is aligned
 *	in page unit.
 * @kv_addr: kernel virtual address to allocated memory region.
 * @dma_addr: bus address(accessed by dma) to allocated memory region.
 *	- this address could be physical address without IOMMU and
 *	device address with IOMMU.
 * @pages: Array of backing pages.
 * @sgt: Imported sg_table.
 * @dmabuf: buffer for this attachment.
 * @owner: Is this memory internally allocated.
 */
struct rknpu_mem_object {
	unsigned long flags;
	unsigned long size;
	void __iomem *kv_addr;
	dma_addr_t dma_addr;
	struct page **pages;
	struct sg_table *sgt;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attachment;
	struct list_head head;
	unsigned int owner;
	/* opi5: the obj_addr userspace sees, a number within its session. */
	__u64 handle;
};

/*
 * opi5: userspace names a buffer by mem.handle, which rknpu_mem_get() looks up
 * among the session's.
 */
struct rknpu_mem_buf {
	struct rknpu_mem_object	 mem;
	struct iosys_map	 vmap_map;
	/*
	 * opi5: one reference for the session list, one per lookup in
	 * flight (MEM_SYNC) and one per job using it as its task buffer, so
	 * MEM_DESTROY or close never frees a buffer still in use.
	 */
	struct kref		 ref;
};

struct rknpu_device;
struct rknpu_session;

int rknpu_mem_create_ioctl(struct rknpu_device *rknpu_dev, struct file *file,
			   unsigned int cmd, unsigned long data);
int rknpu_mem_destroy_ioctl(struct rknpu_device *rknpu_dev, struct file *file,
			    unsigned long data);
int rknpu_mem_sync_ioctl(struct rknpu_device *rknpu_dev, struct file *file,
			 unsigned long data);
/*
 * Look up a handle among the session's buffers and take a reference, or
 * NULL if it is not one of them.  Drop it with rknpu_mem_put().
 */
struct rknpu_mem_object *rknpu_mem_get(struct rknpu_device *rknpu_dev,
				       struct rknpu_session *session,
				       __u64 obj_addr);
void rknpu_mem_put(struct rknpu_mem_object *obj);

/* A dma-buf of zeroed, cacheable pages, for a client that has the driver allocate. */
struct dma_buf *rknpu_dmabuf_alloc(size_t size);

#endif
