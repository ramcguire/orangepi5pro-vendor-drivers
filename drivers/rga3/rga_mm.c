// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 *
 * Author: Cerf Yu <cerf.yu@rock-chips.com>
 */

#include <linux/fs.h>

#include "rga.h"
#include "rga_job.h"
#include "rga_mm.h"
#include "rga_dma_buf.h"
#include "rga_common.h"
#include "rga_iommu.h"
#include "rga_hw_config.h"
#include "rga_debugger.h"

/*
 * opi5: a temporary escape hatch for the kept mappings (rga_mm.h), for a program that
 * reads or writes buffers from the CPU without DMA_BUF_IOCTL_SYNC. Off, sessions
 * keep what they have until they close.
 */
static bool keep_mappings = true;
module_param(keep_mappings, bool, 0644);
MODULE_PARM_DESC(keep_mappings, "keep dma-bufs named by fd mapped between jobs (default on)");

struct rga_shadow_node {
	int page_idx;
	struct page *orig_page;
	struct page *shadow_page;
	size_t offset;
	size_t len;
	struct list_head node;
};

static void rga_shadow_list_init(struct rga_virt_addr *virt_addr)
{
	INIT_LIST_HEAD(&virt_addr->shadow_list);
}

static void rga_shadow_free_node(struct rga_virt_addr *virt_addr,
				 struct rga_shadow_node *shadow)
{
	virt_addr->pages[shadow->page_idx] = shadow->orig_page;
	__free_page(shadow->shadow_page);
	list_del(&shadow->node);
	kfree(shadow);
}

static int rga_shadow_add_node(struct rga_virt_addr *virt_addr,
			       int page_idx, size_t offset, size_t len)
{
	struct rga_shadow_node *shadow;

	shadow = kzalloc(sizeof(*shadow), GFP_KERNEL);
	if (!shadow) {
		rga_err("shadow_page alloc node failed\n");
		return -ENOMEM;
	}

	shadow->shadow_page = alloc_page(GFP_KERNEL | GFP_DMA32);
	if (!shadow->shadow_page) {
		rga_err("shadow_page alloc page failed\n");
		kfree(shadow);
		return -ENOMEM;
	}

	shadow->page_idx = page_idx;
	shadow->orig_page = virt_addr->pages[page_idx];
	shadow->offset = offset;
	shadow->len = len;

	virt_addr->pages[page_idx] = shadow->shadow_page;
	list_add_tail(&shadow->node, &virt_addr->shadow_list);

	return 0;
}

static void rga_shadow_release(struct rga_virt_addr *virt_addr)
{
	struct rga_shadow_node *shadow, *tmp;

	if (!virt_addr || list_empty(&virt_addr->shadow_list))
		return;

	list_for_each_entry_safe(shadow, tmp, &virt_addr->shadow_list, node)
		rga_shadow_free_node(virt_addr, shadow);
}

static int rga_shadow_setup(struct rga_virt_addr *virt_addr)
{
	int ret;
	int head_idx;
	int tail_idx;
	size_t head_len;
	size_t tail_len;
	size_t total;
	size_t head_offset;
	size_t cache_align = dma_get_cache_alignment();
	bool need_head = false;
	bool need_tail = false;

	if (!virt_addr || virt_addr->page_count <= 0 || virt_addr->size == 0)
		return 0;

	head_idx = 0;
	tail_idx = virt_addr->page_count - 1;
	total = virt_addr->size;
	head_offset = virt_addr->offset;

	head_len = min_t(size_t, PAGE_SIZE - head_offset, total);
	tail_len = (virt_addr->offset + total) - (tail_idx * PAGE_SIZE);

	need_head = !IS_ALIGNED(head_offset, cache_align);
	need_tail = !IS_ALIGNED(virt_addr->offset + total, cache_align) ||
		    tail_len < (2 * ARCH_DMA_MINALIGN);

	if (tail_idx == head_idx) {
		if (need_head || need_tail) {
			ret = rga_shadow_add_node(virt_addr, head_idx, head_offset, total);
			if (ret)
				goto err_release;
		}
	} else {
		if (need_head) {
			ret = rga_shadow_add_node(virt_addr, head_idx, head_offset, head_len);
			if (ret)
				goto err_release;
		}

		if (need_tail) {
			ret = rga_shadow_add_node(virt_addr, tail_idx, 0, tail_len);
			if (ret)
				goto err_release;
		}
	}

	virt_addr->shadow_head = need_head;
	virt_addr->shadow_tail = need_tail;

	return 0;

err_release:
	rga_shadow_release(virt_addr);
	return ret;
}

static inline bool rga_shadow_active(struct rga_virt_addr *virt_addr)
{
	return virt_addr && !list_empty(&virt_addr->shadow_list);
}

static void rga_shadow_sync_data(struct rga_virt_addr *virt_addr, bool to_shadow)
{
	struct rga_shadow_node *shadow;

	list_for_each_entry(shadow, &virt_addr->shadow_list, node) {
		void *orig_vaddr;
		void *shadow_vaddr;

		orig_vaddr = kmap_local_page(shadow->orig_page);
		shadow_vaddr = kmap_local_page(shadow->shadow_page);

		if (to_shadow) {
			memcpy(shadow_vaddr + shadow->offset,
			       orig_vaddr + shadow->offset,
			       shadow->len);
		} else {
			memcpy(orig_vaddr + shadow->offset,
			       shadow_vaddr + shadow->offset,
			       shadow->len);
		}

		kunmap_local(shadow_vaddr);
		kunmap_local(orig_vaddr);
	}
}

static inline void rga_shadow_copy_to_shadow(struct rga_virt_addr *virt_addr)
{
	rga_shadow_sync_data(virt_addr, true);
}

static inline void rga_shadow_copy_from_shadow(struct rga_virt_addr *virt_addr)
{
	rga_shadow_sync_data(virt_addr, false);
}

static void rga_current_mm_read_lock(struct mm_struct *mm)
{
	mmap_read_lock(mm);
}

static void rga_current_mm_read_unlock(struct mm_struct *mm)
{
	mmap_read_unlock(mm);
}

static int rga_get_user_pages(struct page **pages, unsigned long Memory,
			      uint32_t pageCount, int writeFlag,
			      struct mm_struct *current_mm)
{
	uint32_t i;
	int32_t ret = 0;
	int32_t result;

	rga_current_mm_read_lock(current_mm);

	result = get_user_pages_remote(current_mm, Memory << PAGE_SHIFT,
				       pageCount, writeFlag ? FOLL_WRITE : 0, pages, NULL);

	if (result > 0 && result >= pageCount) {
		ret = result;
	} else {
		if (result > 0)
			for (i = 0; i < result; i++)
				put_page(pages[i]);

		ret = result < 0 ? result : -EFAULT;
		if (ret < 0 && result > 0) {
			rga_err("Only get buffer %d byte from user pages, but current image required %d byte\n",
				(int)(result * PAGE_SIZE), (int)(pageCount * PAGE_SIZE));
		}
	}

	rga_current_mm_read_unlock(current_mm);

	return ret;
}

static int rga_get_phys_addr_pages(struct page **pages, phys_addr_t phys_addr, uint32_t page_count)
{
	int i;
	phys_addr_t addr;

	if (WARN_ON_ONCE(!pfn_valid(PHYS_PFN(phys_addr))))
		return -EINVAL;

	addr = phys_addr;
	for (i = 0; i < page_count; i++) {
		pages[i] = phys_to_page(addr);
		addr += PAGE_SIZE;
	}

	return 0;
}

static void rga_free_sgt(struct sg_table **sgt_ptr)
{
	if (sgt_ptr == NULL || *sgt_ptr == NULL)
		return;

	sg_free_table(*sgt_ptr);
	kfree(*sgt_ptr);
	*sgt_ptr = NULL;
}

static struct sg_table *rga_alloc_sgt(struct page **pages,
				      int page_count, size_t offset,
				      size_t size, gfp_t gfp_mask)
{
	int ret;
	struct sg_table *sgt = NULL;

	sgt = kzalloc(sizeof(*sgt), gfp_mask);
	if (sgt == NULL) {
		rga_err("%s alloc sgt error!\n", __func__);
		return ERR_PTR(-ENOMEM);
	}

	/* get sg form pages. */
	ret = sg_alloc_table_from_pages(sgt, pages, page_count, offset, size, gfp_mask);
	if (ret) {
		rga_err("sg_alloc_table_from_pages failed");
		goto out_free_sgt;
	}

	return sgt;

out_free_sgt:
	kfree(sgt);

	return ERR_PTR(ret);
}

static void rga_free_virt_addr(struct rga_virt_addr **virt_addr_p)
{
	int i;
	struct rga_virt_addr *virt_addr = NULL;

	if (virt_addr_p == NULL)
		return;

	virt_addr = *virt_addr_p;
	if (virt_addr == NULL)
		return;

	rga_shadow_release(virt_addr);

	for (i = 0; i < virt_addr->result; i++)
		put_page(virt_addr->pages[i]);

	free_pages((unsigned long)virt_addr->pages, virt_addr->pages_order);
	kfree(virt_addr);
	*virt_addr_p = NULL;
}

static int rga_alloc_virt_addr(struct rga_virt_addr **virt_addr_p,
			       uint64_t viraddr,
			       struct rga_memory_parm *memory_parm,
			       int writeFlag,
			       struct mm_struct *mm)
{
	int i;
	int ret;
	int result = 0;
	int order;
	unsigned int count;
	int img_size;
	size_t offset;
	struct page **pages = NULL;
	struct rga_virt_addr *virt_addr = NULL;

	if (memory_parm->size)
		img_size = memory_parm->size;
	else
		img_size = rga_image_size_cal(memory_parm->width,
					      memory_parm->height,
					      memory_parm->format,
					      NULL, NULL, NULL);

	offset = viraddr & (~PAGE_MASK);
	count = RGA_GET_PAGE_COUNT(img_size + offset);
	if (!count) {
		rga_err("failed to calculating buffer size! img_size = %d, count = %d, offset = %ld\n",
			img_size, count, (unsigned long)offset);
		rga_dump_memory_parm(memory_parm);
		return -EFAULT;
	}

	/* alloc pages and page_table */
	pages = (struct page **)rga_get_free_pages(GFP_KERNEL,
		&order, count * sizeof(struct page *));
	if (pages == NULL) {
		rga_err("%s can not alloc pages for viraddr pages\n", __func__);
		return -ENOMEM;
	}

	/* get pages from virtual address. */
	ret = rga_get_user_pages(pages, viraddr >> PAGE_SHIFT, count, writeFlag, mm);
	if (ret < 0) {
		rga_err("failed to get pages from virtual adrees: 0x%lx\n",
		       (unsigned long)viraddr);
		ret = -EINVAL;
		goto out_free_pages;
	} else if (ret > 0) {
		/* For put pages */
		result = ret;
	}

	*virt_addr_p = kzalloc(sizeof(struct rga_virt_addr), GFP_KERNEL);
	if (*virt_addr_p == NULL) {
		rga_err("%s alloc virt_addr error!\n", __func__);
		ret = -ENOMEM;
		goto out_put_and_free_pages;
	}
	virt_addr = *virt_addr_p;

	virt_addr->addr = viraddr;
	virt_addr->pages = pages;
	virt_addr->pages_order = order;
	virt_addr->page_count = count;
	virt_addr->size = img_size;
	virt_addr->offset = offset;
	virt_addr->result = result;

	rga_shadow_list_init(virt_addr);

	ret = rga_shadow_setup(virt_addr);
	if (ret < 0) {
		rga_err("shadow_setup failed, va = 0x%lx ret = %d\n",
			(unsigned long)virt_addr->addr, ret);
		goto out_free_virt_addr;
	}

	return 0;

out_free_virt_addr:
	kfree(virt_addr);
	*virt_addr_p = NULL;
out_put_and_free_pages:
	for (i = 0; i < result; i++)
		put_page(pages[i]);
out_free_pages:
	free_pages((unsigned long)pages, order);

	return ret;
}

static inline bool rga_mm_check_memory_limit(struct rga_scheduler_t *scheduler, int mm_flag)
{
	if (!scheduler)
		return false;

	if (scheduler->data->mmu == RGA_MMU &&
	    !(mm_flag & RGA_MEM_UNDER_4G)) {
		rga_err("%s unsupported memory larger than 4G!\n",
		       rga_get_mmu_type_str(scheduler->data->mmu));
		return false;
	}

	return true;
}

