// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the MPP service (rk_vcodec): the userspace request ABI, the ioctl
 * command filter, the register request bounds, the RKVDEC2 CCU timeout and the PMU bus idle
 * request.
 *
 * Expected values are literals, not the driver's macros, so a changed macro fails here.
 */
#include <kunit/test.h>
#include <linux/regmap.h>
#include <linux/stddef.h>
#include <linux/string.h>

#include "mpp_debug.h"
#include "mpp_common.h"
#include "mpp_rkvdec2_link.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

/* include/uapi/linux/rk-mpp.h: what librockchip_mpp is built against. */
static void mpp_uapi_request_layout(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, sizeof(struct mpp_request), (size_t)24);
	KUNIT_EXPECT_EQ(test, offsetof(struct mpp_request, cmd), (size_t)0);
	KUNIT_EXPECT_EQ(test, offsetof(struct mpp_request, flags), (size_t)4);
	KUNIT_EXPECT_EQ(test, offsetof(struct mpp_request, size), (size_t)8);
	KUNIT_EXPECT_EQ(test, offsetof(struct mpp_request, offset), (size_t)12);
	KUNIT_EXPECT_EQ(test, offsetof(struct mpp_request, data), (size_t)16);
	KUNIT_EXPECT_EQ(test, sizeof(struct mpp_bat_msg), (size_t)16);
}

static void mpp_uapi_ioctls(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, MPP_IOC_CFG_V1, 0x40047601U);
	KUNIT_EXPECT_EQ(test, MPP_IOC_CFG_V2, 0x40047602U);
}

static void mpp_uapi_commands(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, MPP_CMD_QUERY_HW_SUPPORT, 0x000);
	KUNIT_EXPECT_EQ(test, MPP_CMD_QUERY_HW_ID, 0x001);
	KUNIT_EXPECT_EQ(test, MPP_CMD_QUERY_CMD_SUPPORT, 0x002);
	KUNIT_EXPECT_EQ(test, MPP_CMD_INIT_CLIENT_TYPE, 0x100);
	KUNIT_EXPECT_EQ(test, MPP_CMD_INIT_DRIVER_DATA, 0x101);
	KUNIT_EXPECT_EQ(test, MPP_CMD_INIT_TRANS_TABLE, 0x102);
	KUNIT_EXPECT_EQ(test, MPP_CMD_SET_REG_WRITE, 0x200);
	KUNIT_EXPECT_EQ(test, MPP_CMD_SET_REG_READ, 0x201);
	KUNIT_EXPECT_EQ(test, MPP_CMD_SET_REG_ADDR_OFFSET, 0x202);
	KUNIT_EXPECT_EQ(test, MPP_CMD_SET_RCB_INFO, 0x203);
	KUNIT_EXPECT_EQ(test, MPP_CMD_SET_SESSION_FD, 0x204);
	KUNIT_EXPECT_EQ(test, MPP_CMD_POLL_HW_FINISH, 0x300);
	KUNIT_EXPECT_EQ(test, MPP_CMD_POLL_HW_IRQ, 0x301);
	KUNIT_EXPECT_EQ(test, MPP_CMD_RESET_SESSION, 0x400);
	KUNIT_EXPECT_EQ(test, MPP_CMD_TRANS_FD_TO_IOVA, 0x401);
	KUNIT_EXPECT_EQ(test, MPP_CMD_RELEASE_FD, 0x402);
	KUNIT_EXPECT_EQ(test, MPP_CMD_SEND_CODEC_INFO, 0x403);
}

static void mpp_uapi_flags(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, MPP_FLAGS_MULTI_MSG, 0x00000001);
	KUNIT_EXPECT_EQ(test, MPP_FLAGS_LAST_MSG, 0x00000002);
	KUNIT_EXPECT_EQ(test, MPP_FLAGS_REG_FD_NO_TRANS, 0x00000004);
	KUNIT_EXPECT_EQ(test, MPP_FLAGS_SCL_FD_NO_TRANS, 0x00000008);
	KUNIT_EXPECT_EQ(test, MPP_FLAGS_REG_NO_OFFSET, 0x00000010);
	KUNIT_EXPECT_EQ(test, MPP_FLAGS_SECURE_MODE, 0x00010000);
	KUNIT_EXPECT_EQ(test, MPP_BAT_MSG_DONE, 0x00000001);
}

