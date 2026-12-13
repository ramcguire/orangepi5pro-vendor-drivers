/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 *
 * Author:
 *  Cerf Yu <cerf.yu@rock-chips.com>
 *  Huang Lee <Putin.li@rock-chips.com>
 */
#ifndef __RGA3_DMA_BUF_H__
#define __RGA3_DMA_BUF_H__

#include <linux/dmapool.h>

#include "rga_drv.h"

struct rga_dma_buf_pool {
	struct dma_pool *pool;
	struct rga_dma_buffer *dma_buf;
	size_t block_size;

	struct rga_scheduler_t *scheduler;
};

int rga_virtual_memory_check(void *vaddr, u32 w, u32 h, u32 format, int fd);
int rga_dma_memory_check(struct rga_dma_buffer *rga_dma_buffer, struct rga_img_info_t *img);

int rga_dma_map_sgt(struct sg_table *sgt, struct rga_dma_buffer *buffer,
		    enum dma_data_direction dir, struct device *map_dev);
void rga_dma_unmap_sgt(struct rga_dma_buffer *buffer);

int rga_dma_map_buf(struct dma_buf *dma_buf, struct rga_dma_buffer *rga_dma_buffer,
		    enum dma_data_direction dir, struct device *map_dev);
int rga_dma_map_fd(int fd, struct rga_dma_buffer *rga_dma_buffer,
		   enum dma_data_direction dir, struct device *map_dev);
void rga_dma_unmap_buf(struct rga_dma_buffer *rga_dma_buffer);

void rga_dma_sync_flush_range(void *pstart, void *pend, struct rga_scheduler_t *scheduler);

struct rga_dma_buffer *rga_dma_alloc_coherent(struct rga_scheduler_t *scheduler, int size);
int rga_dma_free(struct rga_dma_buffer *buffer);

struct rga_dma_buf_pool *rga_dma_buf_pool_init(struct rga_scheduler_t *scheduler,
					       int block_size);
void rga_dma_buf_pool_destroy(struct rga_dma_buf_pool *pool);
struct rga_dma_buffer *rga_dma_buf_pool_alloc(struct rga_dma_buf_pool *pool);
int rga_dma_buf_pool_free(struct rga_dma_buf_pool *pool, struct rga_dma_buffer *buffer);

#endif /* #ifndef __RGA3_DMA_BUF_H__ */

