// SPDX-License-Identifier: GPL-2.0
/*
 * rknpu_mem.c — the memory ioctls on mainline: importing dma-bufs.
 *
 * librknnrt 2.3.x in DMA_HEAP mode allocates its buffers (model weights, task
 * and command buffers, tensors) from /dev/dma_heap/system, and passes each fd
 * to RKNPU_MEM_CREATE in args.handle. The driver maps it into the NPU's IOMMU,
 * and vmaps it, as the submit path reads the task descriptors. Older ones have
 * the driver allocate (rknpu_dmabuf.c), and get an fd back.
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/iosys-map.h>
#include <linux/kref.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "include/rknpu_drv.h"
#include "include/rknpu_mem.h"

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

/* Takes the caller's reference to dmabuf, kept or put. */
static int rknpu_mem_import(struct rknpu_device *rknpu_dev,
			    struct rknpu_session *session,
			    struct rknpu_mem_create *args,
			    struct dma_buf *dmabuf)
{
	struct rknpu_mem_buf *buf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct scatterlist *sg;
	dma_addr_t expected;
	unsigned int i;
	int ret;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf) {
		ret = -ENOMEM;
		goto err_put;
	}

	attach = dma_buf_attach(dmabuf, rknpu_dev->dev);
	if (IS_ERR(attach)) {
		ret = PTR_ERR(attach);
		LOG_DEV_ERROR(rknpu_dev->dev,
			      "mem_import: dma_buf_attach failed: %d\n", ret);
		goto err_free;
	}

	sgt = dma_buf_map_attachment_unlocked(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		LOG_DEV_ERROR(rknpu_dev->dev,
			      "mem_import: dma_buf_map_attachment failed: %d\n",
			      ret);
		goto err_detach;
	}

	/*
	 * The NPU accesses each buffer as a flat [dma_addr, dma_addr+size)
	 * range.  iommu_dma_map_sg maps the whole scatterlist into one
	 * contiguous IOVA allocation, so this should always hold; verify
	 * and fail loudly rather than let the NPU wander off the mapping.
	 */
	expected = sg_dma_address(sgt->sgl);
	for_each_sgtable_dma_sg(sgt, sg, i) {
		if (sg_dma_len(sg) == 0)
			continue;
		if (sg_dma_address(sg) != expected) {
			LOG_DEV_ERROR(rknpu_dev->dev,
				      "mem_import: non-contiguous IOVA (ent %u: %pad != %pad)\n",
				      i, &sg->dma_address, &expected);
			ret = -EINVAL;
			goto err_unmap;
		}
		expected += sg_dma_len(sg);
	}

	ret = dma_buf_vmap_unlocked(dmabuf, &buf->vmap_map);
	if (ret) {
		LOG_DEV_ERROR(rknpu_dev->dev,
			      "mem_import: dma_buf_vmap failed: %d\n", ret);
		goto err_unmap;
	}

	buf->mem.kv_addr    = buf->vmap_map.vaddr;
	buf->mem.dma_addr   = sg_dma_address(sgt->sgl);
	buf->mem.size       = dmabuf->size;
	buf->mem.flags      = args->flags;
	buf->mem.dmabuf     = dmabuf;
	buf->mem.attachment = attach;
	buf->mem.sgt        = sgt;
	buf->mem.owner      = 0;

	args->dma_addr = buf->mem.dma_addr;
	args->size     = buf->mem.size;
	/*
	 * args->handle stays as passed in: librknnrt owns that fd. The device
	 * stays in its one domain; librknnrt asks for others, and submits with
	 * the one returned here.
	 */
	args->iommu_domain_id = 0;

	/*
	 * Track the import on the session so rknpu_release() frees it when
	 * the client closes /dev/rknpu without RKNPU_MEM_DESTROY (killed,
	 * crashed, or stopped by its container runtime).  Untracked, the
	 * mapping and the dma-buf reference outlived the process.
	 */
	kref_init(&buf->ref);
	spin_lock(&rknpu_dev->lock);
	/* opi5: a handle, not &buf->mem, so no kernel address reaches userspace. */
	buf->mem.handle = ++session->last_handle;
	list_add_tail(&buf->mem.head, &session->list);
	spin_unlock(&rknpu_dev->lock);
	args->obj_addr = buf->mem.handle;

	LOG_DEV_DEBUG(rknpu_dev->dev,
		      "mem_import: fd=%u size=%zu dma_addr=%pad nents=%u obj=%llu\n",
		      args->handle, buf->mem.size, &buf->mem.dma_addr,
		      sgt->nents, buf->mem.handle);
	return 0;

err_unmap:
	dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
err_detach:
	dma_buf_detach(dmabuf, attach);
err_free:
	kfree(buf);
err_put:
	dma_buf_put(dmabuf);
	return ret;
}

static void rknpu_mem_import_release(struct rknpu_mem_buf *buf)
{
	dma_buf_vunmap_unlocked(buf->mem.dmabuf, &buf->vmap_map);
	dma_buf_unmap_attachment_unlocked(buf->mem.attachment, buf->mem.sgt,
					  DMA_BIDIRECTIONAL);
	dma_buf_detach(buf->mem.dmabuf, buf->mem.attachment);
	dma_buf_put(buf->mem.dmabuf);
	kfree(buf);
}

static void rknpu_mem_buf_release(struct kref *ref)
{
	rknpu_mem_import_release(container_of(ref, struct rknpu_mem_buf, ref));
}

