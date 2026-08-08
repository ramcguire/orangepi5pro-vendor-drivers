# SPDX-License-Identifier: (GPL-2.0+ OR MIT)

# Kept deterministic: the MPP ioctl ABI must not depend on a build worktree.
ccflags-y += -DMPP_VERSION=\"b4ef083dc0c3608e744deabb43dc6b781aadbe6e\"

rk_vcodec-y := mpp_service.o mpp_common.o mpp_iommu.o
obj-$(CONFIG_ROCKCHIP_MPP_SERVICE) += rk_vcodec.o