/* If it is within 0~4G, return 1 (true). */
static int rga_mm_check_range_sgt(struct sg_table *sgt)
{
	int i;
	struct scatterlist *sg;
	phys_addr_t s_phys = 0;

	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		s_phys = sg_phys(sg);
		if ((s_phys > 0xffffffff) || (s_phys + sg->length > 0xffffffff))
			return 0;
	}

	return 1;
}

static inline int rga_mm_check_range_phys_addr(phys_addr_t paddr, size_t size)
{
	return ((paddr + size) <= 0xffffffff);
}

static inline bool rga_mm_check_contiguous_sgt(struct sg_table *sgt)
{
	if (sgt->orig_nents == 1)
		return true;

	return false;
}

static void rga_mm_unmap_dma_buffer(struct rga_internal_buffer *internal_buffer)
{
	if (rga_mm_is_invalid_dma_buffer(internal_buffer->dma_buffer))
		return;

	rga_dma_unmap_buf(internal_buffer->dma_buffer);

	if (internal_buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS &&
	    internal_buffer->phys_addr > 0)
		internal_buffer->phys_addr = 0;

	kfree(internal_buffer->dma_buffer);
	internal_buffer->dma_buffer = NULL;
}

/*
 * dma-buf api needs to use default_domain of main dev,
 * and not IOMMU for devices without iommu_info ptr.
 */
static struct device *rga_mm_map_dev(struct rga_scheduler_t *scheduler)
{
	return scheduler->iommu_info ? scheduler->iommu_info->default_dev : scheduler->dev;
}

static int rga_mm_external_size(struct rga_external_buffer *external_buffer)
{
	if (external_buffer->memory_parm.size)
		return external_buffer->memory_parm.size;

	return rga_image_size_cal(external_buffer->memory_parm.width,
				  external_buffer->memory_parm.height,
				  external_buffer->memory_parm.format,
				  NULL, NULL, NULL);
}

static int rga_mm_map_dma_buffer(struct rga_external_buffer *external_buffer,
				 struct rga_internal_buffer *internal_buffer,
				 struct rga_job *job)
{
	int ret;
	int ex_buffer_size;
	uint32_t mm_flag = 0;
	phys_addr_t phys_addr = 0;
	struct rga_dma_buffer *buffer;
	struct device *map_dev;
	struct rga_scheduler_t *scheduler;

	scheduler = job ? job->scheduler :
		    rga_drvdata->scheduler[rga_drvdata->map_scheduler_index];
	if (scheduler == NULL) {
		rga_err("Invalid scheduler device!\n");
		return -EINVAL;
	}

	ex_buffer_size = rga_mm_external_size(external_buffer);
	if (ex_buffer_size <= 0) {
		rga_err("failed to calculating buffer size!\n");
		rga_dump_memory_parm(&external_buffer->memory_parm);
		return ex_buffer_size == 0 ? -EINVAL : ex_buffer_size;
	}

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (buffer == NULL) {
		rga_err("%s alloc internal_buffer error!\n", __func__);
		return  -ENOMEM;
	}

	map_dev = rga_mm_map_dev(scheduler);
	switch (external_buffer->type) {
	case RGA_DMA_BUFFER:
		ret = rga_dma_map_fd((int)external_buffer->memory,
				     buffer, DMA_BIDIRECTIONAL,
				     map_dev);
		break;
	case RGA_DMA_BUFFER_PTR:
		ret = rga_dma_map_buf((struct dma_buf *)u64_to_user_ptr(external_buffer->memory),
				      buffer, DMA_BIDIRECTIONAL,
				      map_dev);
		break;
	default:
		ret = -EFAULT;
		break;
	}
	if (ret < 0) {
		rga_err("%s core[%d] map dma buffer error!\n",
			__func__, scheduler->core);
		goto free_buffer;
	}

	if (buffer->size < ex_buffer_size) {
		rga_err("Only get buffer %ld byte from %s = 0x%lx, but current image required %d byte\n",
			buffer->size, rga_get_memory_type_str(external_buffer->type),
			(unsigned long)external_buffer->memory, ex_buffer_size);
		rga_dump_memory_parm(&external_buffer->memory_parm);
		ret = -EINVAL;
		goto unmap_buffer;
	}

	if (scheduler->data->mmu == RGA_IOMMU)
		buffer->iova = buffer->dma_addr;

	if (rga_mm_check_range_sgt(buffer->sgt))
		mm_flag |= RGA_MEM_UNDER_4G;

	/*
	 * If it's physically contiguous, then the RGA_MMU can
	 * directly use the physical address.
	 */
	if (rga_mm_check_contiguous_sgt(buffer->sgt)) {
		phys_addr = sg_phys(buffer->sgt->sgl);
		if (phys_addr == 0) {
			rga_err("%s get physical address error!", __func__);
			ret = -EFAULT;
			goto unmap_buffer;
		}

		mm_flag |= RGA_MEM_PHYSICAL_CONTIGUOUS;
	}

	if (!rga_mm_check_memory_limit(scheduler, mm_flag)) {
		rga_err("scheduler core[%d] unsupported mm_flag[0x%x]!\n",
			scheduler->core, mm_flag);
		ret = -EINVAL;
		goto unmap_buffer;
	}

	internal_buffer->dma_buffer = buffer;
	internal_buffer->mm_flag = mm_flag;
	internal_buffer->phys_addr = phys_addr ? phys_addr : 0;
	internal_buffer->size = buffer->size - buffer->offset;
	internal_buffer->scheduler = scheduler;

	return 0;

unmap_buffer:
	rga_dma_unmap_buf(buffer);

free_buffer:
	kfree(buffer);

	return ret;
}

static void rga_mm_unmap_virt_addr(struct rga_internal_buffer *internal_buffer)
{
	WARN_ON(internal_buffer->dma_buffer == NULL || internal_buffer->virt_addr == NULL);

	if (rga_mm_is_invalid_dma_buffer(internal_buffer->dma_buffer))
		return;

	rga_dma_unmap_sgt(internal_buffer->dma_buffer);

	if (internal_buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS &&
	    internal_buffer->phys_addr > 0)
		internal_buffer->phys_addr = 0;

	rga_free_sgt(&internal_buffer->dma_buffer->sgt);

	kfree(internal_buffer->dma_buffer);
	internal_buffer->dma_buffer = NULL;

	rga_free_virt_addr(&internal_buffer->virt_addr);

	mmput(internal_buffer->current_mm);
	mmdrop(internal_buffer->current_mm);
	internal_buffer->current_mm = NULL;
}

static int rga_mm_map_virt_addr(struct rga_external_buffer *external_buffer,
				struct rga_internal_buffer *internal_buffer,
				struct rga_job *job, int write_flag)
{
	int ret;
	uint32_t mm_flag = 0;
	size_t real_offset = 0;
	size_t map_offset = 0;
	size_t map_size = 0;
	phys_addr_t phys_addr = 0;
	struct sg_table *sgt;
	struct rga_virt_addr *virt_addr;
	struct rga_dma_buffer *buffer;
	struct device *map_dev;
	struct rga_scheduler_t *scheduler;

	scheduler = job ? job->scheduler :
		    rga_drvdata->scheduler[rga_drvdata->map_scheduler_index];
	if (scheduler == NULL) {
		rga_err("Invalid scheduler device!\n");
		return -EINVAL;
	}

	internal_buffer->current_mm = job ? job->mm : current->mm;
	if (internal_buffer->current_mm == NULL) {
		rga_err("%s, cannot get current mm!\n", __func__);
		return -EFAULT;
	}
	mmgrab(internal_buffer->current_mm);
	mmget(internal_buffer->current_mm);

	ret = rga_alloc_virt_addr(&virt_addr,
				  external_buffer->memory,
				  &internal_buffer->memory_parm,
				  write_flag, internal_buffer->current_mm);
	if (ret < 0) {
		rga_err("Can not alloc rga_virt_addr from 0x%lx\n",
		       (unsigned long)external_buffer->memory);
		goto put_current_mm;
	}

	/*
	 *   When shadow_page active, construct an sg_table with an
	 * offset of 0 and full page coverage or end-of-page coverage
	 * so that each sg entry is aligned with the page. This prevents
	 * dma_map_sg from falling back to the swiotlb bounce buffer
	 * due to a small, non-cacheline-aligned head or tail fragment.
	 *
	 * The actual data start is recovered later via iova + real_offset.
	 */
	if (rga_shadow_active(virt_addr)) {
		if (virt_addr->shadow_head) {
			real_offset = virt_addr->offset;
			map_offset = 0;
			map_size = (size_t)virt_addr->page_count << PAGE_SHIFT;
		} else {
			real_offset = 0;
			map_offset = virt_addr->offset;
			map_size =
				((size_t)virt_addr->page_count << PAGE_SHIFT) - virt_addr->offset;
		}
	} else {
		real_offset = 0;
		map_offset = virt_addr->offset;
		map_size = virt_addr->size;
	}

	sgt = rga_alloc_sgt(virt_addr->pages,
			    virt_addr->page_count,
			    map_offset,
			    map_size, GFP_KERNEL);
	if (IS_ERR(sgt)) {
		rga_err("alloc sgt error!\n");
		ret = PTR_ERR(sgt);
		goto free_virt_addr;
	}

	if (rga_mm_check_range_sgt(sgt))
		mm_flag |= RGA_MEM_UNDER_4G;

	if (rga_mm_check_contiguous_sgt(sgt)) {
		phys_addr = sg_phys(sgt->sgl);
		if (phys_addr == 0) {
			rga_err("%s get physical address error!", __func__);
			ret = -EFAULT;
			goto free_sgt;
		}

		phys_addr += real_offset;

		mm_flag |= RGA_MEM_PHYSICAL_CONTIGUOUS;
	}

	/*
	 * Some userspace virtual addresses do not have an
	 * interface for flushing the cache, so it is mandatory
	 * to flush the cache when the virtual address is used.
	 */
	mm_flag |= RGA_MEM_FORCE_FLUSH_CACHE;

	if (!rga_mm_check_memory_limit(scheduler, mm_flag)) {
		rga_err("scheduler core[%d] unsupported mm_flag[0x%x]!\n",
			scheduler->core, mm_flag);
		ret = -EINVAL;
		goto free_sgt;
	}

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (buffer == NULL) {
		rga_err("%s alloc internal dma_buffer error!\n", __func__);
		ret =  -ENOMEM;
		goto free_sgt;
	}

	/*
	 * dma-buf api needs to use default_domain of main dev,
	 * and not IOMMU for devices without iommu_info ptr.
	 */
	map_dev = scheduler->iommu_info ? scheduler->iommu_info->default_dev : scheduler->dev;
	ret = rga_dma_map_sgt(sgt, buffer, DMA_BIDIRECTIONAL, map_dev);
	if (ret < 0) {
		rga_err("%s core[%d] rga map sgt failed! va = 0x%lx, orig_nents = %d\n",
			__func__, scheduler->core,
			(unsigned long)virt_addr->addr, sgt->orig_nents);
		goto free_dma_buffer;
	}

	if (scheduler->data->mmu == RGA_IOMMU) {
		ret = rga_mm_check_sgt_single_base(sgt);
		if (ret) {
			rga_err("%s core[%d] rejecting virt-addr buffer va = 0x%lx: dma_map_sg produced %d non-mergeable segments (orig_nents = %d), cannot be given one hardware base address\n",
				__func__, scheduler->core,
				(unsigned long)virt_addr->addr, sgt->nents, sgt->orig_nents);
			goto unmap_dma_buffer;
		}

		buffer->iova = buffer->dma_addr;
	}

	buffer->offset = real_offset;

	internal_buffer->virt_addr = virt_addr;
	internal_buffer->dma_buffer = buffer;
	internal_buffer->mm_flag = mm_flag;
	internal_buffer->phys_addr = phys_addr;
	internal_buffer->size = virt_addr->size;
	internal_buffer->scheduler = scheduler;

	return 0;

unmap_dma_buffer:
	rga_dma_unmap_sgt(buffer);
free_dma_buffer:
	kfree(buffer);
free_sgt:
	rga_free_sgt(&sgt);
free_virt_addr:
	rga_free_virt_addr(&virt_addr);
put_current_mm:
	mmput(internal_buffer->current_mm);
	mmdrop(internal_buffer->current_mm);
	internal_buffer->current_mm = NULL;

	return ret;
}