static struct kunit_case mpp_uapi_cases[] = {
	KUNIT_CASE(mpp_uapi_request_layout),
	KUNIT_CASE(mpp_uapi_ioctls),
	KUNIT_CASE(mpp_uapi_commands),
	KUNIT_CASE(mpp_uapi_flags),
	{}
};

static struct kunit_suite mpp_uapi_suite = {
	.name = "mpp_uapi",
	.test_cases = mpp_uapi_cases,
};

/* The commands mpp_check_cmd_v1() lets through: each group from its base to its BUTT. */
static bool mpp_cmd_known(u32 cmd)
{
	return cmd <= 0x002 ||
	       (cmd >= 0x100 && cmd <= 0x102) ||
	       (cmd >= 0x200 && cmd <= 0x204) ||
	       (cmd >= 0x300 && cmd <= 0x301) ||
	       (cmd >= 0x400 && cmd <= 0x403);
}

static void mpp_cmd_low_range(struct kunit *test)
{
	u32 cmd;

	for (cmd = 0; cmd < 0x1000; cmd++)
		KUNIT_EXPECT_EQ_MSG(test, mpp_check_cmd_v1(cmd),
				    mpp_cmd_known(cmd) ? 0 : -EINVAL, "cmd 0x%x", cmd);
}

static void mpp_cmd_high(struct kunit *test)
{
	static const u32 cmds[] = { 0x1000, 0x10200, 0x7fffffff, 0x80000000, 0xfffffffe,
				    0xffffffff };
	int i;

	for (i = 0; i < ARRAY_SIZE(cmds); i++)
		KUNIT_EXPECT_EQ_MSG(test, mpp_check_cmd_v1(cmds[i]), -EINVAL,
				    "cmd 0x%x", cmds[i]);
}

static struct kunit_case mpp_cmd_cases[] = {
	KUNIT_CASE(mpp_cmd_low_range),
	KUNIT_CASE(mpp_cmd_high),
	{}
};

static struct kunit_suite mpp_cmd_suite = {
	.name = "mpp_cmd",
	.test_cases = mpp_cmd_cases,
};

/* A 0x40-byte register window at offset 0x100, the whole of it writable. */
struct mpp_check_req_case {
	const char *name;
	u32 offset, size;
	int ret;
	u32 size_after;
};

static const struct mpp_check_req_case mpp_check_req_cases[] = {
	{ "whole window", 0x100, 0x40, 0, 0x40 },
	{ "inside", 0x110, 0x10, 0, 0x10 },
	{ "last word", 0x13c, 0x4, 0, 0x4 },
	{ "below the base", 0xfc, 0x8, -EINVAL },
	{ "at the end", 0x140, 0x4, -EINVAL },
	{ "past the end", 0x200, 0x4, -EINVAL },
	/* Cut to what fits, not to the excess. */
	{ "straddling the end", 0x130, 0x20, 0, 0x10 },
	/* offset + size wraps a u32 to 4. */
	{ "size wrapping a u32", 0x108, 0xfffffffc, 0, 0x38 },
	/* Negative as an int, which passed every check in the BSP. */
	{ "offset 2 GB", 0x80000000, 0x4, -EINVAL },
	{ "offset 0xffffffff", 0xffffffff, 0x2, -EINVAL },
};

