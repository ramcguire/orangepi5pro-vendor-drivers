// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 * Author: Felix Zeng <felix.zeng@rock-chips.com>
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/time.h>
#include <linux/uaccess.h>
#include <linux/ktime.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/sched/prio.h>
#include <linux/sched/signal.h>
#include <linux/capability.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/of_address.h>

#include <soc/rockchip/rockchip_iommu.h>

#include "rknpu_ioctl.h"
#include "rknpu_reset.h"
#include "rknpu_fence.h"
#include "rknpu_drv.h"
#include "rknpu_devfreq.h"
#include "rknpu_iommu.h"


#include "rknpu_mem.h"

/* opi5: mainline's per-core nodes */
#define RKNPU_CORE_COMPATIBLE "rockchip,rk3588-rknn-core"

#define POWER_DOWN_FREQ 200000000
#define NPU_MMU_DISABLED_POLL_PERIOD_US 1000
#define NPU_MMU_DISABLED_POLL_TIMEOUT_US 20000

static int bypass_irq_handler;
module_param(bypass_irq_handler, int, 0444);
MODULE_PARM_DESC(bypass_irq_handler,
		 "bypass RKNPU irq handler if set it to 1, disabled by default");

static int bypass_soft_reset;
module_param(bypass_soft_reset, int, 0444);
MODULE_PARM_DESC(bypass_soft_reset,
		 "bypass RKNPU soft reset if set it to 1, disabled by default");

static const struct rknpu_irqs_data rk3588_npu_irqs[] = {
	{ "npu0_irq", rknpu_core0_irq_handler },
	{ "npu1_irq", rknpu_core1_irq_handler },
	{ "npu2_irq", rknpu_core2_irq_handler }
};

static const struct rknpu_config rk3588_rknpu_config = {
	.bw_priority_addr = 0x0,
	.bw_priority_length = 0x0,
	.dma_mask = DMA_BIT_MASK(40),
	.pc_data_amount_scale = 2,
	.pc_task_number_bits = 12,
	.pc_task_number_mask = 0xfff,
	.pc_task_status_offset = 0x3c,
	.pc_dma_ctrl = 0,
	.irqs = rk3588_npu_irqs,
	.num_irqs = ARRAY_SIZE(rk3588_npu_irqs),
	.max_submit_number = (1 << 12) - 1,
	.core_mask = 0x7,
	.amount_top = NULL,
	.amount_core = NULL,
};

/* driver probe and init */
static const struct of_device_id rknpu_of_match[] = {
	{
		.compatible = RKNPU_CORE_COMPATIBLE,
		.data = &rk3588_rknpu_config,
	},
	{},
};
MODULE_DEVICE_TABLE(of, rknpu_of_match);

static int rknpu_get_drv_version(uint32_t *version)
{
	*version = RKNPU_GET_DRV_VERSION_CODE(DRIVER_MAJOR, DRIVER_MINOR,
					      DRIVER_PATCHLEVEL);
	return 0;
}

static int rknpu_power_on(struct rknpu_device *rknpu_dev);
static int rknpu_power_off(struct rknpu_device *rknpu_dev);

static void rknpu_power_off_delay_work(struct work_struct *power_off_work)
{
	int ret = 0;
	struct rknpu_device *rknpu_dev =
		container_of(to_delayed_work(power_off_work),
			     struct rknpu_device, power_off_work);
	mutex_lock(&rknpu_dev->power_lock);
	if (atomic_dec_if_positive(&rknpu_dev->power_refcount) == 0) {
		ret = rknpu_power_off(rknpu_dev);
		if (ret)
			atomic_inc(&rknpu_dev->power_refcount);
	}
	mutex_unlock(&rknpu_dev->power_lock);

	if (ret)
		rknpu_power_put_delay(rknpu_dev);
}

int rknpu_power_get(struct rknpu_device *rknpu_dev)
{
	int ret = 0;

	mutex_lock(&rknpu_dev->power_lock);
	if (atomic_inc_return(&rknpu_dev->power_refcount) == 1) {
		ret = rknpu_power_on(rknpu_dev);
		if (ret)
			atomic_dec(&rknpu_dev->power_refcount);
	}
	mutex_unlock(&rknpu_dev->power_lock);

	return ret;
}

int rknpu_power_put(struct rknpu_device *rknpu_dev)
{
	int ret = 0;

	mutex_lock(&rknpu_dev->power_lock);
	if (atomic_dec_if_positive(&rknpu_dev->power_refcount) == 0) {
		ret = rknpu_power_off(rknpu_dev);
		if (ret)
			atomic_inc(&rknpu_dev->power_refcount);
	}
	mutex_unlock(&rknpu_dev->power_lock);

	if (ret)
		rknpu_power_put_delay(rknpu_dev);

	return ret;
}

int rknpu_power_put_delay(struct rknpu_device *rknpu_dev)
{
	if (rknpu_dev->power_put_delay == 0)
		return rknpu_power_put(rknpu_dev);

	mutex_lock(&rknpu_dev->power_lock);
	if (atomic_read(&rknpu_dev->power_refcount) == 1)
		queue_delayed_work(
			rknpu_dev->power_off_wq, &rknpu_dev->power_off_work,
			msecs_to_jiffies(rknpu_dev->power_put_delay));
	else
		atomic_dec_if_positive(&rknpu_dev->power_refcount);
	mutex_unlock(&rknpu_dev->power_lock);

	return 0;
}

/* opi5: nice(2)'s permission check, as can_nice() isn't exported. */
static int rknpu_set_proc_nice(int nice)
{
	nice = clamp_val(nice, MIN_NICE, MAX_NICE);
	if (nice < task_nice(current) &&
	    nice_to_rlimit(nice) > rlimit(RLIMIT_NICE) &&
	    !capable(CAP_SYS_NICE))
		return -EPERM;
	set_user_nice(current, nice);
	return 0;
}

static int rknpu_action(struct rknpu_device *rknpu_dev,
			struct rknpu_action *args)
{
	int ret = -EINVAL;