static void rga_mm_unmap_phys_addr(struct rga_internal_buffer *internal_buffer)
{
	if (internal_buffer->dma_buffer != NULL) {
		rga_dma_unmap_sgt(internal_buffer->dma_buffer);
		rga_free_sgt(&internal_buffer->dma_buffer->sgt);
		kfree(internal_buffer->dma_buffer);
		internal_buffer->dma_buffer = NULL;
	}

	internal_buffer->phys_addr = 0;
	internal_buffer->size = 0;
}

static int rga_mm_map_phys_addr(struct rga_external_buffer *external_buffer,
				struct rga_internal_buffer *internal_buffer,
				struct rga_job *job)
{
	int ret;
	int buffer_size;
	size_t offset;
	uint32_t mm_flag = 0;
	uint32_t page_count;
	phys_addr_t phys_addr, phys_addr_aligned;
	struct page **pages = NULL;
	struct sg_table *sgt = NULL;
	struct rga_dma_buffer *buffer = NULL;
	struct device *map_dev;
	struct rga_scheduler_t *scheduler;

	scheduler = job ? job->scheduler :
		    rga_drvdata->scheduler[rga_drvdata->map_scheduler_index];
	if (scheduler == NULL) {
		rga_err("Invalid scheduler device!\n");
		return -EINVAL;
	}

	if (external_buffer->memory_parm.size)
		buffer_size = external_buffer->memory_parm.size;
	else
		buffer_size = rga_image_size_cal(external_buffer->memory_parm.width,
						 external_buffer->memory_parm.height,
						 external_buffer->memory_parm.format,
						 NULL, NULL, NULL);
	if (buffer_size <= 0) {
		rga_err("failed to calculating buffer size!\n");
		rga_dump_memory_parm(&external_buffer->memory_parm);
		return buffer_size == 0 ? -EINVAL : buffer_size;
	}

	phys_addr = external_buffer->memory;
	mm_flag |= RGA_MEM_PHYSICAL_CONTIGUOUS;
	if (rga_mm_check_range_phys_addr(phys_addr, buffer_size))
		mm_flag |= RGA_MEM_UNDER_4G;

	if (!rga_mm_check_memory_limit(scheduler, mm_flag)) {
		rga_err("scheduler core[%d] unsupported mm_flag[0x%x]!\n",
			scheduler->core, mm_flag);
		return -EINVAL;
	}

	if (scheduler->data->mmu == RGA_IOMMU) {
		phys_addr_aligned = phys_addr & PAGE_MASK;
		offset = phys_addr & (~PAGE_MASK);
		page_count = RGA_GET_PAGE_COUNT(buffer_size + offset);

		pages = vzalloc(sizeof(struct page *) * page_count);
		if (pages == NULL) {
			rga_err("%s can not alloc pages for phys_addr pages\n", __func__);
			return -ENOMEM;
		}

		ret = rga_get_phys_addr_pages(pages, phys_addr_aligned, page_count);
		if (ret < 0) {
			rga_err("failed to get pages from physical address: 0x%llx\n",
				(unsigned long long)phys_addr);
			goto free_pages;
		}

		sgt = rga_alloc_sgt(pages, page_count, offset, buffer_size, GFP_KERNEL);
		if (IS_ERR(sgt)) {
			rga_err("failed to alloc sgt\n");
			ret = PTR_ERR(sgt);
			goto free_pages;
		}

		buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
		if (buffer == NULL) {
			rga_err("%s alloc internal dma buffer error!\n", __func__);
			ret =  -ENOMEM;
			goto free_sgt;
		}

		/*
		 * dma-buf api needs to use default_domain of main dev,
		 * and not IOMMU for devices without iommu_info ptr.
		 */
		map_dev = scheduler->iommu_info ?
			scheduler->iommu_info->default_dev : scheduler->dev;
		ret = rga_dma_map_sgt(sgt, buffer, DMA_BIDIRECTIONAL, map_dev);
		if (ret < 0) {
			rga_err("%s core[%d] map phys_addr error!, phys_addr = 0x%llx\n",
				 __func__, scheduler->core,
				(unsigned long long)phys_addr);
			goto free_dma_buffer;
		}

		buffer->iova = buffer->dma_addr;
		vfree(pages);
	}

	internal_buffer->dma_buffer = buffer;
	internal_buffer->mm_flag = mm_flag;
	internal_buffer->phys_addr = phys_addr;
	internal_buffer->size = buffer ? buffer->size : buffer_size;
	internal_buffer->scheduler = scheduler;

	return 0;

free_dma_buffer:
	kfree(buffer);
free_sgt:
	rga_free_sgt(&sgt);
free_pages:
	vfree(pages);

	return ret;
}

static int rga_mm_unmap_buffer(struct rga_internal_buffer *internal_buffer)
{
	switch (internal_buffer->type) {
	case RGA_DMA_BUFFER:
	case RGA_DMA_BUFFER_PTR:
		rga_mm_unmap_dma_buffer(internal_buffer);
		break;
	case RGA_VIRTUAL_ADDRESS:
		rga_mm_unmap_virt_addr(internal_buffer);
		break;
	case RGA_PHYSICAL_ADDRESS:
		rga_mm_unmap_phys_addr(internal_buffer);
		break;
	default:
		rga_err("Illegal external buffer!\n");
		return -EFAULT;
	}

	return 0;
}

static int rga_mm_map_buffer(struct rga_external_buffer *external_buffer,
			     struct rga_internal_buffer *internal_buffer,
			     struct rga_job *job, int write_flag)
{
	int ret;

	memcpy(&internal_buffer->memory_parm, &external_buffer->memory_parm,
	       sizeof(internal_buffer->memory_parm));

	switch (external_buffer->type) {
	case RGA_DMA_BUFFER:
	case RGA_DMA_BUFFER_PTR:
		internal_buffer->type = external_buffer->type;

		ret = rga_mm_map_dma_buffer(external_buffer, internal_buffer, job);
		if (ret < 0)
			return ret;

		internal_buffer->mm_flag |= RGA_MEM_NEED_USE_IOMMU;
		break;
	case RGA_VIRTUAL_ADDRESS:
		internal_buffer->type = RGA_VIRTUAL_ADDRESS;

		ret = rga_mm_map_virt_addr(external_buffer, internal_buffer, job, write_flag);
		if (ret < 0)
			return ret;

		internal_buffer->mm_flag |= RGA_MEM_NEED_USE_IOMMU;
		break;
	case RGA_PHYSICAL_ADDRESS:
		internal_buffer->type = RGA_PHYSICAL_ADDRESS;

		ret = rga_mm_map_phys_addr(external_buffer, internal_buffer, job);
		if (ret < 0)
			return ret;

		internal_buffer->mm_flag |= RGA_MEM_NEED_USE_IOMMU;
		break;
	default:
		if (job)
			rga_job_err(job, "Illegal external buffer!\n");
		else
			rga_err("Illegal external buffer!\n");

		return -EFAULT;
	}

	return 0;
}

static void rga_mm_kref_release_buffer(struct kref *ref)
{
	struct rga_internal_buffer *internal_buffer;
	struct rga_mm *mm = rga_drvdata->mm;

	internal_buffer = container_of(ref, struct rga_internal_buffer, refcount);
	idr_remove(&mm->memory_idr, internal_buffer->handle);
	mm->buffer_count--;
	mutex_unlock(&mm->lock);

	rga_mm_unmap_buffer(internal_buffer);
	kfree(internal_buffer);

	mutex_lock(&mm->lock);
}

/* Force release the current internal_buffer from the IDR. */
static void rga_mm_force_releaser_buffer(struct rga_internal_buffer *buffer)
{
	struct rga_mm *mm = rga_drvdata->mm;

	WARN_ON(!mutex_is_locked(&mm->lock));

	idr_remove(&mm->memory_idr, buffer->handle);
	mm->buffer_count--;

	rga_mm_unmap_buffer(buffer);
	kfree(buffer);
}

/*
 * Called at driver close to release the memory's handle references.
 */
static int rga_mm_buffer_destroy_for_idr(int id, void *ptr, void *data)
{
	struct rga_internal_buffer *internal_buffer = ptr;

	rga_mm_force_releaser_buffer(internal_buffer);

	return 0;
}

static struct rga_internal_buffer *
rga_mm_lookup_external(struct rga_mm *mm_session,
		       struct rga_external_buffer *external_buffer,
		       struct mm_struct *current_mm,
		       struct rga_session *session)
{
	int id;
	struct dma_buf *dma_buf = NULL;
	struct rga_internal_buffer *temp_buffer = NULL;
	struct rga_internal_buffer *output_buffer = NULL;

	WARN_ON(!mutex_is_locked(&mm_session->lock));

	switch (external_buffer->type) {
	case RGA_DMA_BUFFER:
		dma_buf = dma_buf_get((int)external_buffer->memory);
		if (IS_ERR(dma_buf))
			return (struct rga_internal_buffer *)dma_buf;

		/*
		 * opi5: never share another session's buffer; its
		 * session's exit used to free it under this one.
		 */
		idr_for_each_entry(&mm_session->memory_idr, temp_buffer, id) {
			if (temp_buffer->dma_buffer == NULL ||
			    temp_buffer->session != session)
				continue;

			if (temp_buffer->dma_buffer[0].dma_buf == dma_buf) {
				output_buffer = temp_buffer;
				break;
			}
		}

		dma_buf_put(dma_buf);
		break;
	case RGA_VIRTUAL_ADDRESS:
		idr_for_each_entry(&mm_session->memory_idr, temp_buffer, id) {
			if (temp_buffer->virt_addr == NULL ||
			    temp_buffer->session != session)
				continue;

			if (temp_buffer->virt_addr->addr == external_buffer->memory) {
				if (temp_buffer->current_mm == current_mm) {
					output_buffer = temp_buffer;
					break;
				}

				continue;
			}
		}

		break;
	case RGA_PHYSICAL_ADDRESS:
		idr_for_each_entry(&mm_session->memory_idr, temp_buffer, id) {
			if (temp_buffer->session != session)
				continue;
			if (temp_buffer->phys_addr == external_buffer->memory) {
				output_buffer = temp_buffer;
				break;
			}
		}

		break;
	case RGA_DMA_BUFFER_PTR:
		idr_for_each_entry(&mm_session->memory_idr, temp_buffer, id) {
			if (temp_buffer->dma_buffer == NULL ||
			    temp_buffer->session != session)
				continue;

			if ((unsigned long)temp_buffer->dma_buffer[0].dma_buf ==
			    external_buffer->memory) {
				output_buffer = temp_buffer;
				break;
			}
		}

		break;

	default:
		rga_err("Illegal external buffer!\n");
		return NULL;
	}

	return output_buffer;
}

struct rga_internal_buffer *rga_mm_lookup_handle(struct rga_mm *mm_session, uint32_t handle)
{
	struct rga_internal_buffer *output_buffer;

	WARN_ON(!mutex_is_locked(&mm_session->lock));

	output_buffer = idr_find(&mm_session->memory_idr, handle);

	return output_buffer;
}

int rga_mm_lookup_flag(struct rga_mm *mm_session, uint64_t handle)
{
	struct rga_internal_buffer *output_buffer;

	output_buffer = rga_mm_lookup_handle(mm_session, handle);
	if (output_buffer == NULL) {
		rga_err("This handle[%ld] is illegal.\n", (unsigned long)handle);
		return -EINVAL;
	}

	return output_buffer->mm_flag;
}

dma_addr_t rga_mm_lookup_iova(struct rga_internal_buffer *buffer)
{
	if (rga_mm_is_invalid_dma_buffer(buffer->dma_buffer))
		return DMA_MAPPING_ERROR;

	return buffer->dma_buffer->iova + buffer->dma_buffer->offset;
}

struct sg_table *rga_mm_lookup_sgt(struct rga_internal_buffer *buffer)
{
	if (rga_mm_is_invalid_dma_buffer(buffer->dma_buffer))
		return NULL;

	return buffer->dma_buffer->sgt;
}

static void rga_mm_dump_shadow_page(struct rga_internal_buffer *dump_buffer)
{
	struct rga_virt_addr *virt_addr;
	struct rga_shadow_node *shadow;

	virt_addr = dump_buffer->virt_addr;

	rga_buf_log(dump_buffer, "shadow_page active, head = %d, tail = %d\n",
			virt_addr->shadow_head, virt_addr->shadow_tail);

	list_for_each_entry(shadow, &virt_addr->shadow_list, node)
		rga_buf_log(dump_buffer,
			"shadow_page[%d], offset = %zu, len = %zu\n",
			shadow->page_idx, shadow->offset, shadow->len);
}