/* Process context only: the last reference unmaps and puts the dma-buf. */
void rknpu_mem_put(struct rknpu_mem_object *obj)
{
	kref_put(&container_of(obj, struct rknpu_mem_buf, mem)->ref,
		 rknpu_mem_buf_release);
}

struct rknpu_mem_object *rknpu_mem_get(struct rknpu_device *rknpu_dev,
				       struct rknpu_session *session,
				       __u64 obj_addr)
{
	struct rknpu_mem_object *entry, *found = NULL;

	if (!obj_addr || !session)
		return NULL;

	spin_lock(&rknpu_dev->lock);
	list_for_each_entry(entry, &session->list, head) {
		if (entry->handle == obj_addr) {
			kref_get(&container_of(entry, struct rknpu_mem_buf, mem)->ref);
			found = entry;
			break;
		}
	}
	spin_unlock(&rknpu_dev->lock);

	return found;
}

int rknpu_mem_create_ioctl(struct rknpu_device *rknpu_dev, struct file *file,
			   unsigned int cmd, unsigned long data)
{
	struct rknpu_mem_create args;
	struct dma_buf *dmabuf;
	int fd, ret;

	if (copy_from_user(&args, (void __user *)data, sizeof(args)))
		return -EFAULT;

	LOG_DEV_DEBUG(rknpu_dev->dev,
		      "mem_create: handle=%u flags=%#x size=%llu sram=%llu domain=%d core_mask=%#x\n",
		      args.handle, args.flags, args.size, args.sram_size,
		      args.iommu_domain_id, args.core_mask);

	if (args.handle) {
		dmabuf = dma_buf_get((int)args.handle);
		if (IS_ERR(dmabuf)) {
			LOG_DEV_ERROR(rknpu_dev->dev,
				      "mem_import: dma_buf_get(%u) failed: %ld\n",
				      args.handle, PTR_ERR(dmabuf));
			return PTR_ERR(dmabuf);
		}
		ret = rknpu_mem_import(rknpu_dev, file->private_data, &args,
				       dmabuf);
		if (ret)
			return ret;
		if (copy_to_user((void __user *)data, &args, sizeof(args)))
			return -EFAULT;
		return 0;
	}

	/*
	 * opi5: librknnrt before 2.3.2 has the driver allocate, and mmaps the
	 * fd returned in handle. It's imported like any other: the client still
	 * sees a handle, not an address.
	 */
	dmabuf = rknpu_dmabuf_alloc(args.size);
	if (IS_ERR(dmabuf)) {
		LOG_DEV_ERROR(rknpu_dev->dev,
			      "mem_create: allocating %llu bytes failed: %ld\n",
			      args.size, PTR_ERR(dmabuf));
		return PTR_ERR(dmabuf);
	}

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}

	/* One reference for the import, one for the fd. */
	get_dma_buf(dmabuf);
	ret = rknpu_mem_import(rknpu_dev, file->private_data, &args, dmabuf);
	if (ret)
		goto err_fd;

	args.handle = fd;
	if (copy_to_user((void __user *)data, &args, sizeof(args))) {
		/* The import stays on the session until it's destroyed or closed. */
		ret = -EFAULT;
		goto err_fd;
	}

	fd_install(fd, dmabuf->file);
	return 0;

err_fd:
	put_unused_fd(fd);
	dma_buf_put(dmabuf);
	return ret;
}

int rknpu_mem_destroy_ioctl(struct rknpu_device *rknpu_dev, struct file *file,
			    unsigned long data)
{
	struct rknpu_mem_destroy args;
	struct rknpu_session *session = file->private_data;
	struct rknpu_mem_object *entry, *found = NULL;

	if (copy_from_user(&args, (void __user *)data, sizeof(args)))
		return -EFAULT;

	LOG_DEV_DEBUG(rknpu_dev->dev, "mem_destroy: handle=%u obj=%#llx\n",
		      args.handle, args.obj_addr);

	if (!args.obj_addr)
		return 0;

	/* Only this session's buffers; anything else is left alone. */
	spin_lock(&rknpu_dev->lock);
	list_for_each_entry(entry, &session->list, head) {
		if (entry->handle == args.obj_addr) {
			list_del(&entry->head);
			found = entry;
			break;
		}
	}
	spin_unlock(&rknpu_dev->lock);

	if (found)
		rknpu_mem_put(found);

	return 0;
}

int rknpu_mem_sync_ioctl(struct rknpu_device *rknpu_dev, struct file *file,
			 unsigned long data)
{
	struct rknpu_mem_sync args;
	struct rknpu_mem_object *obj;

	if (copy_from_user(&args, (void __user *)data, sizeof(args)))
		return -EFAULT;

	/* opi5: never dereference a pointer from userspace. */
	obj = rknpu_mem_get(rknpu_dev, file->private_data, args.obj_addr);
	if (!obj) {
		LOG_DEV_ERROR(rknpu_dev->dev,
			      "mem_sync: obj_addr %#llx is not one of this client's buffers (flags=%#x offset=%llu size=%llu) -> EINVAL\n",
			      args.obj_addr, args.flags, args.offset, args.size);
		return -EINVAL;
	}

	/* The exporting heap syncs every attachment's mapping, ours included. */
	if (args.flags & RKNPU_MEM_SYNC_TO_DEVICE)
		dma_buf_end_cpu_access(obj->dmabuf, DMA_TO_DEVICE);
	if (args.flags & RKNPU_MEM_SYNC_FROM_DEVICE)
		dma_buf_begin_cpu_access(obj->dmabuf, DMA_FROM_DEVICE);

	rknpu_mem_put(obj);
	return 0;
}