	/*
	 * opi5: these act on the NPU under every client's jobs; the driver
	 * resets on a timeout itself.  Without CAP_SYS_ADMIN they succeed and
	 * do nothing, in case librknnrt calls them.
	 */
	switch (args->flags) {
	case RKNPU_ACT_RESET:
	case RKNPU_SET_BW_PRIORITY:
	case RKNPU_SET_BW_EXPECT:
	case RKNPU_SET_BW_TW:
	case RKNPU_ACT_CLR_TOTAL_RW_AMOUNT:
		if (!capable(CAP_SYS_ADMIN)) {
			dev_warn_once(rknpu_dev->dev,
				      "action %#x needs CAP_SYS_ADMIN; ignored\n",
				      args->flags);
			return 0;
		}
		break;
	}

	switch (args->flags) {
	case RKNPU_GET_HW_VERSION:
		ret = rknpu_get_hw_version(rknpu_dev, &args->value);
		break;
	case RKNPU_GET_DRV_VERSION:
		ret = rknpu_get_drv_version(&args->value);
		break;
	case RKNPU_GET_FREQ:
		args->value = clk_get_rate(rknpu_dev->clk_npu);
		ret = 0;
		break;
	case RKNPU_SET_FREQ:
		break;
	case RKNPU_GET_VOLT:
		args->value = rknpu_dev->vdd ? regulator_get_voltage(rknpu_dev->vdd) : 0;
		ret = 0;
		break;
	case RKNPU_SET_VOLT:
		break;
	case RKNPU_ACT_RESET:
		ret = rknpu_soft_reset(rknpu_dev);
		break;
	case RKNPU_GET_BW_PRIORITY:
		ret = rknpu_get_bw_priority(rknpu_dev, &args->value, NULL,
					    NULL);
		break;
	case RKNPU_SET_BW_PRIORITY:
		ret = rknpu_set_bw_priority(rknpu_dev, args->value, 0, 0);
		break;
	case RKNPU_GET_BW_EXPECT:
		ret = rknpu_get_bw_priority(rknpu_dev, NULL, &args->value,
					    NULL);
		break;
	case RKNPU_SET_BW_EXPECT:
		ret = rknpu_set_bw_priority(rknpu_dev, 0, args->value, 0);
		break;
	case RKNPU_GET_BW_TW:
		ret = rknpu_get_bw_priority(rknpu_dev, NULL, NULL,
					    &args->value);
		break;
	case RKNPU_SET_BW_TW:
		ret = rknpu_set_bw_priority(rknpu_dev, 0, 0, args->value);
		break;
	case RKNPU_ACT_CLR_TOTAL_RW_AMOUNT:
		ret = rknpu_clear_rw_amount(rknpu_dev);
		break;
	case RKNPU_GET_DT_WR_AMOUNT:
		ret = rknpu_get_rw_amount(rknpu_dev, &args->value, NULL, NULL);
		break;
	case RKNPU_GET_DT_RD_AMOUNT:
		ret = rknpu_get_rw_amount(rknpu_dev, NULL, &args->value, NULL);
		break;
	case RKNPU_GET_WT_RD_AMOUNT:
		ret = rknpu_get_rw_amount(rknpu_dev, NULL, NULL, &args->value);
		break;
	case RKNPU_GET_TOTAL_RW_AMOUNT:
		ret = rknpu_get_total_rw_amount(rknpu_dev, &args->value);
		break;
	case RKNPU_GET_IOMMU_EN:
		args->value = rknpu_dev->iommu_en;
		ret = 0;
		break;
	case RKNPU_SET_PROC_NICE:
		ret = rknpu_set_proc_nice(*(int32_t *)&args->value);
		break;
	case RKNPU_GET_TOTAL_SRAM_SIZE:
	case RKNPU_GET_FREE_SRAM_SIZE:
		args->value = 0;
		ret = 0;
		break;
	case RKNPU_GET_IOMMU_DOMAIN_ID:
		args->value = rknpu_dev->iommu_domain_id;
		ret = 0;
		break;
	case RKNPU_SET_IOMMU_DOMAIN_ID: {
		ret = rknpu_iommu_domain_get_and_switch(
			rknpu_dev, *(int32_t *)&args->value);
		if (ret)
			break;
		rknpu_iommu_domain_put(rknpu_dev);
		break;
	}
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int rknpu_open(struct inode *inode, struct file *file)
{
	struct rknpu_device *rknpu_dev =
		container_of(file->private_data, struct rknpu_device, miscdev);
	struct rknpu_session *session = NULL;

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session) {
		LOG_ERROR("rknpu session alloc failed\n");
		return -ENOMEM;
	}

	session->rknpu_dev = rknpu_dev;
	INIT_LIST_HEAD(&session->list);

	file->private_data = (void *)session;

	return nonseekable_open(inode, file);
}

static int rknpu_release(struct inode *inode, struct file *file)
{
	struct rknpu_mem_object *entry;
	struct rknpu_session *session = file->private_data;
	struct rknpu_device *rknpu_dev = session->rknpu_dev;
	LIST_HEAD(local_list);

	spin_lock(&rknpu_dev->lock);
	list_replace_init(&session->list, &local_list);
	file->private_data = NULL;
	spin_unlock(&rknpu_dev->lock);

	while (!list_empty(&local_list)) {
		entry = list_first_entry(&local_list, struct rknpu_mem_object,
					 head);

		LOG_DEBUG(
			"Fd close free rknpu_obj: %#llx, rknpu_obj->dma_addr: %#llx\n",
			(__u64)(uintptr_t)entry, (__u64)entry->dma_addr);

		list_del(&entry->head);
		/* The list's reference; a job still using it holds its own. */
		rknpu_mem_put(entry);
	}

	kfree(session);

	return 0;
}

static int rknpu_action_ioctl(struct rknpu_device *rknpu_dev,
			      struct rknpu_action *args)
{
	return rknpu_action(rknpu_dev, args);
}

static long rknpu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	long ret = -EINVAL;
	struct rknpu_device *rknpu_dev = NULL;
	void __user *uarg = (void __user *)arg;
	/*
	 * All current RKNPU ioctls fit into this union; using a single local
	 * buffer avoids a dynamic allocation on every ioctl and lets us batch
	 * copy_from_user / copy_to_user in one place instead of duplicating
	 * them in each sub-handler.
	 */
	union {
		struct rknpu_action action;
		struct rknpu_submit submit;
	} kdata;
	unsigned int size = _IOC_SIZE(cmd);
	unsigned int dir = _IOC_DIR(cmd);