void rga_mm_dump_buffer(struct rga_internal_buffer *dump_buffer)
{
	rga_buf_log(dump_buffer, "type = %s, refcount = %d mm_flag = 0x%x, size = %ld\n",
		rga_get_memory_type_str(dump_buffer->type),
		kref_read(&dump_buffer->refcount),
		dump_buffer->mm_flag,
		dump_buffer->size);

	switch (dump_buffer->type) {
	case RGA_DMA_BUFFER:
	case RGA_DMA_BUFFER_PTR:
		if (rga_mm_is_invalid_dma_buffer(dump_buffer->dma_buffer))
			break;

		rga_buf_log(dump_buffer, "dma_buf = %p\n",
			dump_buffer->dma_buffer->dma_buf);
		rga_buf_log(dump_buffer, "iova = 0x%lx, dma_addr = 0x%lx, offset = 0x%lx, sgt = %p, size = %ld, map_core = 0x%x\n",
			(unsigned long)dump_buffer->dma_buffer->iova,
			(unsigned long)dump_buffer->dma_buffer->dma_addr,
			(unsigned long)dump_buffer->dma_buffer->offset,
			dump_buffer->dma_buffer->sgt,
			dump_buffer->dma_buffer->size,
			dump_buffer->scheduler->core);

		if (dump_buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS)
			rga_log("is contiguous, pa = 0x%lx\n",
				(unsigned long)dump_buffer->phys_addr);
		break;
	case RGA_VIRTUAL_ADDRESS:
		if (dump_buffer->virt_addr == NULL)
			break;

		rga_buf_log(dump_buffer, "va = 0x%lx, pages = %p, size = %ld\n",
			(unsigned long)dump_buffer->virt_addr->addr,
			dump_buffer->virt_addr->pages,
			dump_buffer->virt_addr->size);

		if (rga_mm_is_invalid_dma_buffer(dump_buffer->dma_buffer))
			break;

		rga_buf_log(dump_buffer, "iova = 0x%lx, dma_addr = 0x%lx, offset = 0x%lx, sgt = %p, size = %ld, map_core = 0x%x\n",
			(unsigned long)dump_buffer->dma_buffer->iova,
			(unsigned long)dump_buffer->dma_buffer->dma_addr,
			(unsigned long)dump_buffer->dma_buffer->offset,
			dump_buffer->dma_buffer->sgt,
			dump_buffer->dma_buffer->size,
			dump_buffer->scheduler->core);

		if (dump_buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS)
			rga_buf_log(dump_buffer, "is contiguous, pa = 0x%lx\n",
				(unsigned long)dump_buffer->phys_addr);

		if (rga_shadow_active(dump_buffer->virt_addr))
			rga_mm_dump_shadow_page(dump_buffer);

		break;
	case RGA_PHYSICAL_ADDRESS:
		rga_buf_log(dump_buffer, "pa = 0x%lx\n", (unsigned long)dump_buffer->phys_addr);

		if (rga_mm_is_invalid_dma_buffer(dump_buffer->dma_buffer))
			break;

		rga_buf_log(dump_buffer, "iova = 0x%lx, dma_addr = 0x%lx, offset = 0x%lx, size = %ld, map_core = 0x%x\n",
			(unsigned long)dump_buffer->dma_buffer->iova,
			(unsigned long)dump_buffer->dma_buffer->dma_addr,
			(unsigned long)dump_buffer->dma_buffer->offset,
			dump_buffer->dma_buffer->size,
			dump_buffer->scheduler->core);
		break;
	default:
		rga_buf_err(dump_buffer, "Illegal buffer! type= %d\n", dump_buffer->type);
		break;
	}
}

static int rga_mm_set_mmu_flag(struct rga_job *job)
{
	struct rga_mmu_t *mmu_info;
	int src_mmu_en;
	int src1_mmu_en;
	int dst_mmu_en;
	int els_mmu_en;

	src_mmu_en = rga_mm_image_needs_mmu(job, &job->src_buffer);
	src1_mmu_en = rga_mm_image_needs_mmu(job, &job->src1_buffer);
	dst_mmu_en = rga_mm_image_needs_mmu(job, &job->dst_buffer);
	els_mmu_en = rga_mm_image_needs_mmu(job, &job->els_buffer);

	mmu_info = &job->rga_command_base.mmu_info;
	memset(mmu_info, 0x0, sizeof(*mmu_info));
	if (src_mmu_en)
		mmu_info->mmu_flag |= (0x1 << 8);
	if (src1_mmu_en)
		mmu_info->mmu_flag |= (0x1 << 9);
	if (dst_mmu_en)
		mmu_info->mmu_flag |= (0x1 << 10);
	if (els_mmu_en)
		mmu_info->mmu_flag |= (0x1 << 11);

	if (mmu_info->mmu_flag & (0xf << 8)) {
		mmu_info->mmu_flag |= 1;
		mmu_info->mmu_flag |= 1 << 31;
		mmu_info->mmu_en  = 1;
	}

	return 0;
}

static int rga_mm_sgt_to_page_table(struct sg_table *sg,
				    uint32_t *page_table,
				    int32_t pageCount,
				    int32_t use_dma_address)
{
	uint32_t i;
	unsigned long Address;
	uint32_t mapped_size = 0;
	uint32_t len;
	struct scatterlist *sgl = sg->sgl;
	uint32_t sg_num = 0;
	uint32_t break_flag = 0;

	do {
		/*
		 *   The length of each sgl is expected to be obtained here, not
		 * the length of the entire dma_buf, so sg_dma_len() is not used.
		 */
		len = (sgl->length + (PAGE_SIZE - 1)) >> PAGE_SHIFT;

		if (use_dma_address)
			/*
			 *   The fd passed by user space gets sg through
			 * dma_buf_map_attachment, so dma_address can
			 * be use here.
			 *   When the mapped device does not have iommu, it will
			 * return the first address of the real physical page
			 * when it meets the requirements of the current device,
			 * and will trigger swiotlb when it does not meet the
			 * requirements to obtain a software-mapped physical
			 * address that is mapped to meet the device address
			 * requirements.
			 */
			Address = sg_dma_address(sgl);
		else
			Address = sg_phys(sgl);

		Address &= PAGE_MASK;

		for (i = 0; i < len; i++) {
			if (mapped_size + i >= pageCount) {
				break_flag = 1;
				break;
			}
			page_table[mapped_size + i] = (uint32_t)(Address + (i << PAGE_SHIFT));
		}
		if (break_flag)
			break;
		mapped_size += len;
		sg_num += 1;
	} while ((sgl = sg_next(sgl)) && (mapped_size < pageCount) && (sg_num < sg->orig_nents));

	return 0;
}

static int rga_mm_set_mmu_base(struct rga_job *job,
			       struct rga_img_info_t *img,
			       struct rga_job_buffer *job_buf)
{
	int ret;
	int yrgb_count = 0;
	int uv_count = 0;
	int v_count = 0;
	int page_count = 0;
	int order = 0;
	uint32_t *page_table = NULL;
	struct sg_table *sgt = NULL;

	int img_size, yrgb_size, uv_size, v_size;
	int img_offset = 0;
	int yrgb_offset = 0;
	int uv_offset = 0;
	int v_offset = 0;

	img_size = rga_image_size_cal(img->vir_w, img->vir_h, img->format,
				      &yrgb_size, &uv_size, &v_size);
	if (img_size <= 0) {
		rga_job_err(job, "Image size cal error! width = %d, height = %d, format = %s\n",
			img->vir_w, img->vir_h, rga_get_format_name(img->format));
		return -EINVAL;
	}

	/* using third-address */
	if (job_buf->uv_addr) {
		if (job_buf->y_addr->virt_addr != NULL)
			yrgb_offset = job_buf->y_addr->virt_addr->offset;
		if (job_buf->uv_addr->virt_addr != NULL)
			uv_offset = job_buf->uv_addr->virt_addr->offset;
		if (job_buf->v_addr != NULL && job_buf->v_addr->virt_addr != NULL)
			v_offset = job_buf->v_addr->virt_addr->offset;

		yrgb_count = RGA_GET_PAGE_COUNT(yrgb_size + yrgb_offset);
		uv_count = RGA_GET_PAGE_COUNT(uv_size + uv_offset);
		/* opi5: two-plane formats may leave it out. */
		if (job_buf->v_addr != NULL)
			v_count = RGA_GET_PAGE_COUNT(v_size + v_offset);
		page_count = yrgb_count + uv_count + v_count;

		if (page_count <= 0) {
			rga_job_err(job, "page count cal error! yrba = %d, uv = %d, v = %d\n",
				yrgb_count, uv_count, v_count);
			return -EFAULT;
		}

		if (job->flags & RGA_JOB_USE_HANDLE) {
			page_table = (uint32_t *)rga_get_free_pages(GFP_KERNEL | GFP_DMA32,
				&order, page_count * sizeof(uint32_t *));
			if (page_table == NULL) {
				rga_job_err(job, "%s can not alloc pages for page_table, order = %d\n",
					__func__, order);
				return -ENOMEM;
			}
		} else {
			mutex_lock(&rga_drvdata->lock);

			page_table = rga_mmu_buf_get(rga_drvdata->mmu_base, page_count);
			if (page_table == NULL) {
				rga_err("mmu_buf get error!\n");
				mutex_unlock(&rga_drvdata->lock);
				return -EFAULT;
			}

			mutex_unlock(&rga_drvdata->lock);
		}

		sgt = rga_mm_lookup_sgt(job_buf->y_addr);
		if (sgt == NULL) {
			rga_job_err(job, "rga2 cannot get sgt from internal buffer!\n");
			ret = -EINVAL;
			goto err_free_page_table;
		}
		rga_mm_sgt_to_page_table(sgt, page_table, yrgb_count, false);

		sgt = rga_mm_lookup_sgt(job_buf->uv_addr);
		if (sgt == NULL) {
			rga_job_err(job, "rga2 cannot get sgt from internal buffer!\n");
			ret = -EINVAL;
			goto err_free_page_table;
		}
		rga_mm_sgt_to_page_table(sgt, page_table + yrgb_count, uv_count, false);

		if (job_buf->v_addr != NULL) {
			sgt = rga_mm_lookup_sgt(job_buf->v_addr);
			if (sgt == NULL) {
				rga_job_err(job, "rga2 cannot get sgt from internal buffer!\n");
				ret = -EINVAL;
				goto err_free_page_table;
			}
			rga_mm_sgt_to_page_table(sgt, page_table + yrgb_count + uv_count, v_count, false);
		}

		img->yrgb_addr = yrgb_offset;
		img->uv_addr = (yrgb_count << PAGE_SHIFT) + uv_offset;
		img->v_addr = ((yrgb_count + uv_count) << PAGE_SHIFT) + v_offset;
	} else {
		if (job_buf->addr->virt_addr != NULL)
			img_offset = job_buf->addr->virt_addr->offset;

		page_count = RGA_GET_PAGE_COUNT(img_size + img_offset);
		if (page_count < 0) {
			rga_job_err(job, "page count cal error! yrba = %d, uv = %d, v = %d\n",
				yrgb_count, uv_count, v_count);
			return -EFAULT;
		}

		if (job->flags & RGA_JOB_USE_HANDLE) {
			page_table = (uint32_t *)rga_get_free_pages(GFP_KERNEL | GFP_DMA32,
				&order, page_count * sizeof(uint32_t *));
			if (page_table == NULL) {
				rga_job_err(job, "%s can not alloc pages for page_table, order = %d\n",
					__func__, order);
				return -ENOMEM;
			}
		} else {
			mutex_lock(&rga_drvdata->lock);

			page_table = rga_mmu_buf_get(rga_drvdata->mmu_base, page_count);
			if (page_table == NULL) {
				rga_job_err(job, "mmu_buf get error!\n");
				mutex_unlock(&rga_drvdata->lock);
				return -EFAULT;
			}

			mutex_unlock(&rga_drvdata->lock);
		}

		sgt = rga_mm_lookup_sgt(job_buf->addr);
		if (sgt == NULL) {
			rga_job_err(job, "rga2 cannot get sgt from internal buffer!\n");
			ret = -EINVAL;
			goto err_free_page_table;
		}
		rga_mm_sgt_to_page_table(sgt, page_table, page_count, false);

		img->yrgb_addr = img_offset;
		rga_convert_addr(img, false);
	}

	job_buf->page_table = page_table;
	job_buf->order = order;
	job_buf->page_count = page_count;

