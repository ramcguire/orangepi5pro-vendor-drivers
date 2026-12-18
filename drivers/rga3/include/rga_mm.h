/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 *
 * Author:
 *  Cerf Yu <cerf.yu@rock-chips.com>
 */

#ifndef __LINUX_RKRGA_MM_H_
#define __LINUX_RKRGA_MM_H_

#include "rga_drv.h"
#include "rga_common.h"

enum rga_mm_flag {
	/* It will identify whether the buffer is within 0 ~ 4G. */
	RGA_MEM_UNDER_4G		= 1 << 0,
	/* Logo enable IOMMU */
	RGA_MEM_NEED_USE_IOMMU		= 1 << 1,
	/* Flag this is a physical contiguous memory. */
	RGA_MEM_PHYSICAL_CONTIGUOUS	= 1 << 2,
	/* need force flush cache */
	RGA_MEM_FORCE_FLUSH_CACHE	= 1 << 3,
};

struct rga_mm {
	struct mutex lock;

	/*
	 * @memory_idr:
	 *
	 * Mapping of memory object handles to object pointers. Used by the GEM
	 * subsystem. Protected by @memory_lock.
	 */
	struct idr memory_idr;

	/* the count of buffer in the cached_list */
	int buffer_count;
};

static inline bool rga_mm_is_invalid_dma_buffer(struct rga_dma_buffer *buffer)
{
	if (buffer == NULL)
		return true;

	return buffer->map_dev == NULL ? true : false;
}

struct rga_internal_buffer *rga_mm_lookup_handle(struct rga_mm *mm_session, uint32_t handle);
int rga_mm_lookup_flag(struct rga_mm *mm_session, uint64_t handle);
dma_addr_t rga_mm_lookup_iova(struct rga_internal_buffer *buffer);
struct sg_table *rga_mm_lookup_sgt(struct rga_internal_buffer *buffer);

void rga_mm_dump_buffer(struct rga_internal_buffer *dump_buffer);

int rga_mm_map_job_info(struct rga_job *job);
void rga_mm_unmap_job_info(struct rga_job *job);

/*
 * opi5: the dma-bufs a task names by fd, got by the process that submits it:
 * a commit that waited on a fence runs in a kworker, which has none of its fds.
 */
int rga_mm_get_dma_bufs(struct rga_req *req, struct dma_buf *dma_bufs[RGA_CHANNELS]);
void rga_mm_put_dma_bufs(struct dma_buf *dma_bufs[RGA_CHANNELS]);

/*
 * opi5: whether a dma-buf the job names by fd has pages above 4 GB, which RGA2
 * can't reach, nor map: swiotlb can't bounce the system heap's 1 MB chunks.
 * Read from its mapping on map_scheduler, an RGA3 core, which keeps it for
 * the next job there. Sleeps; map_scheduler's power must be on.
 */
bool rga_mm_job_above_4g(struct rga_job *job, struct rga_scheduler_t *map_scheduler);

int rga_mm_import_buffer(struct rga_external_buffer *external_buffer,
			 struct rga_session *session);
int rga_mm_release_buffer(uint32_t handle, struct rga_session *session);
int rga_mm_session_release_buffer(struct rga_session *session);

/*
 * opi5: a session keeps the dma-bufs its jobs name by fd mapped, as it does
 * imports. FFmpeg's scale_rkrga cycles about 22, and mapping each for every
 * job cost a CPU core per 4K stream, mostly in the IOMMU under the global
 * clock lock. A CPU user syncs with DMA_BUF_IOCTL_SYNC, as for imports:
 * per-job mapping synced system-heap buffers, so one that didn't could
 * regress (see keep_mappings).
 */
#define RGA_MM_KEPT_MAX 64
/* And a byte budget, as both RGA3 cores share one IOVA space: FFmpeg keeps about 250 MB. */
#define RGA_MM_KEPT_BYTES (512UL << 20)

/*
 * Whether a kept mapping goes: no job uses it (refs is the session's one),
 * and nothing but the mapping holds its dma-buf, or it's past the cap, or
 * bytes (its size and that of the newer ones kept) is past the budget.
 * Inline, so rga_kunit tests it.
 */
static inline bool rga_mm_kept_drop(unsigned int refs, long file_refs, int position,
				    unsigned long bytes)
{
	return refs == 1 && (file_refs <= 1 || position >= RGA_MM_KEPT_MAX ||
			     bytes > RGA_MM_KEPT_BYTES);
}

/* Unmaps what the session keeps. Sleeps. */
void rga_mm_session_drop_kept(struct rga_session *session);

