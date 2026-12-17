// SPDX-License-Identifier: GPL-2.0
/*
 * rknpu_dmabuf.c — dma-bufs for RKNPU_MEM_CREATE without a handle.
 *
 * opi5: librknnrt before 2.3.2 has the driver allocate its buffers, and mmaps
 * the dma-buf fd it gets back. The vendor's took them from Rockchip's CMA heap;
 * mainline lets no module allocate from a heap, so this exports its own, after
 * the system heap (drivers/dma-buf/heaps/system_heap.c): zeroed, cacheable
 * pages, synced by MEM_SYNC through begin/end_cpu_access.
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/highmem.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "include/rknpu_mem.h"

struct rknpu_dmabuf {
	struct mutex lock;		/* attachments, vmap */
	struct list_head attachments;
	struct sg_table sgt;
	size_t size;
	int vmap_cnt;
	void *vaddr;
};

struct rknpu_dmabuf_attachment {
	struct device *dev;
	struct sg_table sgt;
	struct list_head list;
	bool mapped;
};

/* Large pages first, as the system heap: fewer entries, fewer TLB misses. */
static const unsigned int orders[] = { 8, 4, 0 };
#define HIGH_ORDER_GFP (((GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN | \
			  __GFP_NORETRY) & ~__GFP_RECLAIM) | __GFP_COMP)
#define LOW_ORDER_GFP (GFP_HIGHUSER | __GFP_ZERO)

static int rknpu_dmabuf_dup_sgt(struct sg_table *from, struct sg_table *to)
{
	struct scatterlist *sg, *new_sg;
	int ret, i;

	ret = sg_alloc_table(to, from->orig_nents, GFP_KERNEL);
	if (ret)
		return ret;

	new_sg = to->sgl;
	for_each_sgtable_sg(from, sg, i) {
		sg_set_page(new_sg, sg_page(sg), sg->length, sg->offset);
		new_sg = sg_next(new_sg);
	}
	return 0;
}

static int rknpu_dmabuf_attach(struct dma_buf *dmabuf,
			       struct dma_buf_attachment *attachment)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;
	struct rknpu_dmabuf_attachment *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = rknpu_dmabuf_dup_sgt(&buf->sgt, &a->sgt);
	if (ret) {
		kfree(a);
		return ret;
	}

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->list);
	attachment->priv = a;

	mutex_lock(&buf->lock);
	list_add(&a->list, &buf->attachments);
	mutex_unlock(&buf->lock);
	return 0;
}

static void rknpu_dmabuf_detach(struct dma_buf *dmabuf,
				struct dma_buf_attachment *attachment)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;
	struct rknpu_dmabuf_attachment *a = attachment->priv;

	mutex_lock(&buf->lock);
	list_del(&a->list);
	mutex_unlock(&buf->lock);

	sg_free_table(&a->sgt);
	kfree(a);
}

static struct sg_table *
rknpu_dmabuf_map(struct dma_buf_attachment *attachment,
		 enum dma_data_direction dir)
{
	struct rknpu_dmabuf_attachment *a = attachment->priv;
	int ret;

	ret = dma_map_sgtable(a->dev, &a->sgt, dir, 0);
	if (ret)
		return ERR_PTR(ret);

	a->mapped = true;
	return &a->sgt;
}

static void rknpu_dmabuf_unmap(struct dma_buf_attachment *attachment,
			       struct sg_table *sgt,
			       enum dma_data_direction dir)
{
	struct rknpu_dmabuf_attachment *a = attachment->priv;

	a->mapped = false;
	dma_unmap_sgtable(a->dev, sgt, dir, 0);
}

static int rknpu_dmabuf_begin_cpu_access(struct dma_buf *dmabuf,
					 enum dma_data_direction dir)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;
	struct rknpu_dmabuf_attachment *a;

	mutex_lock(&buf->lock);
	if (buf->vmap_cnt)
		invalidate_kernel_vmap_range(buf->vaddr, buf->size);
	list_for_each_entry(a, &buf->attachments, list) {
		if (a->mapped)
			dma_sync_sgtable_for_cpu(a->dev, &a->sgt, dir);
	}
	mutex_unlock(&buf->lock);
	return 0;
}

static int rknpu_dmabuf_end_cpu_access(struct dma_buf *dmabuf,
				       enum dma_data_direction dir)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;
	struct rknpu_dmabuf_attachment *a;

	mutex_lock(&buf->lock);
	if (buf->vmap_cnt)
		flush_kernel_vmap_range(buf->vaddr, buf->size);
	list_for_each_entry(a, &buf->attachments, list) {
		if (a->mapped)
			dma_sync_sgtable_for_device(a->dev, &a->sgt, dir);
	}
	mutex_unlock(&buf->lock);
	return 0;
}

static int rknpu_dmabuf_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;
	unsigned long addr = vma->vm_start;
	struct sg_page_iter piter;
	int ret;

	/* dma_buf_mmap_internal() already bounded vm_pgoff and the length. */
	for_each_sgtable_page(&buf->sgt, &piter, vma->vm_pgoff) {
		ret = remap_pfn_range(vma, addr,
				      page_to_pfn(sg_page_iter_page(&piter)),
				      PAGE_SIZE, vma->vm_page_prot);
		if (ret)
			return ret;
		addr += PAGE_SIZE;
		if (addr >= vma->vm_end)
			return 0;
	}
	return 0;
}