	return 0;

err_free_page_table:
	if (job->flags & RGA_JOB_USE_HANDLE)
		free_pages((unsigned long)page_table, order);
	return ret;
}

static int rga_mm_sync_dma_sg_for_device(struct rga_internal_buffer *buffer,
					 struct rga_job *job,
					 enum dma_data_direction dir)
{
	struct sg_table *sgt;
	struct rga_scheduler_t *scheduler;
	ktime_t timestamp = ktime_get();
	bool has_shadow = rga_shadow_active(buffer->virt_addr);

	scheduler = buffer->scheduler;
	if (scheduler == NULL) {
		rga_job_err(job, "%s(%d), failed to get scheduler, core = 0x%x\n",
			__func__, __LINE__, job->core);
		return -EFAULT;
	}

	if (has_shadow && (dir == DMA_TO_DEVICE || dir == DMA_BIDIRECTIONAL))
		rga_shadow_copy_to_shadow(buffer->virt_addr);

	if (buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS) {
		if (scheduler->data->mmu == RGA_IOMMU) {
			dma_addr_t iova = rga_mm_lookup_iova(buffer);

			if (dma_mapping_error(buffer->dma_buffer->map_dev, iova)) {
				rga_job_err(job, "invalid iova for dma-buffer with IOMMU device!\n");
				return -EFAULT;
			}

			dma_sync_single_for_device(buffer->dma_buffer->map_dev,
				iova, buffer->size, dir);
		} else {
			dma_sync_single_for_device(scheduler->dev,
				buffer->phys_addr, buffer->size, dir);
		}
	} else {
		sgt = rga_mm_lookup_sgt(buffer);
		if (sgt == NULL) {
			rga_job_err(job, "%s(%d), failed to get sgt, core = 0x%x\n",
				__func__, __LINE__, job->core);
			return -EINVAL;
		}

		dma_sync_sg_for_device(scheduler->dev, sgt->sgl, sgt->orig_nents, dir);
	}

	if (DEBUGGER_EN(TIME))
		rga_job_log(job, "handle[%d], %s, flush CPU cache for device cost %lld us\n",
			buffer->handle, rga_get_dma_data_direction_str(dir),
			ktime_us_delta(ktime_get(), timestamp));

	return 0;
}

static int rga_mm_sync_dma_sg_for_cpu(struct rga_internal_buffer *buffer,
				      struct rga_job *job,
				      enum dma_data_direction dir)
{
	struct sg_table *sgt;
	struct rga_scheduler_t *scheduler;
	ktime_t timestamp = ktime_get();
	bool has_shadow = rga_shadow_active(buffer->virt_addr);

	scheduler = buffer->scheduler;
	if (scheduler == NULL) {
		rga_job_err(job, "%s(%d), failed to get scheduler, core = 0x%x\n",
			__func__, __LINE__, job->core);
		return -EFAULT;
	}

	if (buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS) {
		if (scheduler->data->mmu == RGA_IOMMU) {
			dma_addr_t iova = rga_mm_lookup_iova(buffer);

			if (dma_mapping_error(buffer->dma_buffer->map_dev, iova)) {
				rga_job_err(job, "invalid iova for dma-buffer with IOMMU device!\n");
				return -EFAULT;
			}

			dma_sync_single_for_cpu(buffer->dma_buffer->map_dev,
				iova, buffer->size, dir);
		} else {
			dma_sync_single_for_cpu(scheduler->dev,
				buffer->phys_addr, buffer->size, dir);
		}
	} else {
		sgt = rga_mm_lookup_sgt(buffer);
		if (sgt == NULL) {
			rga_job_err(job, "%s(%d), failed to get sgt, core = 0x%x\n",
				__func__, __LINE__, job->core);
			return -EINVAL;
		}

		dma_sync_sg_for_cpu(scheduler->dev, sgt->sgl, sgt->orig_nents, dir);
	}

	if (has_shadow && (dir == DMA_FROM_DEVICE || dir == DMA_BIDIRECTIONAL))
		rga_shadow_copy_from_shadow(buffer->virt_addr);

	if (DEBUGGER_EN(TIME))
		rga_job_log(job, "handle[%d], %s, flush CPU cache for CPU cost %lld us\n",
			buffer->handle, rga_get_dma_data_direction_str(dir),
			ktime_us_delta(ktime_get(), timestamp));

	return 0;
}

static int rga_mm_get_buffer_info(struct rga_job *job,
				  struct rga_internal_buffer *internal_buffer,
				  uint64_t *channel_addr)
{
	uint64_t addr;

	switch (job->scheduler->data->mmu) {
	case RGA_IOMMU:
		if (rga_mm_is_invalid_dma_buffer(internal_buffer->dma_buffer)) {
			rga_job_err(job,
				"core[%d] handle[%d] lookup buffer_type[0x%x] iova error!\n",
				job->core, internal_buffer->handle, internal_buffer->type);
			return -EINVAL;
		}

		addr = rga_mm_lookup_iova(internal_buffer);
		if (dma_mapping_error(internal_buffer->dma_buffer->map_dev, (dma_addr_t)addr)) {
			rga_job_err(job, "invalid iova for dma-buffer with IOMMU device!\n");
			return -EFAULT;
		}

		break;
	case RGA_MMU:
	default:
		if (internal_buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS) {
			addr = internal_buffer->phys_addr;
			break;
		}

		switch (internal_buffer->type) {
		case RGA_DMA_BUFFER:
		case RGA_DMA_BUFFER_PTR:
			addr = 0;
			break;
		case RGA_VIRTUAL_ADDRESS:
			addr = internal_buffer->virt_addr->addr;
			break;
		case RGA_PHYSICAL_ADDRESS:
			addr = internal_buffer->phys_addr;
			break;
		default:
			rga_job_err(job, "Illegal external buffer!\n");
			return -EFAULT;
		}
		break;
	}

	*channel_addr = addr;

	return 0;
}

static int rga_mm_get_buffer(struct rga_mm *mm,
			     struct rga_job *job,
			     uint64_t handle,
			     uint64_t *channel_addr,
			     struct rga_internal_buffer **buf,
			     int require_size,
			     enum dma_data_direction dir)
{
	int ret = 0;
	struct rga_internal_buffer *internal_buffer = NULL;

	if (handle == 0) {
		rga_job_err(job, "No buffer handle can be used!\n");
		return -EFAULT;
	}

	mutex_lock(&mm->lock);
	*buf = rga_mm_lookup_handle(mm, handle);
	if (*buf == NULL) {
		rga_job_err(job, "This handle[%ld] is illegal.\n", (unsigned long)handle);

		mutex_unlock(&mm->lock);
		return -EFAULT;
	}

	internal_buffer = *buf;
	/* opi5: handles are global; use only our own */
	if (job->session && internal_buffer->session != job->session) {
		rga_job_err(job, "handle[%ld] belongs to another session.\n",
			    (unsigned long)handle);
		*buf = NULL;
		mutex_unlock(&mm->lock);
		return -EFAULT;
	}
	kref_get(&internal_buffer->refcount);

	if (DEBUGGER_EN(MM)) {
		rga_job_log(job, "handle[%d] get info:\n", (int)handle);
		rga_mm_dump_buffer(internal_buffer);
	}

	mutex_unlock(&mm->lock);

	/* opi5: the core was chosen earlier, and the handle may be another buffer's by now. */
	if (!rga_mm_check_memory_limit(job->scheduler, internal_buffer->mm_flag)) {
		ret = -EINVAL;
		goto put_internal_buffer;
	}

	ret = rga_mm_get_buffer_info(job, internal_buffer, channel_addr);
	if (ret < 0) {
		rga_job_err(job, "handle[%ld] failed to get internal buffer info!\n",
			(unsigned long)handle);
		goto put_internal_buffer;
	}

	if (internal_buffer->size < require_size) {
		ret = -EINVAL;
		rga_job_err(job, "Only get buffer %ld byte from handle[%ld], but current required %d byte\n",
		       internal_buffer->size, (unsigned long)handle, require_size);

		goto put_internal_buffer;
	}

	if (internal_buffer->mm_flag & RGA_MEM_FORCE_FLUSH_CACHE) {
		/*
		 * Some userspace virtual addresses do not have an
		 * interface for flushing the cache, so it is mandatory
		 * to flush the cache when the virtual address is used.
		 */
		ret = rga_mm_sync_dma_sg_for_device(internal_buffer, job, dir);
		if (ret < 0) {
			rga_job_err(job, "sync sgt for device error!\n");
			goto put_internal_buffer;
		}
	}

	return 0;

put_internal_buffer:
	*buf = NULL;
	mutex_lock(&mm->lock);
	kref_put(&internal_buffer->refcount, rga_mm_kref_release_buffer);
	mutex_unlock(&mm->lock);

	return ret;

}

static void rga_mm_put_buffer(struct rga_mm *mm,
			      struct rga_job *job,
			      struct rga_internal_buffer *internal_buffer,
			      enum dma_data_direction dir)
{
	if (internal_buffer->mm_flag & RGA_MEM_FORCE_FLUSH_CACHE && dir != DMA_NONE)
		if (rga_mm_sync_dma_sg_for_cpu(internal_buffer, job, dir))
			rga_job_err(job, "sync sgt for cpu error!\n");

	if (DEBUGGER_EN(MM)) {
		rga_job_log(job, "handle[%d] put info:\n", (int)internal_buffer->handle);
		rga_mm_dump_buffer(internal_buffer);
	}

	mutex_lock(&mm->lock);
	kref_put(&internal_buffer->refcount, rga_mm_kref_release_buffer);
	mutex_unlock(&mm->lock);
}

static void rga_mm_put_channel_handle_info(struct rga_mm *mm,
					   struct rga_job *job,
					   struct rga_job_buffer *job_buf,
					   enum dma_data_direction dir)
{
	if (job_buf->y_addr)
		rga_mm_put_buffer(mm, job, job_buf->y_addr, dir);
	if (job_buf->uv_addr)
		rga_mm_put_buffer(mm, job, job_buf->uv_addr, dir);
	if (job_buf->v_addr)
		rga_mm_put_buffer(mm, job, job_buf->v_addr, dir);

	if (job_buf->page_table)
		free_pages((unsigned long)job_buf->page_table, job_buf->order);

	memset(job_buf, 0, sizeof(*job_buf));
}

static int rga_mm_get_channel_handle_info(struct rga_mm *mm,
					  struct rga_job *job,
					  struct rga_img_info_t *img,
					  struct rga_job_buffer *job_buf,
					  enum dma_data_direction dir)
{
	int ret = 0;
	uint64_t handle;
	int img_size, yrgb_size, uv_size, v_size;

	img_size = rga_image_size_cal(img->vir_w, img->vir_h, img->format,
				      &yrgb_size, &uv_size, &v_size);
	if (img_size <= 0) {
		rga_job_err(job, "Image size cal error! width = %d, height = %d, format = %s\n",
			img->vir_w, img->vir_h, rga_get_format_name(img->format));
		return -EINVAL;
	}

	/* using third-address */
	if (img->uv_addr > 0) {
		handle = img->yrgb_addr;
		if (handle > 0) {
			ret = rga_mm_get_buffer(mm, job, handle, &img->yrgb_addr,
						&job_buf->y_addr, yrgb_size, dir);
			if (ret < 0) {
				rga_job_err(job, "handle[%llu] Can't get y/rgb address info!\n",
					handle);
				return ret;
			}
		}

		handle = img->uv_addr;
		if (handle > 0) {
			ret = rga_mm_get_buffer(mm, job, handle, &img->uv_addr,
						&job_buf->uv_addr, uv_size, dir);
			if (ret < 0) {
				rga_job_err(job, "handle[%llu] Can't get uv address info!\n", handle);
				return ret;
			}
		}

		handle = img->v_addr;
		if (handle > 0) {
			ret = rga_mm_get_buffer(mm, job, handle, &img->v_addr,
						&job_buf->v_addr, v_size, dir);
			if (ret < 0) {
				rga_job_err(job, "handle[%llu] Can't get uv address info!\n", handle);
				return ret;
			}
		}
	} else {
		handle = img->yrgb_addr;
		if (handle > 0) {
			ret = rga_mm_get_buffer(mm, job, handle, &img->yrgb_addr,
						&job_buf->addr, img_size, dir);
			if (ret < 0) {
				rga_job_err(job, "handle[%llu] Can't get y/rgb address info!\n",
					handle);
				return ret;
			}
		}

		rga_convert_addr(img, false);
	}

