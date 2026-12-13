/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 *
 * Author:
 *	Cerf Yu <cerf.yu@rock-chips.com>
 *	Huang Lee <Putin.li@rock-chips.com>
 */

#ifndef _RGA_DEBUGGER_H_
#define _RGA_DEBUGGER_H_

#include "rga_drv.h"

#define DEBUGGER_EN(name) (unlikely(false))

void rga_request_task_debug_info(struct seq_file *m, struct rga_req *req);
static inline void rga_dump_job_image(struct rga_job *dump_job)
{
}

#endif /* #ifndef _RGA_DEBUGGER_H_ */

