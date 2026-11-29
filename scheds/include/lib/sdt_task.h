/*
 * SPDX-License-Identifier: GPL-2.0
 * Copyright (c) 2025 Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2025 Tejun Heo <tj@kernel.org>
 * Copyright (c) 2025 Emil Tsalapatis <etsal@meta.com>
 */
#pragma once

#include "sdt_alloc.h"

#ifdef __BPF__

/*
 * scx_task_data() returns @p's arena data and reports a missing association as
 * an error through scx_err_loc(). __scx_task_data() returns NULL quietly, for
 * callers where absence is expected. Both return borrowed pointers: if removal
 * can race, the lookup and every use must be in the same RCU read-side critical
 * section and removal must use scx_task_free_rcu(). ops.exit_task() runs when
 * the task dies, not when its last reference drops, so a task reference does
 * not keep the data alive.
 */
void __arena *__scx_task_data(struct task_struct *p);
void __arena *scx_task_data(struct task_struct *p);

int scx_task_init(__u64 data_size, __u64 align);

/*
 * scx_task_alloc() allocates @p's data. Call it from ops.init_task() with its
 * @args. On kernels with p->scx.bpf_priv, it also sets the data pointer in
 * @args, so that the lookups take a single load instead of a task storage
 * lookup. The kernel installs the value when @p switches to the scheduler and
 * clears it before ops.exit_task(), after which the lookups fall back to task
 * storage. The cached value carries this scheduler's id, so a lookup of a task
 * whose field another scheduler set returns NULL.
 *
 * __scx_task_alloc() does the allocation and returns the value to set in
 * *@priv, 0 if none. scx_task_alloc() writes it to @args itself, as only the
 * ops.init_task() program can write to its args.
 */
void __arena *__scx_task_alloc(struct task_struct *p, __u64 *priv);
void scx_task_free(struct task_struct *p);
void scx_task_free_rcu(struct task_struct *p);

static __always_inline void __arena *
scx_task_alloc(struct task_struct *p, struct scx_init_task_args *args)
{
	__u64 priv = 0;
	void __arena *data = __scx_task_alloc(p, &priv);

	if (data && priv)
		scx_init_task_args_set_priv(args, priv);
	return data;
}

#endif /* __BPF__ */