	if (job->scheduler->data->mmu == RGA_MMU &&
	    rga_mm_image_needs_mmu(job, job_buf)) {
		ret = rga_mm_set_mmu_base(job, img, job_buf);
		if (ret < 0) {
			rga_job_err(job, "Can't set RGA2 MMU_BASE from handle!\n");
			return ret;
		}
	}

	return 0;
}

static void rga_mm_put_handle_info(struct rga_job *job)
{
	struct rga_mm *mm = rga_drvdata->mm;

	rga_mm_put_channel_handle_info(mm, job, &job->src_buffer, DMA_NONE);
	rga_mm_put_channel_handle_info(mm, job, &job->dst_buffer, DMA_FROM_DEVICE);
	rga_mm_put_channel_handle_info(mm, job, &job->src1_buffer, DMA_NONE);
	rga_mm_put_channel_handle_info(mm, job, &job->els_buffer, DMA_NONE);
}

static int rga_mm_get_handle_info(struct rga_job *job)
{
	int ret = 0;
	struct rga_req *req = NULL;
	struct rga_mm *mm = NULL;
	enum dma_data_direction dir;

	req = &job->rga_command_base;
	mm = rga_drvdata->mm;

	switch (req->render_mode) {
	case BITBLT_MODE:
	case COLOR_PALETTE_MODE:
		if (unlikely(req->src.yrgb_addr <= 0)) {
			rga_job_err(job, "render_mode[0x%x] src0 channel handle[%ld] must is valid!",
				req->render_mode, (unsigned long)req->src.yrgb_addr);
			return -EINVAL;
		}

		if (unlikely(req->dst.yrgb_addr <= 0)) {
			rga_job_err(job, "render_mode[0x%x] dst channel handle[%ld] must is valid!",
				req->render_mode, (unsigned long)req->dst.yrgb_addr);
			return -EINVAL;
		}

		if (req->bsfilter_flag) {
			if (unlikely(req->pat.yrgb_addr <= 0)) {
				rga_job_err(job, "render_mode[0x%x] src1/pat channel handle[%ld] must is valid!",
					req->render_mode, (unsigned long)req->pat.yrgb_addr);
				return -EINVAL;
			}
		}

		break;
	case COLOR_FILL_MODE:
		if (unlikely(req->dst.yrgb_addr <= 0)) {
			rga_job_err(job, "render_mode[0x%x] dst channel handle[%ld] must is valid!",
				req->render_mode, (unsigned long)req->dst.yrgb_addr);
			return -EINVAL;
		}

		break;

	case UPDATE_PALETTE_TABLE_MODE:
	case UPDATE_PATTEN_BUF_MODE:
		if (unlikely(req->pat.yrgb_addr <= 0)) {
			rga_job_err(job, "render_mode[0x%x] lut/pat channel handle[%ld] must is valid!",
				req->render_mode, (unsigned long)req->pat.yrgb_addr);
			return -EINVAL;
		}

		break;
	default:
		rga_job_err(job, "%s, unknown render mode!\n", __func__);
		break;
	}

	if (likely(req->src.yrgb_addr > 0)) {
		ret = rga_mm_get_channel_handle_info(mm, job, &req->src,
						     &job->src_buffer,
						     DMA_TO_DEVICE);
		if (ret < 0) {
			rga_job_err(job, "Can't get src buffer info from handle!\n");
			goto err_put_handle_info;
		}
	}

	if (likely(req->dst.yrgb_addr > 0)) {
		ret = rga_mm_get_channel_handle_info(mm, job, &req->dst,
						     &job->dst_buffer,
						     DMA_TO_DEVICE);
		if (ret < 0) {
			rga_job_err(job, "Can't get dst buffer info from handle!\n");
			goto err_put_handle_info;
		}
	}

	if (likely(req->pat.yrgb_addr > 0)) {

		if (req->render_mode != UPDATE_PALETTE_TABLE_MODE) {
			if (req->bsfilter_flag)
				dir = DMA_BIDIRECTIONAL;
			else
				dir = DMA_TO_DEVICE;

			ret = rga_mm_get_channel_handle_info(mm, job, &req->pat,
							     &job->src1_buffer,
							     dir);
		} else {
			ret = rga_mm_get_channel_handle_info(mm, job, &req->pat,
							     &job->els_buffer,
							     DMA_BIDIRECTIONAL);
		}
		if (ret < 0) {
			rga_job_err(job, "Can't get pat buffer info from handle!\n");
			goto err_put_handle_info;
		}
	}

	rga_mm_set_mmu_flag(job);

	return 0;

err_put_handle_info:
	/* opi5: give back what was taken, or it's never freed. */
	rga_mm_put_handle_info(job);
	return ret;
}

static void rga_mm_put_channel_external_buffer(struct rga_job_buffer *job_buffer)
{
	if (job_buffer->ex_addr->type == RGA_DMA_BUFFER_PTR)
		dma_buf_put((struct dma_buf *)(unsigned long)job_buffer->ex_addr->memory);

	kfree(job_buffer->ex_addr);
	job_buffer->ex_addr = NULL;
}

/* opi5: the images a job maps, by channel, or NULL. Submit gets their fds from this too. */
static void rga_mm_channel_imgs(struct rga_req *req, struct rga_img_info_t *imgs[RGA_CHANNELS])
{
	imgs[RGA_CHANNEL_SRC] = req->render_mode != COLOR_FILL_MODE ? &req->src : NULL;
	imgs[RGA_CHANNEL_DST] = &req->dst;
	imgs[RGA_CHANNEL_SRC1] = req->render_mode != UPDATE_PALETTE_TABLE_MODE &&
				 req->bsfilter_flag ? &req->pat : NULL;
	imgs[RGA_CHANNEL_ELS] = req->render_mode == UPDATE_PALETTE_TABLE_MODE ? &req->pat : NULL;
}

void rga_mm_put_dma_bufs(struct dma_buf *dma_bufs[RGA_CHANNELS])
{
	int ch;

	for (ch = 0; ch < RGA_CHANNELS; ch++) {
		if (dma_bufs[ch])
			dma_buf_put(dma_bufs[ch]);
		dma_bufs[ch] = NULL;
	}
}

int rga_mm_get_dma_bufs(struct rga_req *req, struct dma_buf *dma_bufs[RGA_CHANNELS])
{
	struct rga_img_info_t *imgs[RGA_CHANNELS];
	struct dma_buf *dma_buf;
	int ch;

	if (req->handle_flag & 1 || DEBUGGER_EN(INTERNAL_MODE))
		return 0;

	rga_mm_channel_imgs(req, imgs);
	for (ch = 0; ch < RGA_CHANNELS; ch++) {
		if (!imgs[ch] || !imgs[ch]->yrgb_addr)
			continue;

		dma_buf = imgs[ch]->yrgb_addr > INT_MAX ? ERR_PTR(-EBADF) :
			  dma_buf_get(imgs[ch]->yrgb_addr);
		if (IS_ERR(dma_buf)) {
			rga_err("%s dma_buf_get fail fd[%lu]\n",
				__func__, (unsigned long)imgs[ch]->yrgb_addr);
			rga_mm_put_dma_bufs(dma_bufs);
			return -EINVAL;
		}
		dma_bufs[ch] = dma_buf;
	}

	return 0;
}

static int rga_mm_get_channel_external_buffer(int mmu_flag,
					      struct rga_img_info_t *img_info,
					      struct dma_buf **dma_buf,
					      struct rga_job_buffer *job_buffer)
{
	struct rga_external_buffer *external_buffer = NULL;

	/* Default unsupported multi-planar format */
	external_buffer = kzalloc(sizeof(*external_buffer), GFP_KERNEL);
	if (external_buffer == NULL) {
		rga_err("Cannot alloc job_buffer!\n");
		return -ENOMEM;
	}

	if (img_info->yrgb_addr) {
		/* opi5: got at submit; the job holds it from here */
		if (*dma_buf == NULL) {
			rga_err("%s no dma-buf for fd[%lu]\n",
				__func__, (unsigned long)img_info->yrgb_addr);
			kfree(external_buffer);
			return -EINVAL;
		}

		external_buffer->memory = (unsigned long)*dma_buf;
		external_buffer->type = RGA_DMA_BUFFER_PTR;
		*dma_buf = NULL;
	} else if (mmu_flag && img_info->uv_addr) {
		external_buffer->memory = (uint64_t)img_info->uv_addr;
		external_buffer->type = RGA_VIRTUAL_ADDRESS;
	} else if (img_info->uv_addr) {
		external_buffer->memory = (uint64_t)img_info->uv_addr;
		external_buffer->type = RGA_PHYSICAL_ADDRESS;
	} else {
		kfree(external_buffer);
		return -EINVAL;
	}

	external_buffer->memory_parm.width = img_info->vir_w;
	external_buffer->memory_parm.height = img_info->vir_h;
	external_buffer->memory_parm.format = img_info->format;

	job_buffer->ex_addr = external_buffer;

	return 0;
}

static void rga_mm_put_external_buffer(struct rga_job *job)
{
	if (job->src_buffer.ex_addr)
		rga_mm_put_channel_external_buffer(&job->src_buffer);
	if (job->src1_buffer.ex_addr)
		rga_mm_put_channel_external_buffer(&job->src1_buffer);
	if (job->dst_buffer.ex_addr)
		rga_mm_put_channel_external_buffer(&job->dst_buffer);
	if (job->els_buffer.ex_addr)
		rga_mm_put_channel_external_buffer(&job->els_buffer);
}

static int rga_mm_get_external_buffer(struct rga_job *job)
{
	static const char * const names[RGA_CHANNELS] = { "src0", "dst", "src1", "els" };
	static const int mmu_bits[RGA_CHANNELS] = { 8, 10, 9, 11 };
	struct rga_job_buffer *job_buffers[RGA_CHANNELS] = {
		&job->src_buffer, &job->dst_buffer, &job->src1_buffer, &job->els_buffer,
	};
	struct rga_img_info_t *imgs[RGA_CHANNELS];
	int ch, ret, mmu_flag;

	rga_mm_channel_imgs(&job->rga_command_base, imgs);
	for (ch = 0; ch < RGA_CHANNELS; ch++) {
		if (!imgs[ch])
			continue;

		mmu_flag = (job->rga_command_base.mmu_info.mmu_flag >> mmu_bits[ch]) & 1;
		ret = rga_mm_get_channel_external_buffer(mmu_flag, imgs[ch], &job->dma_bufs[ch],
							 job_buffers[ch]);
		if (ret < 0) {
			rga_job_err(job, "Cannot get %s channel buffer!\n", names[ch]);
			rga_mm_put_external_buffer(job);
			return ret;
		}
	}

	return 0;
}

static void rga_mm_kept_release(struct kref *ref)
{
	struct rga_internal_buffer *buffer = container_of(ref, struct rga_internal_buffer, refcount);

	rga_mm_unmap_buffer(buffer);
	kfree(buffer);
}

static void rga_mm_kept_put_list(struct list_head *list)
{
	struct rga_internal_buffer *buffer, *next;

	list_for_each_entry_safe(buffer, next, list, kept_link) {
		list_del(&buffer->kept_link);
		kref_put(&buffer->refcount, rga_mm_kept_release);
	}
}

/*
 * The session's kept mapping of this dma-buf for the job's core, with a
 * reference for the job, or NULL. Drops kept mappings nothing needs.
 */
static struct rga_internal_buffer *rga_mm_kept_get(struct rga_job *job, struct dma_buf *dma_buf,
						   unsigned long size)
{
	struct rga_session *session = job->session;
	struct device *map_dev = rga_mm_map_dev(job->scheduler);
	struct rga_internal_buffer *buffer, *next, *found = NULL;
	int position = 1;		/* 0 is for the one this job uses, */
	unsigned long bytes = size;	/* whose size counts first */
	LIST_HEAD(drop);

	mutex_lock(&session->kept_lock);
	list_for_each_entry_safe(buffer, next, &session->kept, kept_link) {
		struct rga_dma_buffer *dma = buffer->dma_buffer;

		if (!found && dma->dma_buf == dma_buf && dma->map_dev == map_dev) {
			kref_get(&buffer->refcount);
			list_move(&buffer->kept_link, &session->kept);
			found = buffer;
		} else if (rga_mm_kept_drop(kref_read(&buffer->refcount),
					    file_count(dma->dma_buf->file), position,
					    bytes + buffer->size)) {
			list_move(&buffer->kept_link, &drop);
		} else {
			position++;
			bytes += buffer->size;
		}
	}
	mutex_unlock(&session->kept_lock);

	rga_mm_kept_put_list(&drop);
	return found;
}