	if (!file->private_data)
		return -EINVAL;

	rknpu_dev = ((struct rknpu_session *)file->private_data)->rknpu_dev;

	if (size > sizeof(kdata))
		return -EINVAL;

	/* opi5: a short size must not leave stack garbage in kdata. */
	memset(&kdata, 0, sizeof(kdata));

	if (dir & _IOC_WRITE) {
		if (copy_from_user(&kdata, uarg, size)) {
			LOG_ERROR("%s: copy_from_user failed\n", __func__);
			return -EFAULT;
		}
	} else {
		memset(&kdata, 0, size);
	}

	ret = rknpu_power_get(rknpu_dev);
	if (ret)
		return ret;

	switch (_IOC_NR(cmd)) {
	case RKNPU_ACTION:
		ret = rknpu_action_ioctl(rknpu_dev, &kdata.action);
		break;
	case RKNPU_SUBMIT:
		ret = rknpu_submit_ioctl(rknpu_dev, file->private_data,
					 &kdata.submit);
		break;
	case RKNPU_MEM_CREATE:
		ret = rknpu_mem_create_ioctl(rknpu_dev, file, cmd, arg);
		break;
	case RKNPU_MEM_MAP:
		break;
	case RKNPU_MEM_DESTROY:
		ret = rknpu_mem_destroy_ioctl(rknpu_dev, file, arg);
		break;
	case RKNPU_MEM_SYNC:
		ret = rknpu_mem_sync_ioctl(rknpu_dev, file, arg);
		break;
	default:
		break;
	}

	rknpu_power_put_delay(rknpu_dev);

	/*
	 * Only copy back when the ioctl succeeded and has an output direction.
	 * This avoids an unnecessary user-space write on the error path and
	 * for pure _IOW ioctls.
	 */
	if (ret == 0 && (dir & _IOC_READ) &&
	    (_IOC_NR(cmd) == RKNPU_ACTION || _IOC_NR(cmd) == RKNPU_SUBMIT)) {
		if (copy_to_user(uarg, &kdata, size)) {
			LOG_ERROR("%s: copy_to_user failed\n", __func__);
			return -EFAULT;
		}
	}

	return ret;
}
const struct file_operations rknpu_fops = {
	.owner = THIS_MODULE,
	.open = rknpu_open,
	.release = rknpu_release,
	.unlocked_ioctl = rknpu_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = rknpu_ioctl,
#endif
};


static enum hrtimer_restart hrtimer_handler(struct hrtimer *timer)
{
	struct rknpu_device *rknpu_dev =
		container_of(timer, struct rknpu_device, timer);
	struct rknpu_subcore_data *subcore_data = NULL;
	struct rknpu_job *job = NULL;
	ktime_t now;
	unsigned long flags;
	int i;

	for (i = 0; i < rknpu_dev->config->num_irqs; i++) {
		subcore_data = &rknpu_dev->subcore_datas[i];

		spin_lock_irqsave(&rknpu_dev->irq_lock, flags);

		job = subcore_data->job;
		if (job) {
			now = ktime_get();
			subcore_data->timer.busy_time +=
				ktime_sub(now, job->hw_recoder_time);
			job->hw_recoder_time = now;
		}

		subcore_data->timer.total_busy_time =
			subcore_data->timer.busy_time;
		subcore_data->timer.busy_time = 0;

		spin_unlock_irqrestore(&rknpu_dev->irq_lock, flags);
	}

	hrtimer_forward_now(timer, rknpu_dev->kt);
	return HRTIMER_RESTART;
}