static void *rknpu_dmabuf_do_vmap(struct rknpu_dmabuf *buf)
{
	unsigned long npages = PAGE_ALIGN(buf->size) / PAGE_SIZE;
	struct page **pages = vmalloc_array(npages, sizeof(*pages));
	struct page **tmp = pages;
	struct sg_page_iter piter;
	void *vaddr;

	if (!pages)
		return ERR_PTR(-ENOMEM);

	for_each_sgtable_page(&buf->sgt, &piter, 0)
		*tmp++ = sg_page_iter_page(&piter);

	vaddr = vmap(pages, npages, VM_MAP, PAGE_KERNEL);
	vfree(pages);
	return vaddr ? vaddr : ERR_PTR(-ENOMEM);
}

static int rknpu_dmabuf_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;
	void *vaddr;
	int ret = 0;

	mutex_lock(&buf->lock);
	if (buf->vmap_cnt) {
		buf->vmap_cnt++;
		iosys_map_set_vaddr(map, buf->vaddr);
		goto out;
	}

	vaddr = rknpu_dmabuf_do_vmap(buf);
	if (IS_ERR(vaddr)) {
		ret = PTR_ERR(vaddr);
		goto out;
	}

	buf->vaddr = vaddr;
	buf->vmap_cnt++;
	iosys_map_set_vaddr(map, buf->vaddr);
out:
	mutex_unlock(&buf->lock);
	return ret;
}

static void rknpu_dmabuf_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;

	mutex_lock(&buf->lock);
	if (!--buf->vmap_cnt) {
		vunmap(buf->vaddr);
		buf->vaddr = NULL;
	}
	mutex_unlock(&buf->lock);
	iosys_map_clear(map);
}

static void rknpu_dmabuf_free_pages(struct sg_table *sgt)
{
	struct scatterlist *sg;
	int i;

	for_each_sgtable_sg(sgt, sg, i)
		__free_pages(sg_page(sg), compound_order(sg_page(sg)));
}

static void rknpu_dmabuf_release(struct dma_buf *dmabuf)
{
	struct rknpu_dmabuf *buf = dmabuf->priv;

	rknpu_dmabuf_free_pages(&buf->sgt);
	sg_free_table(&buf->sgt);
	kfree(buf);
}

static const struct dma_buf_ops rknpu_dmabuf_ops = {
	.attach = rknpu_dmabuf_attach,
	.detach = rknpu_dmabuf_detach,
	.map_dma_buf = rknpu_dmabuf_map,
	.unmap_dma_buf = rknpu_dmabuf_unmap,
	.begin_cpu_access = rknpu_dmabuf_begin_cpu_access,
	.end_cpu_access = rknpu_dmabuf_end_cpu_access,
	.mmap = rknpu_dmabuf_mmap,
	.vmap = rknpu_dmabuf_vmap,
	.vunmap = rknpu_dmabuf_vunmap,
	.release = rknpu_dmabuf_release,
};

static struct page *rknpu_dmabuf_alloc_page(unsigned long left)
{
	struct page *page;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(orders); i++) {
		if (left < (PAGE_SIZE << orders[i]))
			continue;
		page = alloc_pages(orders[i] ? HIGH_ORDER_GFP : LOW_ORDER_GFP,
				   orders[i]);
		if (page)
			return page;
	}
	return NULL;
}

struct dma_buf *rknpu_dmabuf_alloc(size_t size)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct rknpu_dmabuf *buf;
	struct scatterlist *sg;
	struct dma_buf *dmabuf;
	unsigned long left;
	struct page *page, *next;
	LIST_HEAD(pages);
	unsigned int n = 0;
	int ret = -ENOMEM;

	size = PAGE_ALIGN(size);
	/* As the system heap: never more than half the RAM in one buffer. */
	if (!size)
		return ERR_PTR(-EINVAL);
	if (size / PAGE_SIZE > totalram_pages() / 2)
		return ERR_PTR(-ENOMEM);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	mutex_init(&buf->lock);
	INIT_LIST_HEAD(&buf->attachments);
	buf->size = size;

	for (left = size; left; left -= page_size(page), n++) {
		/* A killed client stops allocating. */
		if (fatal_signal_pending(current))
			goto err_pages;
		page = rknpu_dmabuf_alloc_page(left);
		if (!page)
			goto err_pages;
		list_add_tail(&page->lru, &pages);
	}

	if (sg_alloc_table(&buf->sgt, n, GFP_KERNEL))
		goto err_pages;

	sg = buf->sgt.sgl;
	list_for_each_entry_safe(page, next, &pages, lru) {
		list_del(&page->lru);
		sg_set_page(sg, page, page_size(page), 0);
		sg = sg_next(sg);
	}

	exp_info.exp_name = "rknpu";
	exp_info.ops = &rknpu_dmabuf_ops;
	exp_info.size = size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buf;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		rknpu_dmabuf_free_pages(&buf->sgt);
		sg_free_table(&buf->sgt);
		kfree(buf);
		return ERR_PTR(ret);
	}
	return dmabuf;

err_pages:
	list_for_each_entry_safe(page, next, &pages, lru)
		__free_pages(page, compound_order(page));
	kfree(buf);
	return ERR_PTR(ret);
}