static void rga_mm_kept_add(struct rga_job *job, struct rga_internal_buffer *buffer)
{
	struct rga_session *session = job->session;

	kref_init(&buffer->refcount);	/* the session's */
	kref_get(&buffer->refcount);	/* the job's */
	buffer->kept = true;

	mutex_lock(&session->kept_lock);
	list_add(&buffer->kept_link, &session->kept);
	mutex_unlock(&session->kept_lock);
}

/* A running job keeps its own reference until it's done. */
void rga_mm_session_drop_kept(struct rga_session *session)
{
	LIST_HEAD(drop);

	mutex_lock(&session->kept_lock);
	list_splice_init(&session->kept, &drop);
	mutex_unlock(&session->kept_lock);

	rga_mm_kept_put_list(&drop);
}

static void rga_mm_job_buffer_free(struct rga_internal_buffer *buffer)
{
	if (buffer->kept) {
		kref_put(&buffer->refcount, rga_mm_kept_release);
		return;
	}

	rga_mm_unmap_buffer(buffer);
	kfree(buffer);
}

static void rga_mm_unmap_channel_job_buffer(struct rga_job *job,
					    struct rga_job_buffer *job_buffer,
					    enum dma_data_direction dir)
{
	if (job_buffer->addr->mm_flag & RGA_MEM_FORCE_FLUSH_CACHE && dir != DMA_NONE)
		if (rga_mm_sync_dma_sg_for_cpu(job_buffer->addr, job, dir))
			rga_job_err(job, "sync sgt for cpu error!\n");

	if (DEBUGGER_EN(MM)) {
		rga_job_log(job, "unmap buffer:\n");
		rga_mm_dump_buffer(job_buffer->addr);
	}

	rga_mm_job_buffer_free(job_buffer->addr);
	job_buffer->addr = NULL;

	job_buffer->page_table = NULL;
}

/* The job's mapping of a buffer on its core: the session's kept one, if it can keep it. */
static struct rga_internal_buffer *rga_mm_job_mapping(struct rga_job *job,
						      struct rga_external_buffer *ex_addr,
						      int write_flag)
{
	int ret;
	struct rga_internal_buffer *buffer = NULL;
	/* Not RGA2's: without an IOMMU, a kept mapping would hold swiotlb bounce buffers. */
	bool keep = READ_ONCE(keep_mappings) && job->session && ex_addr->type == RGA_DMA_BUFFER_PTR &&
		    job->scheduler->data->mmu == RGA_IOMMU;

	if (keep) {
		int size = rga_mm_external_size(ex_addr);

		buffer = rga_mm_kept_get(job, (struct dma_buf *)(unsigned long)ex_addr->memory,
					 size > 0 ? size : 0);
		/* Too small for this image: map it afresh, which says so. */
		if (buffer && (size <= 0 || buffer->size < size)) {
			rga_mm_job_buffer_free(buffer);
			buffer = NULL;
			keep = false;
		}
		if (buffer)
			return buffer;
	}

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (buffer == NULL) {
		rga_job_err(job, "%s alloc internal_buffer error!\n", __func__);
		return ERR_PTR(-ENOMEM);
	}

	ret = rga_mm_map_buffer(ex_addr, buffer, job, write_flag);
	if (ret < 0) {
		rga_job_err(job, "job buffer map failed!\n");
		kfree(buffer);
		return ERR_PTR(ret);
	}

	buffer->session = job->session;
	if (keep)
		rga_mm_kept_add(job, buffer);

	return buffer;
}

bool rga_mm_job_above_4g(struct rga_job *job, struct rga_scheduler_t *map_scheduler)
{
	struct rga_scheduler_t *scheduler = job->scheduler;
	struct rga_img_info_t *imgs[RGA_CHANNELS];
	struct rga_internal_buffer *buffer;
	bool above = false;
	int ch;

	rga_mm_channel_imgs(&job->rga_command_base, imgs);
	job->scheduler = map_scheduler;

	for (ch = 0; ch < RGA_CHANNELS && !above; ch++) {
		struct rga_external_buffer ex_addr = {
			.memory = (unsigned long)job->dma_bufs[ch],
			.type = RGA_DMA_BUFFER_PTR,
		};

		if (!job->dma_bufs[ch] || !imgs[ch])
			continue;

		ex_addr.memory_parm.width = imgs[ch]->vir_w;
		ex_addr.memory_parm.height = imgs[ch]->vir_h;
		ex_addr.memory_parm.format = imgs[ch]->format;

		/* If it can't be mapped, the job's own mapping says why. */
		buffer = rga_mm_job_mapping(job, &ex_addr, false);
		if (IS_ERR(buffer))
			continue;

		above = !(buffer->mm_flag & RGA_MEM_UNDER_4G);
		rga_mm_job_buffer_free(buffer);
	}

	job->scheduler = scheduler;
	return above;
}

static int rga_mm_map_channel_job_buffer(struct rga_job *job,
					 struct rga_img_info_t *img,
					 struct rga_job_buffer *job_buffer,
					 enum dma_data_direction dir,
					 int write_flag)
{
	int ret;
	struct rga_internal_buffer *buffer = NULL;
	struct rga_external_buffer *ex_addr = job_buffer->ex_addr;

	ret = rga_mm_check_phys(ex_addr, job->session);
	if (ret < 0)
		return ret;

	buffer = rga_mm_job_mapping(job, ex_addr, write_flag);
	if (IS_ERR(buffer))
		return PTR_ERR(buffer);

	if (DEBUGGER_EN(MM)) {
		rga_job_log(job, "map buffer:\n");
		rga_mm_dump_buffer(buffer);
	}

	ret = rga_mm_get_buffer_info(job, buffer, &img->yrgb_addr);
	if (ret < 0) {
		rga_job_err(job, "Failed to get internal buffer info!\n");
		goto error_unmap_buffer;
	}

	if (buffer->mm_flag & RGA_MEM_FORCE_FLUSH_CACHE) {
		ret = rga_mm_sync_dma_sg_for_device(buffer, job, dir);
		if (ret < 0) {
			rga_job_err(job, "sync sgt for device error!\n");
			goto error_unmap_buffer;
		}
	}

	rga_convert_addr(img, false);

	job_buffer->addr = buffer;

	if (job->scheduler->data->mmu == RGA_MMU &&
	    rga_mm_is_need_mmu(job, job_buffer->addr)) {
		ret = rga_mm_set_mmu_base(job, img, job_buffer);
		if (ret < 0) {
			rga_job_err(job, "Can't set RGA2 MMU_BASE!\n");
			job_buffer->addr = NULL;
			goto error_unmap_buffer;
		}
	}

	return 0;

error_unmap_buffer:
	rga_mm_job_buffer_free(buffer);

	return ret;
}

static void rga_mm_unmap_buffer_info(struct rga_job *job)
{
	if (job->src_buffer.addr)
		rga_mm_unmap_channel_job_buffer(job, &job->src_buffer, DMA_NONE);
	if (job->dst_buffer.addr)
		rga_mm_unmap_channel_job_buffer(job, &job->dst_buffer, DMA_FROM_DEVICE);
	if (job->src1_buffer.addr)
		rga_mm_unmap_channel_job_buffer(job, &job->src1_buffer, DMA_NONE);
	if (job->els_buffer.addr)
		rga_mm_unmap_channel_job_buffer(job, &job->els_buffer, DMA_NONE);

	rga_mm_put_external_buffer(job);
}

static int rga_mm_map_buffer_info(struct rga_job *job)
{
	int ret = 0;
	struct rga_req *req = NULL;
	enum dma_data_direction dir;

	ret = rga_mm_get_external_buffer(job);
	if (ret < 0) {
		rga_job_err(job, "failed to get external buffer from job_cmd!\n");
		return ret;
	}

	req = &job->rga_command_base;

	if (likely(job->src_buffer.ex_addr)) {
		ret = rga_mm_map_channel_job_buffer(job, &req->src,
						    &job->src_buffer,
						    DMA_TO_DEVICE, false);
		if (ret < 0) {
			rga_job_err(job, "src channel map job buffer failed!");
			goto error_unmap_buffer;
		}
	}

	if (likely(job->dst_buffer.ex_addr)) {
		ret = rga_mm_map_channel_job_buffer(job, &req->dst,
						    &job->dst_buffer,
						    DMA_TO_DEVICE, true);
		if (ret < 0) {
			rga_job_err(job, "dst channel map job buffer failed!");
			goto error_unmap_buffer;
		}
	}

	if (job->src1_buffer.ex_addr) {
		if (req->bsfilter_flag)
			dir = DMA_BIDIRECTIONAL;
		else
			dir = DMA_TO_DEVICE;

		ret = rga_mm_map_channel_job_buffer(job, &req->pat,
						    &job->src1_buffer,
						    dir, false);
		if (ret < 0) {
			rga_job_err(job, "src1 channel map job buffer failed!");
			goto error_unmap_buffer;
		}
	}

	if (job->els_buffer.ex_addr) {
		ret = rga_mm_map_channel_job_buffer(job, &req->pat,
						    &job->els_buffer,
						    DMA_BIDIRECTIONAL, false);
		if (ret < 0) {
			rga_job_err(job, "els channel map job buffer failed!");
			goto error_unmap_buffer;
		}
	}

	rga_mm_set_mmu_flag(job);
	return 0;

error_unmap_buffer:
	rga_mm_unmap_buffer_info(job);

	return ret;
}

static void rga_mm_free_channel_fake_buffer(struct rga_job *job,
					    struct rga_job_buffer *job_buffer,
					    enum dma_data_direction dir)
{
	struct rga_internal_buffer *buffer = job_buffer->addr;

	if (rga_mm_is_invalid_dma_buffer(buffer->dma_buffer))
		return;

	if (DEBUGGER_EN(MM)) {
		rga_job_log(job, "free fake-buffer dump info:\n");
		rga_mm_dump_buffer(buffer);
	}

	rga_dma_free(buffer->dma_buffer);
	kfree(buffer);
	job_buffer->addr = NULL;
}

static int rga_mm_alloc_channel_fake_buffer(struct rga_job *job,
					    struct rga_img_info_t *img,
					    struct rga_job_buffer *job_buffer,
					    enum dma_data_direction dir)
{
	int ret;
	int size;
	uint32_t mm_flag;
	uint64_t phys_addr;
	struct rga_internal_buffer *buffer;
	struct rga_dma_buffer *dma_buf;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (buffer == NULL) {
		rga_job_err(job, "%s alloc internal_buffer error!\n", __func__);
		return -ENOMEM;
	}

	size = rga_image_size_cal(img->vir_w, img->vir_h, img->format,
				  NULL, NULL, NULL);
	dma_buf = rga_dma_alloc_coherent(job->scheduler, size);
	if (dma_buf == NULL) {
		ret = -ENOMEM;
		rga_job_err(job, "%s failed to alloc dma_buf.\n", __func__);
		goto error_free_buffer;
	}

	mm_flag = RGA_MEM_PHYSICAL_CONTIGUOUS | RGA_MEM_UNDER_4G;
	if (job->scheduler->data->mmu != RGA_IOMMU) {
		mm_flag |= RGA_MEM_NEED_USE_IOMMU;
		phys_addr = 0;
	} else {
		phys_addr = dma_buf->dma_addr;
	}

	if (!rga_mm_check_memory_limit(job->scheduler, mm_flag)) {
		rga_job_err(job, "%s scheduler core[%d] unsupported mm_flag[0x%x]!\n",
		       __func__, job->scheduler->core, mm_flag);
		ret = -EINVAL;
		goto error_free_dma_buf;
	}

	buffer->type = RGA_DMA_BUFFER_PTR;
	buffer->size = dma_buf->size - dma_buf->offset;
	buffer->mm_flag = mm_flag;
	buffer->dma_buffer = dma_buf;
	buffer->phys_addr = phys_addr;

	buffer->memory_parm.width = img->vir_w;
	buffer->memory_parm.height = img->vir_h;
	buffer->memory_parm.format = img->format;
	buffer->memory_parm.size = size;

	ret = rga_mm_get_buffer_info(job, buffer, &img->yrgb_addr);
	if (ret < 0)
		goto error_free_dma_buf;

	rga_convert_addr(img, false);

	job_buffer->addr = buffer;