static void rknpu_init_timer(struct rknpu_device *rknpu_dev)
{
	rknpu_dev->kt = ktime_set(0, RKNPU_LOAD_INTERVAL);
	hrtimer_setup(&rknpu_dev->timer, hrtimer_handler, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	hrtimer_start(&rknpu_dev->timer, rknpu_dev->kt, HRTIMER_MODE_REL);
}

static void rknpu_cancel_timer(struct rknpu_device *rknpu_dev)
{
	hrtimer_cancel(&rknpu_dev->timer);
}

static bool rknpu_is_iommu_enable(struct device *dev)
{
	struct device_node *iommu = NULL;

	iommu = of_parse_phandle(dev->of_node, "iommus", 0);
	if (!iommu) {
		LOG_DEV_INFO(
			dev,
			"rknpu iommu device-tree entry not found!, using non-iommu mode\n");
		return false;
	}

	if (!of_device_is_available(iommu)) {
		LOG_DEV_INFO(dev,
			     "rknpu iommu is disabled, using non-iommu mode\n");
		of_node_put(iommu);
		return false;
	}
	of_node_put(iommu);

	LOG_DEV_INFO(dev, "rknpu iommu is enabled, using iommu mode\n");

	return true;
}


static int rknpu_power_on(struct rknpu_device *rknpu_dev)
{
	struct device *dev = rknpu_dev->dev;
	int ret = -EINVAL;
	bool vdd_enabled = false, mem_enabled = false, clk_enabled = false;
	bool devfreq_locked = false;
	bool got_npu0 = false, got_npu1 = false, got_npu2 = false;

	if (rknpu_dev->vdd) {
		ret = regulator_enable(rknpu_dev->vdd);
		if (ret) {
			LOG_DEV_ERROR(
				dev,
				"failed to enable vdd reg for rknpu, ret: %d\n",
				ret);
			goto err;
		}
		vdd_enabled = true;
	}

	if (rknpu_dev->mem) {
		ret = regulator_enable(rknpu_dev->mem);
		if (ret) {
			LOG_DEV_ERROR(
				dev,
				"failed to enable mem reg for rknpu, ret: %d\n",
				ret);
			goto err;
		}
		mem_enabled = true;
	}

	ret = clk_bulk_prepare_enable(rknpu_dev->num_clks, rknpu_dev->clks);
	if (ret) {
		LOG_DEV_ERROR(dev, "failed to enable clk for rknpu, ret: %d\n",
			      ret);
		goto err;
	}
	clk_enabled = true;

	rknpu_devfreq_lock(rknpu_dev);
	devfreq_locked = true;

	if (rknpu_dev->multiple_domains) {
		if (rknpu_dev->genpd_dev_npu0) {
			ret = pm_runtime_resume_and_get(
				rknpu_dev->genpd_dev_npu0);
			if (ret < 0) {
				LOG_DEV_ERROR(
					dev,
					"failed to get pm runtime for npu0, ret: %d\n",
					ret);
				goto err;
			}
			got_npu0 = true;
		}
		if (rknpu_dev->genpd_dev_npu1) {
			ret = pm_runtime_resume_and_get(
				rknpu_dev->genpd_dev_npu1);
			if (ret < 0) {
				LOG_DEV_ERROR(
					dev,
					"failed to get pm runtime for npu1, ret: %d\n",
					ret);
				goto err;
			}
			got_npu1 = true;
		}
		if (rknpu_dev->genpd_dev_npu2) {
			ret = pm_runtime_resume_and_get(
				rknpu_dev->genpd_dev_npu2);
			if (ret < 0) {
				LOG_DEV_ERROR(
					dev,
					"failed to get pm runtime for npu2, ret: %d\n",
					ret);
				goto err;
			}
			got_npu2 = true;
		}
	}

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		LOG_DEV_ERROR(dev,
			      "failed to get pm runtime for rknpu, ret: %d\n",
			      ret);
		pm_runtime_put_noidle(dev);
		goto err;
	}

	/* opi5: see npu_devfreq_target() */
	rknpu_dev->powered = true;
	rknpu_devfreq_unpark(rknpu_dev);
	rknpu_devfreq_apply_pending(rknpu_dev);
	rknpu_devfreq_unlock(rknpu_dev);

	return 0;

err:
	if (got_npu2)
		pm_runtime_put_sync(rknpu_dev->genpd_dev_npu2);
	if (got_npu1)
		pm_runtime_put_sync(rknpu_dev->genpd_dev_npu1);
	if (got_npu0)
		pm_runtime_put_sync(rknpu_dev->genpd_dev_npu0);
	if (devfreq_locked)
		rknpu_devfreq_unlock(rknpu_dev);
	if (clk_enabled)
		clk_bulk_disable_unprepare(rknpu_dev->num_clks,
					   rknpu_dev->clks);
	if (mem_enabled)
		regulator_disable(rknpu_dev->mem);
	if (vdd_enabled)
		regulator_disable(rknpu_dev->vdd);
	return ret;
}

static int rknpu_power_off(struct rknpu_device *rknpu_dev)
{
	struct device *dev = rknpu_dev->dev;

	int ret;
	bool val;

	rknpu_devfreq_lock(rknpu_dev);
	/* opi5: from here devfreq only records the rate; see
	 * npu_devfreq_target() */
	rknpu_dev->powered = false;
	/* opi5: the domains must not go off on the PVTPLL; see
	 * rknpu_devfreq_park(). If it can't park, leave the NPU on. */
	ret = rknpu_devfreq_park(rknpu_dev);
	if (ret) {
		rknpu_dev->powered = true;
		rknpu_devfreq_unlock(rknpu_dev);
		return ret;
	}

	pm_runtime_put_sync(dev);

	if (rknpu_dev->multiple_domains) {
		/*
		 * Because IOMMU's runtime suspend callback is asynchronous,
		 * So it may be executed after the NPU is turned off after PD/CLK/VD,
		 * and the runtime suspend callback has a register access.
		 * If the PD/VD/CLK is closed, the register access will crash.
		 * As a workaround, it's safe to close pd stuff until iommu disabled.
		 * If pm runtime framework can handle this issue in the future, remove
		 * this.
		 */
		ret = readx_poll_timeout(rockchip_iommu_is_enabled, dev, val,
					 !val, NPU_MMU_DISABLED_POLL_PERIOD_US,
					 NPU_MMU_DISABLED_POLL_TIMEOUT_US);
		if (ret) {
			LOG_DEV_ERROR(dev, "iommu still enabled\n");
			pm_runtime_get_sync(dev);
			rknpu_dev->powered = true;
			rknpu_devfreq_unpark(rknpu_dev);
			rknpu_devfreq_unlock(rknpu_dev);
			return ret;
		}
		if (rknpu_dev->genpd_dev_npu2)
			pm_runtime_put_sync(rknpu_dev->genpd_dev_npu2);
		if (rknpu_dev->genpd_dev_npu1)
			pm_runtime_put_sync(rknpu_dev->genpd_dev_npu1);
		if (rknpu_dev->genpd_dev_npu0)
			pm_runtime_put_sync(rknpu_dev->genpd_dev_npu0);
	}

	rknpu_devfreq_unlock(rknpu_dev);

	clk_bulk_disable_unprepare(rknpu_dev->num_clks, rknpu_dev->clks);

	if (rknpu_dev->vdd)
		regulator_disable(rknpu_dev->vdd);

	if (rknpu_dev->mem)
		regulator_disable(rknpu_dev->mem);

	return 0;
}

static int rknpu_register_irq(struct platform_device *pdev,
			      struct rknpu_device *rknpu_dev)
{
	const struct rknpu_config *config = rknpu_dev->config;
	struct device *dev = &pdev->dev;
	int i, ret, irq;

