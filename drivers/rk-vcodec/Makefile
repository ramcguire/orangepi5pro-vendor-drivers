# SPDX-License-Identifier: (GPL-2.0+ OR MIT)

# Kept deterministic: the MPP ioctl ABI must not depend on a build worktree.
ccflags-y += -DMPP_VERSION=\"b4ef083dc0c3608e744deabb43dc6b781aadbe6e\"

rk_vcodec-y := mpp_service.o mpp_common.o mpp_iommu.o
rk_vcodec-$(CONFIG_ROCKCHIP_MPP_RKVDEC2) += mpp_rkvdec2.o mpp_rkvdec2_link.o
rk_vcodec-$(CONFIG_ROCKCHIP_MPP_RKVENC2) += mpp_rkvenc2.o
obj-$(CONFIG_ROCKCHIP_MPP_SERVICE) += rk_vcodec.o
obj-$(CONFIG_ROCKCHIP_MPP_KUNIT_TEST) += mpp_kunit.o