	if (job->scheduler->data->mmu == RGA_MMU &&
	    rga_mm_is_need_mmu(job, job_buffer->addr)) {
		ret = rga_mm_set_mmu_base(job, img, job_buffer);
		if (ret < 0) {
			job_buffer->addr = NULL;
			goto error_free_dma_buf;
		}
	}

	if (DEBUGGER_EN(MM)) {
		rga_job_log(job, "alloc fake-buffer dump info:\n");
		rga_mm_dump_buffer(buffer);
	}

	return 0;

error_free_dma_buf:
	rga_dma_free(dma_buf);

error_free_buffer:
	kfree(buffer);

	return ret;
}

static void rga_mm_free_fake_buffer(struct rga_job *job)
{
	if (job->src_buffer.addr)
		rga_mm_free_channel_fake_buffer(job, &job->src_buffer, DMA_NONE);
	if (job->dst_buffer.addr)
		rga_mm_free_channel_fake_buffer(job, &job->dst_buffer, DMA_FROM_DEVICE);
	if (job->src1_buffer.addr)
		rga_mm_free_channel_fake_buffer(job, &job->src1_buffer, DMA_NONE);
	if (job->els_buffer.addr)
		rga_mm_free_channel_fake_buffer(job, &job->els_buffer, DMA_NONE);
}

static int rga_mm_alloc_fake_buffer(struct rga_job *job)
{
	int ret = 0;
	struct rga_req *req = NULL;
	enum dma_data_direction dir;

	req = &job->rga_command_base;

	if (req->src.yrgb_addr != 0 || req->src.uv_addr != 0) {
		ret = rga_mm_alloc_channel_fake_buffer(job, &req->src,
						       &job->src_buffer, DMA_TO_DEVICE);
		if (ret < 0) {
			rga_job_err(job, "%s src channel map job buffer failed!", __func__);
			goto error_free_fake_buffer;
		}
	}

	if (req->dst.yrgb_addr != 0 || req->dst.uv_addr != 0) {
		ret = rga_mm_alloc_channel_fake_buffer(job, &req->dst,
						       &job->dst_buffer, DMA_TO_DEVICE);
		if (ret < 0) {
			rga_job_err(job, "%s dst channel map job buffer failed!", __func__);
			goto error_free_fake_buffer;
		}
	}

	if (job->rga_command_base.render_mode != UPDATE_PALETTE_TABLE_MODE &&
	    (req->pat.yrgb_addr != 0 || req->pat.uv_addr != 0)) {
		if (req->bsfilter_flag)
			dir = DMA_BIDIRECTIONAL;
		else
			dir = DMA_TO_DEVICE;

		ret = rga_mm_alloc_channel_fake_buffer(job, &req->pat,
						       &job->src1_buffer, dir);
		if (ret < 0) {
			rga_job_err(job, "%s src1 channel map job buffer failed!", __func__);
			goto error_free_fake_buffer;
		}
	} else if (req->pat.yrgb_addr != 0 || req->pat.uv_addr != 0) {
		ret = rga_mm_alloc_channel_fake_buffer(job, &req->pat,
						       &job->els_buffer, DMA_TO_DEVICE);
		if (ret < 0) {
			rga_job_err(job, "%s els channel map job buffer failed!", __func__);
			goto error_free_fake_buffer;
		}
	}

	rga_mm_set_mmu_flag(job);

	return 0;

error_free_fake_buffer:
	rga_mm_free_fake_buffer(job);

	return ret;
}

int rga_mm_map_job_info(struct rga_job *job)
{
	int ret;
	ktime_t timestamp = ktime_get();

	if (job->flags & RGA_JOB_DEBUG_FAKE_BUFFER) {
		ret = rga_mm_alloc_fake_buffer(job);
		if (ret < 0)
			return ret;

		if (DEBUGGER_EN(TIME))
			rga_job_log(job, "alloc fake buffer cost %lld us\n",
				ktime_us_delta(ktime_get(), timestamp));

		job->flags &= ~RGA_JOB_USE_HANDLE;
		job->flags |= RGA_JOB_DEBUG_FAKE_BUFFER;

		return 0;
	}

	if (job->flags & RGA_JOB_USE_HANDLE) {
		ret = rga_mm_get_handle_info(job);
		if (ret < 0) {
			rga_job_err(job, "failed to get buffer from handle\n");
			return ret;
		}

		if (DEBUGGER_EN(TIME))
			rga_job_log(job, "get buffer_handle info cost %lld us\n",
				ktime_us_delta(ktime_get(), timestamp));
	} else {
		ret = rga_mm_map_buffer_info(job);
		if (ret < 0) {
			rga_job_err(job, "failed to map buffer\n");
			return ret;
		}

		if (DEBUGGER_EN(TIME))
			rga_job_log(job, "map buffer cost %lld us\n",
				ktime_us_delta(ktime_get(), timestamp));
	}

	return 0;
}

void rga_mm_unmap_job_info(struct rga_job *job)
{
	ktime_t timestamp = ktime_get();

	if (job->flags & RGA_JOB_DEBUG_FAKE_BUFFER) {
		rga_mm_free_fake_buffer(job);

		if (DEBUGGER_EN(TIME))
			rga_job_log(job, "free fake buffer cost %lld us\n",
				ktime_us_delta(ktime_get(), timestamp));

		return;
	}

	if (job->flags & RGA_JOB_USE_HANDLE) {
		rga_mm_put_handle_info(job);

		if (DEBUGGER_EN(TIME))
			rga_job_log(job, "put buffer_handle info cost %lld us\n",
				ktime_us_delta(ktime_get(), timestamp));
	} else {
		rga_mm_unmap_buffer_info(job);

		if (DEBUGGER_EN(TIME))
			rga_job_log(job, "unmap buffer cost %lld us\n",
				ktime_us_delta(ktime_get(), timestamp));
	}
}

/*
 * rga_mm_import_buffer - Importing external buffer into the RGA driver
 *
 * @external_buffer: [in] Parameters of external buffer
 * @session:         [in] Session of the current process
 *
 * returns:
 * if return value > 0, the buffer import is successful and is the generated
 * buffer-handle, negative error code on failure.
 */
int rga_mm_import_buffer(struct rga_external_buffer *external_buffer,
			 struct rga_session *session)
{
	int ret = 0, new_id;
	struct rga_mm *mm;
	struct rga_internal_buffer *internal_buffer;
	ktime_t timestamp = ktime_get();

	mm = rga_drvdata->mm;
	if (mm == NULL) {
		rga_err("rga mm is null!\n");
		return -EFAULT;
	}

	ret = rga_mm_check_phys(external_buffer, session);
	if (ret < 0)
		return ret;

	mutex_lock(&mm->lock);

	/* first, Check whether to rga_mm */
	internal_buffer = rga_mm_lookup_external(mm, external_buffer, current->mm,
						 session);
	if (!IS_ERR_OR_NULL(internal_buffer)) {
		kref_get(&internal_buffer->refcount);
		internal_buffer->import_count++;

		mutex_unlock(&mm->lock);

		if (DEBUGGER_EN(MM)) {
			rga_buf_log(internal_buffer, "import existing buffer:\n");
			rga_mm_dump_buffer(internal_buffer);
		}

		return internal_buffer->handle;
	}

	mutex_unlock(&mm->lock);

	/* finally, map and cached external_buffer in rga_mm */
	internal_buffer = kzalloc(sizeof(struct rga_internal_buffer), GFP_KERNEL);
	if (internal_buffer == NULL) {
		rga_err("%s alloc internal_buffer error!\n", __func__);
		return -ENOMEM;
	}

	ret = rga_mm_map_buffer(external_buffer, internal_buffer, NULL, true);
	if (ret < 0)
		goto FREE_INTERNAL_BUFFER;

	kref_init(&internal_buffer->refcount);
	internal_buffer->import_count = 1;
	internal_buffer->session = session;

	mutex_lock(&mm->lock);
	/*
	 * Get the user-visible handle using idr. Preload and perform
	 * allocation under our spinlock.
	 */
	idr_preload(GFP_KERNEL);
	new_id = idr_alloc_cyclic(&mm->memory_idr, internal_buffer, 1, 0, GFP_NOWAIT);
	idr_preload_end();
	if (new_id < 0) {
		rga_err("internal_buffer alloc id failed!\n");
		ret = new_id;

		mutex_unlock(&mm->lock);
		goto FREE_INTERNAL_BUFFER;
	}

	internal_buffer->handle = new_id;
	mm->buffer_count++;

	if (DEBUGGER_EN(MM)) {
		rga_buf_log(internal_buffer, "import buffer:\n");
		rga_mm_dump_buffer(internal_buffer);
	}

	mutex_unlock(&mm->lock);

	if (DEBUGGER_EN(TIME))
		rga_buf_log(internal_buffer, "import buffer cost %lld us\n",
			ktime_us_delta(ktime_get(), timestamp));

	return internal_buffer->handle;

FREE_INTERNAL_BUFFER:
	kfree(internal_buffer);

	return ret;
}

int rga_mm_release_buffer(uint32_t handle, struct rga_session *session)
{
	struct rga_mm *mm;
	struct rga_internal_buffer *internal_buffer;
	ktime_t timestamp = ktime_get();

	mm = rga_drvdata->mm;
	if (mm == NULL) {
		rga_err("rga mm is null!\n");
		return -EFAULT;
	}

	mutex_lock(&mm->lock);

	/* Find the buffer that has been imported */
	internal_buffer = rga_mm_lookup_handle(mm, handle);
	if (IS_ERR_OR_NULL(internal_buffer)) {
		rga_err("This is not a buffer that has been imported, handle = %d\n", (int)handle);

		mutex_unlock(&mm->lock);
		return -ENOENT;
	}

	/*
	 * opi5: handles are global.  Another session's release,
	 * or one release too many, dropped references running jobs hold.
	 */
	if (internal_buffer->session != session || internal_buffer->import_count <= 0) {
		rga_err("handle = %d is not imported by this session\n", (int)handle);

		mutex_unlock(&mm->lock);
		return -ENOENT;
	}
	internal_buffer->import_count--;

	if (DEBUGGER_EN(MM)) {
		rga_buf_log(internal_buffer, "release buffer:\n");
		rga_mm_dump_buffer(internal_buffer);
	}

	kref_put(&internal_buffer->refcount, rga_mm_kref_release_buffer);

	if (DEBUGGER_EN(TIME))
		rga_log("handle[%d]: release buffer cost %lld us\n",
			handle, ktime_us_delta(ktime_get(), timestamp));

	mutex_unlock(&mm->lock);

	return 0;
}

int rga_mm_session_release_buffer(struct rga_session *session)
{
	int i;
	struct rga_mm *mm;
	struct rga_internal_buffer *buffer;

	mm = rga_drvdata->mm;
	if (mm == NULL) {
		rga_err("rga mm is null!\n");
		return -EFAULT;
	}

	mutex_lock(&mm->lock);

	/*
	 * opi5: drop the session's import references instead
	 * of freeing outright.  A job still holding the buffer keeps it until
	 * it finishes.  kref release drops and retakes mm->lock;
	 * idr_for_each_entry looks the next id up afresh, so that is safe.
	 */
	idr_for_each_entry(&mm->memory_idr, buffer, i) {
		if (session == buffer->session) {
			rga_err("[tgid:%d] Destroy handle[%d] when the user exits\n",
			       session->tgid, buffer->handle);
			buffer->session = NULL;
			while (buffer->import_count > 0) {
				buffer->import_count--;
				if (kref_put(&buffer->refcount, rga_mm_kref_release_buffer))
					break;
			}
		}
	}

	mutex_unlock(&mm->lock);

	rga_mm_session_drop_kept(session);
	return 0;
}

int rga_mm_init(struct rga_mm **mm_session)
{
	struct rga_mm *mm = NULL;

	*mm_session = kzalloc(sizeof(struct rga_mm), GFP_KERNEL);
	if (*mm_session == NULL) {
		pr_err("can not kzalloc for rga buffer mm_session\n");
		return -ENOMEM;
	}

	mm = *mm_session;

	mutex_init(&mm->lock);
	idr_init_base(&mm->memory_idr, 1);

	return 0;
}

int rga_mm_remove(struct rga_mm **mm_session)
{
	struct rga_mm *mm = *mm_session;

	mutex_lock(&mm->lock);

	idr_for_each(&mm->memory_idr, &rga_mm_buffer_destroy_for_idr, mm);
	idr_destroy(&mm->memory_idr);

	mutex_unlock(&mm->lock);

	kfree(*mm_session);
	*mm_session = NULL;

	return 0;
}