static void mpp_check_req_desc(const struct mpp_check_req_case *c, char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(mpp_check_req, mpp_check_req_cases, mpp_check_req_desc);

static void mpp_check_req_bounds(struct kunit *test)
{
	const struct mpp_check_req_case *c = test->param_value;
	struct mpp_request req = {
		.cmd = 0x200,
		.offset = c->offset,
		.size = c->size,
	};

	KUNIT_EXPECT_EQ(test, mpp_check_req(&req, 0x100, 0x40, 0, 0x40), c->ret);
	if (!c->ret)
		KUNIT_EXPECT_EQ(test, req.size, c->size_after);
}

/* off_s: a request must reach it. off_e: must be inside the window. */
static void mpp_check_req_window(struct kunit *test)
{
	struct mpp_request req = { .cmd = 0x200, .offset = 0x100, .size = 0x10 };

	KUNIT_EXPECT_EQ(test, mpp_check_req(&req, 0x100, 0x40, 0x10, 0x40), 0);
	KUNIT_EXPECT_EQ(test, mpp_check_req(&req, 0x100, 0x40, 0x11, 0x40), -EINVAL);
	KUNIT_EXPECT_EQ(test, mpp_check_req(&req, 0x100, 0x40, 0, 0x41), -EINVAL);
	KUNIT_EXPECT_EQ(test, mpp_check_req(&req, -1, 0x40, 0, 0x40), -EINVAL);
	KUNIT_EXPECT_EQ(test, mpp_check_req(&req, 0x100, -1, 0, 0), -EINVAL);
}

/* A full task refuses another buffer before looking at the fd (4060). */
static void mpp_attach_fd_full(struct kunit *test)
{
	struct mpp_session *session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	struct mpp_task *task = kunit_kzalloc(test, sizeof(*task), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test, task);
	task->session = session;
	task->mem_count = ARRAY_SIZE(task->mem_regions);
	KUNIT_EXPECT_EQ(test, PTR_ERR(mpp_task_attach_fd(task, 1)), -ENOMEM);
	KUNIT_EXPECT_EQ(test, task->mem_count, (u32)ARRAY_SIZE(task->mem_regions));
}

static struct kunit_case mpp_check_req_test_cases[] = {
	KUNIT_CASE_PARAM(mpp_check_req_bounds, mpp_check_req_gen_params),
	KUNIT_CASE(mpp_check_req_window),
	KUNIT_CASE(mpp_attach_fd_full),
	{}
};

static struct kunit_suite mpp_check_req_suite = {
	.name = "mpp_check_req",
	.test_cases = mpp_check_req_test_cases,
};

static void rkvdec2_ccu_timeout_thresholds(struct kunit *test)
{
	static const struct {
		u32 pixels, threshold;
	} cases[] = {
		{ 0, 0xefffff },
		{ 1920 * 1080 - 1, 0xefffff },
		{ 1920 * 1080, 0x2cfffff },
		{ 4096 * 2304 - 1, 0x2cfffff },
		/* 120 ms at 786.432 MHz; the BSP's 0x4ffffff (106.7 ms) reset 4K streams. */
		{ 4096 * 2304, 0x59fffff },
		{ 7680 * 4320, 0x59fffff },
	};
	struct rkvdec2_task *task = kunit_kzalloc(test, sizeof(*task), GFP_KERNEL);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, task);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		task->pixels = cases[i].pixels;
		KUNIT_EXPECT_EQ_MSG(test, rkvdec2_ccu_get_timeout_threshold(task),
				    cases[i].threshold, "%u pixels", cases[i].pixels);
	}
}

static struct kunit_case rkvdec2_ccu_timeout_cases[] = {
	KUNIT_CASE(rkvdec2_ccu_timeout_thresholds),
	{}
};

static struct kunit_suite rkvdec2_ccu_timeout_suite = {
	.name = "rkvdec2_ccu_timeout",
	.test_cases = rkvdec2_ccu_timeout_cases,
};

/* RK3588's PMU: the request, its ack and the idle status follow unless the bus is stuck. */
struct fake_pmu {
	u32 req, last_write;
	bool stuck;
};

