/*
 * SPDX-License-Identifier: GPL-2.0
 * Copyright (c) 2024 Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2024 Tejun Heo <tj@kernel.org>
 * Copyright (c) 2024 Emil Tsalapatis <etsal@meta.com>
 */

#include <scx/common.bpf.h>
#include <lib/alloc/bpf_helpers_local.h>
#include <lib/sdt_task.h>

/*
 * Task BPF map entry recording the task's assigned ID and pointing to the data
 * area allocated in arena.
 */
struct scx_task_map_val {
	union sdt_id		tid;
	__u64			tptr;
	void __arena		*data;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct scx_task_map_val);
} scx_task_map SEC(".maps");

struct scx_allocator scx_task_allocator;

__hidden
void __arena *scx_task_alloc(struct task_struct *p)
{
	struct scx_task_map_val *mval;
	void __arena *data;

	mval = bpf_task_storage_get(&scx_task_map, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!mval) {
		scx_bpf_error("bpf_task_storage_get failed");
		return NULL;
	}

	data = scx_alloc(&scx_task_allocator);
	if (unlikely(!data)) {
		scx_bpf_error("scx_alloc failed");
		return NULL;
	}

	mval->tid = sdt_tailer(&scx_task_allocator, data)->tid;
	mval->tptr = (__u64) p;
	WRITE_ONCE(mval->data, data);

	return data;
}

__hidden
int scx_task_init(__u64 data_size, __u64 align)
{
	return scx_alloc_init(&scx_task_allocator, data_size, align);
}

/*
 * scx_task_enable() caches @p's data pointer in p->scx.bpf_priv with this
 * scheduler's tag in the upper 32 bits and the pointer's lower 32 bits below.
 * The field holds whatever the scheduler owning @p stored, so the tag tells the
 * lookups whether the value is ours.
 *
 * The tag is the scheduler's id from scx_bpf_sched_id() with bit 31 set. Ids
 * are never reused. An arena pointer is a user space address, whose most
 * significant bit is always zero. Bit 31 of the tag is the most significant
 * bit of p->scx.bpf_priv, and setting it to 1 makes the cached value an
 * invalid user space address, for foolproofing.
 *
 * An arena never crosses a 4G boundary, so all its pointers share the same
 * upper 32 bits, and a lookup rebuilds the pointer from them.
 *
 * scx_task_key holds those upper 32 bits with the tag in the lower 32. The
 * first scx_task_enable() sets it, from ops.enable() where the scheduler is
 * known, in one store, and it never changes. A lookup that sees it unset falls
 * back to task storage.
 *
 * Bit layouts, with id from scx_bpf_sched_id(), 1 <= id < 2^31:
 *
 *   scx_task_key
 *     63-32  upper 32 bits of the arena's pointers
 *     31     1, SCX_TASK_TAG_BIT
 *     30-0   id
 *
 *   p->scx.bpf_priv
 *     63     1, SCX_TASK_TAG_BIT
 *     62-32  id
 *     31-0   lower 32 bits of @p's data pointer
 *
 * A lookup takes p->scx.bpf_priv when its bits 63-32 equal the key's bits
 * 31-0, and returns the key's bits 63-32 joined with p->scx.bpf_priv's bits
 * 31-0.
 *
 * Any other nonzero p->scx.bpf_priv was stored by the scheduler that owns @p,
 * which is not this one, so the lookup returns NULL. A zero p->scx.bpf_priv or
 * an unset key says nothing about the owner, and the lookup falls back to task
 * storage.
 */
static u64 scx_task_key;

#define SCX_TASK_TAG_BIT	(1U << 31)

__hidden
void __arena *__scx_task_data(struct task_struct *p)
{
	struct scx_task_map_val *mval;
	u64 key = READ_ONCE(scx_task_key);
	__u64 data;

	scx_arena_subprog_init();

	data = scx_bpf_task_priv(p);
	if (key && data) {
		if ((u32)(data >> 32) == (u32)key)
			return (void __arena *)((key & ~0xffffffffULL) | (u32)data);
		/* Set by the scheduler owning @p, which is not this one */
		return NULL;
	}

	mval = bpf_task_storage_get(&scx_task_map, p, 0, 0);
	if (unlikely(!mval))
		return NULL;

	return READ_ONCE(mval->data);
}

__hidden
bool scx_task_enable(struct task_struct *p)
{
	struct scx_task_map_val *mval;
	void __arena *data;
	u64 key = READ_ONCE(scx_task_key);
	u64 id;

	scx_arena_subprog_init();

	mval = bpf_task_storage_get(&scx_task_map, p, 0, 0);
	if (unlikely(!mval))
		return false;

	data = READ_ONCE(mval->data);
	if (unlikely(!data))
		return false;

	if (unlikely(!key)) {
		id = scx_bpf_sched_id();
		if (unlikely(!id || id >= SCX_TASK_TAG_BIT))
			return false;
		key = ((__u64)data & ~0xffffffffULL) | SCX_TASK_TAG_BIT | (u32)id;
		WRITE_ONCE(scx_task_key, key);
	}

	return scx_bpf_task_set_priv(p, (u64)(u32)key << 32 | (u32)(__u64)data);
}

__hidden
void __arena *scx_task_data(struct task_struct *p)
{
	void __arena *data = __scx_task_data(p);

	if (unlikely(!data))
		scx_err_loc("no task data");

	return data;
}

/*
 * Repeated and concurrent frees are no-ops: whoever claims the pointer frees
 * the allocation. The task_storage entry is left for the kernel to reclaim
 * when the task itself is freed, which takes the immediate free path and keeps
 * task exit off RCU-tasks-trace deferral.
 */
__hidden
void scx_task_free(struct task_struct *p)
{
	struct scx_task_map_val *mval;
	void __arena *data;

	scx_arena_subprog_init();

	/* The kernel clears it only after ops.exit_task() */
	scx_bpf_task_set_priv(p, 0);

	mval = bpf_task_storage_get(&scx_task_map, p, 0, 0);
	if (unlikely(!mval))
		return;

	data = (void __arena *)__sync_lock_test_and_set((__u64 *)&mval->data, 0);
	if (unlikely(!data))
		return;

	scx_free(&scx_task_allocator, data);
}

static struct scx_urcu scx_task_urcu;

/*
 * The deferred counterpart of scx_task_free(): queue @p's allocation, if any,
 * for freeing after a grace period, currently provided by the scx_urcu
 * machinery in lib/sdt_alloc.bpf.c. For free path hooks: absence is not an
 * error and repeated calls are no-ops, the first caller claims the allocation.
 */
__hidden
void scx_task_free_rcu(struct task_struct *p)
{
	struct scx_task_map_val *mval;
	void __arena *data;

	scx_arena_subprog_init();

	/* The kernel clears it only after ops.exit_task() */
	scx_bpf_task_set_priv(p, 0);

	mval = bpf_task_storage_get(&scx_task_map, p, 0, 0);
	if (unlikely(!mval))
		return;

	data = (void __arena *)__sync_lock_test_and_set((__u64 *)&mval->data, 0);
	if (unlikely(!data))
		return;

	scx_urcu_free(&scx_task_urcu, &scx_task_allocator, data);
}

/* scx_urcu driver programs, discovered by name and run by the userspace side */
SEC("syscall")
int scx_urcu_task_pending(void *ctx)
{
	return scx_urcu_pending(&scx_task_urcu);
}

SEC("syscall")
int scx_urcu_task_reclaim(void *ctx)
{
	return scx_urcu_reclaim(&scx_task_urcu, &scx_task_allocator);
}