	/* there are irq names in dts */
	for (i = 0; i < config->num_irqs; i++) {
		/* opi5: on mainline's nodes, each core's own IRQ */
		if (rknpu_dev->core_pdev[0]) {
			if (!rknpu_dev->core_pdev[i])
				continue;
			irq = platform_get_irq(rknpu_dev->core_pdev[i], 0);
			if (irq < 0)
				return irq;
		} else {
			irq = platform_get_irq_byname(pdev,
						      config->irqs[i].name);
		}
		if (irq < 0) {
			irq = platform_get_irq(pdev, i);
			if (irq < 0) {
				LOG_DEV_ERROR(dev, "no npu %s in dts\n",
					      config->irqs[i].name);
				return irq;
			}
		}

		ret = devm_request_irq(dev, irq, config->irqs[i].irq_hdl,
				       IRQF_SHARED,
				       rknpu_dev->core_pdev[i] ?
					       dev_name(&rknpu_dev->core_pdev[i]->dev) :
					       dev_name(dev),
				       rknpu_dev);
		if (ret < 0) {
			LOG_DEV_ERROR(dev, "request %s failed: %d\n",
				      config->irqs[i].name, ret);
			return ret;
		}
		rknpu_dev->subcore_datas[i].irq = irq;
	}

	return 0;
}

/*
 * opi5: mainline's nodes, one per core. Core 0's binds as the NPU once the
 * others have; they are its runtime PM suppliers, and their IOMMUs share
 * its domain.
 */
static bool rknpu_is_subcore(struct device *dev)
{
	struct device_node *np;

	if (!of_device_is_compatible(dev->of_node, RKNPU_CORE_COMPATIBLE))
		return false;
	np = of_find_compatible_node(NULL, NULL, RKNPU_CORE_COMPATIBLE);
	of_node_put(np);
	return np != dev->of_node;
}

static int rknpu_subcore_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rknpu_subcore *sub;

	sub = devm_kzalloc(dev, sizeof(*sub), GFP_KERNEL);
	if (!sub)
		return -ENOMEM;
	sub->num_clks = devm_clk_bulk_get_all(dev, &sub->clks);
	if (sub->num_clks < 0)
		return dev_err_probe(dev, sub->num_clks,
				     "failed to get clocks\n");
	sub->rst = devm_reset_control_array_get_exclusive(dev);
	if (IS_ERR(sub->rst))
		return dev_err_probe(dev, PTR_ERR(sub->rst),
				     "failed to get resets\n");
	platform_set_drvdata(pdev, sub);
	return devm_pm_runtime_enable(dev);
}

static void rknpu_put_cores(void *data)
{
	struct rknpu_device *rknpu_dev = data;
	struct iommu_domain *domain = iommu_get_domain_for_dev(rknpu_dev->dev);
	int i;

	for (i = 1; i < RKNPU_MAX_CORES; i++) {
		if (rknpu_dev->core_group[i]) {
			iommu_detach_group(domain, rknpu_dev->core_group[i]);
			iommu_group_put(rknpu_dev->core_group[i]);
		}
		if (rknpu_dev->core_pdev[i])
			platform_device_put(rknpu_dev->core_pdev[i]);
	}
}