int rga_mm_init(struct rga_mm **session);
int rga_mm_remove(struct rga_mm **session);

/*
 * IOMMU-type cores take one base address per plane, but a buffer can
 * still map as several IOVA runs, even with an unbounded segment size:
 * refuse it, or the core faults past the first.
 *
 * Inline, so rga_kunit tests it without rga3.ko, which needs RGA cores to load.
 */
static inline int rga_mm_check_sgt_single_base(const struct sg_table *sgt)
{
	return sgt->nents > 1 ? -EOPNOTSUPP : 0;
}

/*
 * opi5: physical addresses need CAP_SYS_RAWIO, or a job reads and writes any memory.
 * Called wherever userspace's buffers come in: importing one, and mapping a job's own.
 */
static inline int rga_mm_check_phys(const struct rga_external_buffer *external_buffer,
				    const struct rga_session *session)
{
	if (external_buffer->type != RGA_PHYSICAL_ADDRESS ||
	    (session && session->allow_phys))
		return 0;

	rga_err("physical address 0x%lx refused: needs CAP_SYS_RAWIO\n",
		(unsigned long)external_buffer->memory);
	return -EPERM;
}

/* opi5: RGA2 gets the ROP mask's address as given, unmapped: the same rule. */
static inline int rga_mm_check_rop_mask(const struct rga_req *req,
					const struct rga_session *session)
{
	if (!req->rop_mask_addr || (session && session->allow_phys))
		return 0;

	rga_err("ROP mask address 0x%llx refused: needs CAP_SYS_RAWIO\n",
		(unsigned long long)req->rop_mask_addr);
	return -EPERM;
}

static inline bool rga_mm_has_three_planes(uint32_t format)
{
	switch (format) {
	case RGA_FORMAT_YCbCr_422_P:
	case RGA_FORMAT_YCbCr_420_P:
	case RGA_FORMAT_YCrCb_422_P:
	case RGA_FORMAT_YCrCb_420_P:
		return true;
	default:
		return false;
	}
}

/*
 * opi5: handles are positive ints. Others weren't looked up, and reached the core as
 * addresses. Only the fields that are used: without uv_addr, librga leaves v_addr junk.
 * With it, a three-plane format needs all three.
 */
static inline int rga_mm_check_handles(const struct rga_req *req)
{
	const struct rga_img_info_t *imgs[] = { &req->src, &req->dst, &req->pat };
	int i;

	if (!(req->handle_flag & 1))
		return 0;

	for (i = 0; i < ARRAY_SIZE(imgs); i++) {
		const struct rga_img_info_t *img = imgs[i];

		if (!img->yrgb_addr)
			continue;
		if (img->yrgb_addr > INT_MAX || img->uv_addr > INT_MAX ||
		    (img->uv_addr && img->v_addr > INT_MAX)) {
			rga_err("invalid handles 0x%llx, 0x%llx, 0x%llx\n",
				(unsigned long long)img->yrgb_addr,
				(unsigned long long)img->uv_addr,
				(unsigned long long)img->v_addr);
			return -EINVAL;
		}
		if (img->uv_addr && !img->v_addr && rga_mm_has_three_planes(img->format)) {
			rga_err("format 0x%x needs a handle for its third plane\n", img->format);
			return -EINVAL;
		}
	}

	return 0;
}

static inline bool rga_mm_is_need_mmu(const struct rga_job *job,
				      const struct rga_internal_buffer *buffer)
{
	if (buffer == NULL || job == NULL || job->scheduler == NULL)
		return false;

	/* RK_IOMMU no need to configure enable or not in the driver. */
	if (job->scheduler->data->mmu == RGA_IOMMU)
		return false;

	/* RK_MMU need to configure enable or not in the driver. */
	if (buffer->mm_flag & RGA_MEM_PHYSICAL_CONTIGUOUS)
		return false;
	else if (buffer->mm_flag & RGA_MEM_NEED_USE_IOMMU)
		return true;

	return false;
}

/*
 * opi5: the MMU is on or off for a whole image. Off, a plane that isn't contiguous
 * would have its userspace address used as a physical one.
 */
static inline bool rga_mm_image_needs_mmu(const struct rga_job *job,
					  const struct rga_job_buffer *job_buf)
{
	return rga_mm_is_need_mmu(job, job_buf->y_addr) ||
	       rga_mm_is_need_mmu(job, job_buf->uv_addr) ||
	       rga_mm_is_need_mmu(job, job_buf->v_addr);
}

#endif
