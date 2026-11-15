/* SPDX-License-Identifier: GPL-2.0 */
/* Force-included via ccflags-y to override autoconf.h-set DRM_GEM. */
#ifdef CONFIG_ROCKCHIP_RKNPU_DRM_GEM
#undef CONFIG_ROCKCHIP_RKNPU_DRM_GEM
#endif
#ifndef CONFIG_ROCKCHIP_RKNPU_DMA_HEAP
#define CONFIG_ROCKCHIP_RKNPU_DMA_HEAP 1
#endif