static int rknpu_get_core(struct rknpu_device *rknpu_dev, int core,
			  struct device_node *np)
{
	struct device *dev = rknpu_dev->dev;
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	struct platform_device *pdev;
	struct iommu_group *group;
	int ret;

	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -EPROBE_DEFER;
	rknpu_dev->core_pdev[core] = pdev;
	if (pdev->dev.driver != dev->driver || !platform_get_drvdata(pdev))
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "core %d isn't bound yet\n", core);
	rknpu_dev->core_rst[core] =
		((struct rknpu_subcore *)platform_get_drvdata(pdev))->rst;

	if (!device_link_add(dev, &pdev->dev,
			     DL_FLAG_PM_RUNTIME | DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EINVAL;

	group = iommu_group_get(&pdev->dev);
	if (!domain || !group) {
		iommu_group_put(group);
		return -ENODEV;
	}
	ret = iommu_attach_group(domain, group);
	if (ret) {
		iommu_group_put(group);
		return dev_err_probe(dev, ret,
				     "core %d: failed to attach the domain\n",
				     core);
	}
	rknpu_dev->core_group[core] = group;
	return 0;
}

static int rknpu_get_cores(struct rknpu_device *rknpu_dev)
{
	struct device_node *np;
	int next = 0, core, ret;

	ret = devm_add_action(rknpu_dev->dev, rknpu_put_cores, rknpu_dev);
	if (ret)
		return ret;

	rknpu_dev->core_pdev[0] = to_platform_device(rknpu_dev->dev);
	rknpu_dev->core_mask = RKNPU_CORE0_MASK;
	for_each_compatible_node(np, NULL, RKNPU_CORE_COMPATIBLE) {
		core = next++;
		/* the first is dev's own */
		if (core == 0 || !of_device_is_available(np))
			continue;
		if (core >= rknpu_dev->config->num_irqs) {
			of_node_put(np);
			break;
		}
		ret = rknpu_get_core(rknpu_dev, core, np);
		if (ret) {
			of_node_put(np);
			return ret;
		}
		rknpu_dev->core_mask |= BIT(core);
	}
	return 0;
}

static void __iomem *rknpu_map_window(struct rknpu_device *rknpu_dev,
				      int core, const char *name)
{
	struct resource *res = platform_get_resource_byname(
		rknpu_dev->core_pdev[core], IORESOURCE_MEM, name);

	if (!res)
		return IOMEM_ERR_PTR(-ENXIO);
	return devm_ioremap_resource(rknpu_dev->dev, res);
}

static int rknpu_map_core(struct rknpu_device *rknpu_dev, int core)
{
	if (!rknpu_dev->core_pdev[core])
		return 0;
	rknpu_dev->base[core] = rknpu_map_window(rknpu_dev, core, "pc");
	if (IS_ERR(rknpu_dev->base[core]))
		return PTR_ERR(rknpu_dev->base[core]);
	rknpu_dev->cna_base[core] = rknpu_map_window(rknpu_dev, core, "cna");
	if (IS_ERR(rknpu_dev->cna_base[core]))
		return PTR_ERR(rknpu_dev->cna_base[core]);
	rknpu_dev->core_base[core] = rknpu_map_window(rknpu_dev, core, "core");
	return PTR_ERR_OR_ZERO(rknpu_dev->core_base[core]);
}

/* opi5: vendor DTs' supply names, then mainline's */
static struct regulator *rknpu_get_supply(struct device *dev,
					  const char *name,
					  const char *fallback)
{
	struct regulator *reg = devm_regulator_get_optional(dev, name);

	if (PTR_ERR(reg) == -ENODEV)
		reg = devm_regulator_get_optional(dev, fallback);
	return reg;
}

static const char *const rknpu_clk_npu_names[] = { "npu", "clk_npu" };

static int rknpu_probe(struct platform_device *pdev)
{
	struct resource *res = NULL;
	struct rknpu_device *rknpu_dev = NULL;
	struct device *dev = &pdev->dev;
	struct device *virt_dev = NULL;
	const struct of_device_id *match = NULL;
	const struct rknpu_config *config = NULL;
	int ret = -EINVAL, i = 0;

	if (!pdev->dev.of_node) {
		LOG_DEV_ERROR(dev, "rknpu device-tree data is missing!\n");
		return -ENODEV;
	}

	if (rknpu_is_subcore(dev))
		return rknpu_subcore_probe(pdev);

	match = of_match_device(rknpu_of_match, dev);
	if (!match) {
		LOG_DEV_ERROR(dev, "rknpu device-tree entry is missing!\n");
		return -ENODEV;
	}

	rknpu_dev = devm_kzalloc(dev, sizeof(*rknpu_dev), GFP_KERNEL);
	if (!rknpu_dev) {
		LOG_DEV_ERROR(dev, "failed to allocate rknpu device!\n");
		return -ENOMEM;
	}

	config = of_device_get_match_data(dev);
	if (!config)
		return -EINVAL;

	rknpu_dev->config = config;
	rknpu_dev->dev = dev;
	if (of_device_is_compatible(dev->of_node, RKNPU_CORE_COMPATIBLE)) {
		rknpu_dev->core_rst[0] =
			devm_reset_control_array_get_exclusive(dev);
		if (IS_ERR(rknpu_dev->core_rst[0]))
			return dev_err_probe(dev, PTR_ERR(rknpu_dev->core_rst[0]),
					     "failed to get resets\n");
		ret = rknpu_get_cores(rknpu_dev);
		if (ret)
			return ret;
	} else {
		rknpu_dev->core_mask = config->core_mask;
	}
	dev_set_drvdata(dev, rknpu_dev);

	rknpu_dev->iommu_en = rknpu_is_iommu_enable(dev);
	if (rknpu_dev->iommu_en) {
		rknpu_dev->iommu_group = iommu_group_get(dev);
		if (!rknpu_dev->iommu_group)
			return -EINVAL;
	} else {
		/* Initialize reserved memory resources */
		ret = of_reserved_mem_device_init(dev);
		if (!ret) {
			LOG_DEV_INFO(
				dev,
				"initialize reserved memory for rknpu device!\n");
		}
	}

	rknpu_dev->bypass_irq_handler = bypass_irq_handler;
	rknpu_dev->bypass_soft_reset = bypass_soft_reset;

	/* opi5: mainline's nodes reset per core; see rknpu_core_reset() */
	if (!rknpu_dev->core_pdev[0])
		rknpu_reset_get(rknpu_dev);

	rknpu_dev->num_clks = devm_clk_bulk_get_all(dev, &rknpu_dev->clks);
	if (rknpu_dev->num_clks < 1) {
		LOG_DEV_ERROR(dev, "failed to get clk source for rknpu\n");
		ret = -ENODEV;
		goto err_release_iommu;
	}

	/* opi5: "npu" on mainline's nodes, "clk_npu" in vendor DTs. */
	for (i = 0; i < ARRAY_SIZE(rknpu_clk_npu_names); i++) {
		rknpu_dev->clk_npu = devm_clk_get(dev, rknpu_clk_npu_names[i]);
		/* Only a missing name falls back, not a deferral. */
		if (PTR_ERR_OR_ZERO(rknpu_dev->clk_npu) != -ENOENT) {
			rknpu_dev->clk_npu_name = rknpu_clk_npu_names[i];
			break;
		}
	}
	if (IS_ERR(rknpu_dev->clk_npu)) {
		ret = dev_err_probe(dev, PTR_ERR(rknpu_dev->clk_npu),
				    "failed to get the npu clock\n");
		goto err_release_iommu;
	}

	rknpu_dev->vdd = rknpu_get_supply(dev, "rknpu", "npu");
	if (IS_ERR(rknpu_dev->vdd)) {
		if (PTR_ERR(rknpu_dev->vdd) != -ENODEV) {
			ret = PTR_ERR(rknpu_dev->vdd);
			LOG_DEV_ERROR(
				dev,
				"failed to get vdd regulator for rknpu: %d\n",
				ret);
			goto err_release_iommu;
		}
		rknpu_dev->vdd = NULL;
	}

	rknpu_dev->mem = rknpu_get_supply(dev, "mem", "sram");
	if (IS_ERR(rknpu_dev->mem)) {
		if (PTR_ERR(rknpu_dev->mem) != -ENODEV) {
			ret = PTR_ERR(rknpu_dev->mem);
			LOG_DEV_ERROR(
				dev,
				"failed to get mem regulator for rknpu: %d\n",
				ret);
			goto err_release_iommu;
		}
		rknpu_dev->mem = NULL;
	}

	spin_lock_init(&rknpu_dev->lock);
	spin_lock_init(&rknpu_dev->irq_lock);
	mutex_init(&rknpu_dev->power_lock);
	mutex_init(&rknpu_dev->reset_lock);
	mutex_init(&rknpu_dev->domain_lock);
	mutex_init(&rknpu_dev->devfreq_lock);
	for (i = 0; i < config->num_irqs; i++) {
		INIT_LIST_HEAD(&rknpu_dev->subcore_datas[i].todo_list);
		init_waitqueue_head(&rknpu_dev->subcore_datas[i].job_done_wq);
		rknpu_dev->subcore_datas[i].task_num = 0;
		/* opi5: on mainline's nodes, each core's windows by name */
		if (rknpu_dev->core_pdev[0]) {
			ret = rknpu_map_core(rknpu_dev, i);
			if (ret) {
				LOG_DEV_ERROR(dev, "failed to map core %d: %d\n",
					      i, ret);
				goto err_release_iommu;
			}
			continue;
		}
		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res) {
			LOG_DEV_ERROR(
				dev,
				"failed to get memory resource for rknpu\n");
			ret = -ENXIO;
			goto err_release_iommu;
		}

		rknpu_dev->base[i] = devm_ioremap_resource(dev, res);
		if (PTR_ERR(rknpu_dev->base[i]) == -EBUSY) {
			rknpu_dev->base[i] = devm_ioremap(dev, res->start,
							  resource_size(res));
		}

		if (IS_ERR(rknpu_dev->base[i])) {
			LOG_DEV_ERROR(dev,
				      "failed to remap register for rknpu\n");
			ret = PTR_ERR(rknpu_dev->base[i]);
			goto err_release_iommu;
		}
		rknpu_dev->cna_base[i] = rknpu_dev->base[i] + 0x1000;
		rknpu_dev->core_base[i] = rknpu_dev->base[i] + 0x3000;
	}

	if (config->bw_priority_length > 0) {
		rknpu_dev->bw_priority_base =
			devm_ioremap(dev, config->bw_priority_addr,
				     config->bw_priority_length);
		if (IS_ERR(rknpu_dev->bw_priority_base)) {
			LOG_DEV_ERROR(
				rknpu_dev->dev,
				"failed to remap bw priority register for rknpu\n");
			rknpu_dev->bw_priority_base = NULL;
		}
	}

	if (!rknpu_dev->bypass_irq_handler) {
		ret = rknpu_register_irq(pdev, rknpu_dev);
		if (ret)
			goto err_release_iommu;
	} else {
		LOG_DEV_WARN(dev, "bypass irq handler!\n");
	}

	rknpu_dev->miscdev.minor = MISC_DYNAMIC_MINOR;
	rknpu_dev->miscdev.name = "rknpu";
	rknpu_dev->miscdev.fops = &rknpu_fops;

	ret = misc_register(&rknpu_dev->miscdev);
	if (ret) {
		LOG_DEV_ERROR(dev, "cannot register miscdev (%d)\n", ret);
		goto err_remove_drv;
	}

	LOG_DEV_INFO(dev, "Initialized %s: v%d.%d.%d for %s\n", DRIVER_DESC,
		     DRIVER_MAJOR, DRIVER_MINOR, DRIVER_PATCHLEVEL,
		     DRIVER_DATE);

	ret = rknpu_fence_context_alloc(rknpu_dev);
	if (ret) {
		LOG_DEV_ERROR(dev,
			      "failed to allocate fence context for rknpu\n");
		goto err_remove_drv;
	}

	platform_set_drvdata(pdev, rknpu_dev);

	pm_runtime_enable(dev);

	if (of_count_phandle_with_args(dev->of_node, "power-domains",
				       "#power-domain-cells") > 1) {
		virt_dev = dev_pm_domain_attach_by_name(dev, "npu0");
		if (!IS_ERR(virt_dev))
			rknpu_dev->genpd_dev_npu0 = virt_dev;
		virt_dev = dev_pm_domain_attach_by_name(dev, "npu1");
		if (!IS_ERR(virt_dev))
			rknpu_dev->genpd_dev_npu1 = virt_dev;
		if (config->num_irqs > 2) {
			virt_dev = dev_pm_domain_attach_by_name(dev, "npu2");
			if (!IS_ERR(virt_dev))
				rknpu_dev->genpd_dev_npu2 = virt_dev;
		}
		rknpu_dev->multiple_domains = true;
	}

	ret = rknpu_power_on(rknpu_dev);
	if (ret)
		goto err_detach_pm;

	rknpu_devfreq_init(rknpu_dev);

	// set default power put delay to 3s
	rknpu_dev->power_put_delay = 3000;
	rknpu_dev->power_off_wq =
		create_freezable_workqueue("rknpu_power_off_wq");
	if (!rknpu_dev->power_off_wq) {
		LOG_DEV_ERROR(dev, "rknpu couldn't create power_off workqueue");
		ret = -ENOMEM;
		goto err_devfreq_remove;
	}
	INIT_DEFERRABLE_WORK(&rknpu_dev->power_off_work,
			     rknpu_power_off_delay_work);

	if (rknpu_dev->iommu_en)
		rknpu_iommu_init_domain(rknpu_dev);

	/*
	 * opi5: power off from the delayed work: the driver core keeps the IOMMU
	 * resumed until probe returns.
	 */
	atomic_set(&rknpu_dev->power_refcount, 1);
	rknpu_power_put_delay(rknpu_dev);
	atomic_set(&rknpu_dev->cmdline_power_refcount, 0);
	atomic_set(&rknpu_dev->iommu_domain_refcount, 0);

	rknpu_debugger_init(rknpu_dev);
	rknpu_init_timer(rknpu_dev);

	return 0;

err_devfreq_remove:
	rknpu_devfreq_remove(rknpu_dev);
	rknpu_power_off(rknpu_dev);

err_detach_pm:
	if (rknpu_dev->multiple_domains) {
		if (rknpu_dev->genpd_dev_npu2)
			dev_pm_domain_detach(rknpu_dev->genpd_dev_npu2, true);
		if (rknpu_dev->genpd_dev_npu1)
			dev_pm_domain_detach(rknpu_dev->genpd_dev_npu1, true);
		if (rknpu_dev->genpd_dev_npu0)
			dev_pm_domain_detach(rknpu_dev->genpd_dev_npu0, true);
	}
	pm_runtime_disable(dev);

err_remove_drv:
	misc_deregister(&(rknpu_dev->miscdev));

err_release_iommu:
	if (rknpu_dev->iommu_en) {
		if (rknpu_dev->iommu_group)
			iommu_group_put(rknpu_dev->iommu_group);
	} else {
		of_reserved_mem_device_release(dev);
	}

	return ret;
}