static int fake_pmu_read(void *ctx, unsigned int reg, unsigned int *val)
{
	struct fake_pmu *pmu = ctx;

	*val = (reg == 0x118 || reg == 0x120) && !pmu->stuck ? pmu->req : 0;
	return 0;
}

static int fake_pmu_write(void *ctx, unsigned int reg, unsigned int val)
{
	struct fake_pmu *pmu = ctx;

	if (reg == 0x10c) {
		pmu->last_write = val;
		pmu->req = (pmu->req & ~(val >> 16)) | (val & val >> 16);
	}
	return 0;
}

static struct regmap *fake_pmu_init(struct kunit *test, struct fake_pmu *pmu)
{
	static const struct regmap_config cfg = {
		.reg_bits = 32, .val_bits = 32, .reg_stride = 4, .max_register = 0x1fc,
		.reg_read = fake_pmu_read, .reg_write = fake_pmu_write,
		.fast_io = true, .cache_type = REGCACHE_NONE,
	};
	struct regmap *map = regmap_init(NULL, NULL, pmu, &cfg);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, map);
	return map;
}

/* Rockchip's pm_domains.c: venc0..av1 take req/idle/ack bits 4..9. */
static void mpp_pmu_idle_masks(struct kunit *test)
{
	/* dt-bindings/power/rk3588-power.h's IDs */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(16), 0x010U);	/* VENC0 */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(17), 0x020U);	/* VENC1 */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(14), 0x040U);	/* RKVDEC0 */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(15), 0x080U);	/* RKVDEC1 */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(21), 0x100U);	/* VDPU */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(23), 0x200U);	/* AV1 */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(22), 0U);	/* RGA30 has none */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(8), 0U);		/* NPU */
	KUNIT_EXPECT_EQ(test, mpp_rk3588_pmu_idle_mask(1000), 0U);
}

static void mpp_pmu_idle_round_trip(struct kunit *test)
{
	struct fake_pmu pmu = { .req = 0x010 };	/* venc0 already idled by someone else */
	struct regmap *map = fake_pmu_init(test, &pmu);

	KUNIT_EXPECT_EQ(test, mpp_pmu_set_idle(map, 0x200, true), 0);
	KUNIT_EXPECT_EQ(test, pmu.last_write, 0x02000200U);
	KUNIT_EXPECT_EQ(test, pmu.req, 0x210U);
	KUNIT_EXPECT_EQ(test, mpp_pmu_set_idle(map, 0x200, false), 0);
	KUNIT_EXPECT_EQ(test, pmu.last_write, 0x02000000U);
	KUNIT_EXPECT_EQ(test, pmu.req, 0x010U);
	regmap_exit(map);
}

static void mpp_pmu_idle_stuck(struct kunit *test)
{
	struct fake_pmu pmu = { .stuck = true };
	struct regmap *map = fake_pmu_init(test, &pmu);

	/* Times out (Rockchip's panics), and the release still clears the request. */
	KUNIT_EXPECT_EQ(test, mpp_pmu_set_idle(map, 0x200, true), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, mpp_pmu_set_idle(map, 0x200, false), 0);
	KUNIT_EXPECT_EQ(test, pmu.req, 0U);
	regmap_exit(map);
}

static struct kunit_case mpp_pmu_idle_cases[] = {
	KUNIT_CASE(mpp_pmu_idle_masks),
	KUNIT_CASE(mpp_pmu_idle_round_trip),
	KUNIT_CASE(mpp_pmu_idle_stuck),
	{}
};

static struct kunit_suite mpp_pmu_idle_suite = {
	.name = "mpp_pmu_idle",
	.test_cases = mpp_pmu_idle_cases,
};

kunit_test_suites(&mpp_uapi_suite, &mpp_cmd_suite, &mpp_check_req_suite,
		  &rkvdec2_ccu_timeout_suite, &mpp_pmu_idle_suite);

MODULE_DESCRIPTION("KUnit tests for the Rockchip MPP service");
MODULE_LICENSE("GPL");