static void rknpu_remove(struct platform_device *pdev)
{
	struct rknpu_device *rknpu_dev = platform_get_drvdata(pdev);
	int i = 0;

	if (rknpu_is_subcore(&pdev->dev))
		return;

	cancel_delayed_work_sync(&rknpu_dev->power_off_work);
	destroy_workqueue(rknpu_dev->power_off_wq);

	rknpu_debugger_remove(rknpu_dev);
	rknpu_cancel_timer(rknpu_dev);

	for (i = 0; i < rknpu_dev->config->num_irqs; i++) {
		WARN_ON(rknpu_dev->subcore_datas[i].job);
		WARN_ON(!list_empty(&rknpu_dev->subcore_datas[i].todo_list));
	}

	if (rknpu_dev->iommu_en) {
		rknpu_iommu_free_domains(rknpu_dev);
		iommu_group_put(rknpu_dev->iommu_group);
	}

	misc_deregister(&(rknpu_dev->miscdev));

	rknpu_devfreq_remove(rknpu_dev);

	mutex_lock(&rknpu_dev->power_lock);
	if (atomic_read(&rknpu_dev->power_refcount) > 0)
		rknpu_power_off(rknpu_dev);
	mutex_unlock(&rknpu_dev->power_lock);

	if (rknpu_dev->multiple_domains) {
		if (rknpu_dev->genpd_dev_npu0)
			dev_pm_domain_detach(rknpu_dev->genpd_dev_npu0, true);
		if (rknpu_dev->genpd_dev_npu1)
			dev_pm_domain_detach(rknpu_dev->genpd_dev_npu1, true);
		if (rknpu_dev->genpd_dev_npu2)
			dev_pm_domain_detach(rknpu_dev->genpd_dev_npu2, true);
	}

	pm_runtime_disable(&pdev->dev);
}

#ifdef CONFIG_PM_SLEEP
static int rknpu_suspend(struct device *dev)
{
	struct rknpu_device *rknpu_dev = dev_get_drvdata(dev);
	int ret;

	if (rknpu_is_subcore(dev))
		return pm_runtime_force_suspend(dev);

	ret = rknpu_power_get(rknpu_dev);
	if (ret)
		return ret;

	/* opi5: the domains go off in suspend; see rknpu_devfreq_park() */
	rknpu_devfreq_lock(rknpu_dev);
	ret = rknpu_devfreq_park(rknpu_dev);
	rknpu_devfreq_unlock(rknpu_dev);
	if (ret) {
		rknpu_power_put(rknpu_dev);
		return ret;
	}

	ret = pm_runtime_force_suspend(dev);
	if (ret) {
		rknpu_devfreq_lock(rknpu_dev);
		rknpu_devfreq_unpark(rknpu_dev);
		rknpu_devfreq_unlock(rknpu_dev);
		rknpu_power_put(rknpu_dev);
		return ret;
	}

	return 0;
}

static int rknpu_resume(struct device *dev)
{
	struct rknpu_device *rknpu_dev = dev_get_drvdata(dev);

	if (rknpu_is_subcore(dev))
		return pm_runtime_force_resume(dev);

	/* opi5: genpd powered the domains back on in resume_noirq;
	 * the hold from rknpu_suspend() keeps them on. */
	rknpu_devfreq_lock(rknpu_dev);
	rknpu_devfreq_unpark(rknpu_dev);
	rknpu_devfreq_unlock(rknpu_dev);
	rknpu_power_put_delay(rknpu_dev);

	return pm_runtime_force_resume(dev);
}
#endif

static int rknpu_runtime_suspend(struct device *dev)
{
	struct rknpu_subcore *sub = dev_get_drvdata(dev);

	if (rknpu_is_subcore(dev)) {
		clk_bulk_disable_unprepare(sub->num_clks, sub->clks);
		return 0;
	}
	return rknpu_devfreq_runtime_suspend(dev);
}

static int rknpu_runtime_resume(struct device *dev)
{
	struct rknpu_subcore *sub = dev_get_drvdata(dev);

	if (rknpu_is_subcore(dev))
		return clk_bulk_prepare_enable(sub->num_clks, sub->clks);
	return rknpu_devfreq_runtime_resume(dev);
}

static const struct dev_pm_ops rknpu_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(rknpu_suspend, rknpu_resume) SET_RUNTIME_PM_OPS(
		rknpu_runtime_suspend, rknpu_runtime_resume, NULL)
};

static struct platform_driver rknpu_driver = {
	.probe = rknpu_probe,
	.remove = rknpu_remove,
	.driver = {
		.owner = THIS_MODULE,
		.name = "RKNPU",
		.pm = &rknpu_pm_ops,
		.of_match_table = of_match_ptr(rknpu_of_match),
	},
	/* opi5: cores 1 and 2 of mainline's nodes use core 0's IOMMU domain */
	.driver_managed_dma = true,
};

static int rknpu_init(void)
{
	return platform_driver_register(&rknpu_driver);
}

static void rknpu_exit(void)
{
	platform_driver_unregister(&rknpu_driver);
}

late_initcall(rknpu_init);
module_exit(rknpu_exit);

MODULE_DESCRIPTION("RKNPU driver");
MODULE_AUTHOR("Felix Zeng <felix.zeng@rock-chips.com>");
MODULE_ALIAS("rockchip-rknpu");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(RKNPU_GET_DRV_VERSION_STRING(DRIVER_MAJOR, DRIVER_MINOR,
					    DRIVER_PATCHLEVEL));
MODULE_IMPORT_NS("DMA_BUF");
