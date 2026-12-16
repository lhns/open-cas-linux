/*
* Copyright(c) 2012-2022 Intel Corporation
* Copyright(c) 2024-2025 Huawei Technologies
* Copyright(c) 2026 Unvertical
* SPDX-License-Identifier: BSD-3-Clause
*/

#include "threads.h"
#include "cas_cache.h"

#define MAX_THREAD_NAME_SIZE 48

struct cas_thread_info {
	char name[MAX_THREAD_NAME_SIZE];
	void *sync_data;
	atomic_t stop;
	atomic_t kicked;
	struct completion compl;
	struct completion sync_compl;
	wait_queue_head_t wq;
	struct task_struct *thread;
};

/* Requests run under one plug before it is flushed */
#define CAS_QUEUE_PLUG_BATCH 128

/*
 * Requests run here, not in the submitter's context, so the submitter's plug
 * never sees their bottom bios. Plug them here instead, in batches: adjacent
 * bios of consecutive requests (e.g. 4 KiB page writeback) then merge. A plug
 * only delays dispatch, until the batch ends or the thread sleeps;
 * cond_resched() does not flush it, so the batch bounds how long a bio can
 * wait while the queue stays busy. OCF's hash-bucket locks busy-wait, and
 * their holder can sleep on I/O plugged here (cleaner core writes in
 * wbt_wait), so a hash-bucket spin dispatches the plug when it yields
 * (env_cond_resched()).
 */
static void _cas_io_queue_run(ocf_queue_t q)
{
	struct blk_plug plug;
	unsigned int n;

	while (ocf_queue_pending_io(q)) {
		blk_start_plug(&plug);
		for (n = 0; n < CAS_QUEUE_PLUG_BATCH && ocf_queue_pending_io(q); n++)
			ocf_queue_run_single(q);
		blk_finish_plug(&plug);
		cond_resched();
	}
}

static int _cas_io_queue_thread(void *data)
{
	ocf_queue_t q = data;
	struct cas_thread_info *info;

	BUG_ON(!q);

	/* complete the creation of the thread */
	info = ocf_queue_get_priv(q);
	BUG_ON(!info);

	CAS_DAEMONIZE(info->thread->comm);

	complete(&info->compl);

	/* Continue working until signaled to exit. */
	do {
		/* Wait until there are completed read misses from the HDDs,
		 * or a stop.
		 */
		wait_event_interruptible(info->wq, ocf_queue_pending_io(q) ||
				atomic_read(&info->stop));

		_cas_io_queue_run(q);

	} while (!atomic_read(&info->stop) || ocf_queue_pending_io(q));

	WARN(ocf_queue_pending_io(q), "Still pending IO requests\n");

	/* If we get here, then thread was signalled to terminate.
	 * So, let's complete and exit.
	 */
	CAS_COMPLETE_AND_EXIT(&info->compl, 0);

	return 0;
}

static void _cas_cleaner_complete(ocf_cleaner_t c, uint32_t interval)
{
	struct cas_thread_info *info = ocf_cleaner_get_priv(c);
	uint32_t *ms = info->sync_data;

	*ms = interval;
	complete(&info->sync_compl);
}

static int _cas_cleaner_thread(void *data)
{
	ocf_cleaner_t c = data;
	ocf_cache_t cache = ocf_cleaner_get_cache(c);
	struct cache_priv *cache_priv = ocf_cache_get_priv(cache);
	struct cas_thread_info *info;
	uint32_t ms;
	ocf_queue_t queue;

	BUG_ON(!c);

	ENV_BUG_ON(!cache_priv);
	/* complete the creation of the thread */
	info = ocf_cleaner_get_priv(c);
	BUG_ON(!info);

	CAS_DAEMONIZE(info->thread->comm);

	complete(&info->compl);

	info->sync_data = &ms;
	ocf_cleaner_set_cmpl(c, _cas_cleaner_complete);

	do {
		if (atomic_read(&info->stop))
			break;

		atomic_set(&info->kicked, 0);
		init_completion(&info->sync_compl);
		/* Not a foreground queue: its stages sleep on the core */
		queue = cache_priv->cleaner_queue;
		ocf_cleaner_run(c, queue);
		wait_for_completion(&info->sync_compl);

		/*
		 * In case of nop cleaning policy we don't want to perform cleaning
		 * until cleaner_kick() is called.
		 */
		if (ms == OCF_CLEANER_DISABLE) {
			wait_event_interruptible(info->wq, atomic_read(&info->kicked) ||
					atomic_read(&info->stop));
		} else {
			wait_event_interruptible_timeout(info->wq,
					atomic_read(&info->kicked) || atomic_read(&info->stop),
					msecs_to_jiffies(ms));
		}
	} while (true);

	CAS_COMPLETE_AND_EXIT(&info->compl, 0);

	return 0;
}

static int _cas_create_thread(struct cas_thread_info **pinfo,
		int (*threadfn)(void *), void *priv, int cpu,
		const char *fmt, ...)
{
	struct cas_thread_info *info;
	struct task_struct *thread;
	va_list args;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	atomic_set(&info->stop, 0);
	init_completion(&info->compl);
	init_completion(&info->sync_compl);
	init_waitqueue_head(&info->wq);

	va_start(args, fmt);
	vsnprintf(info->name, sizeof(info->name), fmt, args);
	va_end(args);

	thread = kthread_create(threadfn, priv, "%s", info->name);
	if (IS_ERR(thread)) {
		kfree(info);
		/* Propagate error code as PTR_ERR */
		return PTR_ERR(thread);
	}
	info->thread = thread;

	/* Affinitize thread to core */
	if (cpu != CAS_CPUS_ALL)
		kthread_bind(thread, cpu);

	if (pinfo)
		*pinfo = info;

	return 0;

}

static void _cas_start_thread(struct cas_thread_info *info)
{
	wake_up_process(info->thread);
	wait_for_completion(&info->compl);

	printk(KERN_DEBUG "Thread %s started\n", info->name);
}

static void _cas_stop_thread(struct cas_thread_info *info)
{
	if (info && info->thread) {
		reinit_completion(&info->compl);
		atomic_set(&info->stop, 1);
		wake_up(&info->wq);
		wait_for_completion(&info->compl);
		printk(KERN_DEBUG "Thread %s stopped\n", info->name);
	}
	kfree(info);
}

/*
 * @fmt gets the cache number and then @cpu, so a format may leave the CPU out
 * @bind_cpu: CPU to bind the thread to, CAS_CPUS_ALL for none
 */
static int _cas_create_queue_thread(ocf_cache_t cache, ocf_queue_t q,
		int bind_cpu, const char *fmt, int cpu)
{
	struct cas_thread_info *info;
	const char *cache_num = ocf_cache_get_name(cache) + 5;
	int result;

	result = _cas_create_thread(&info, _cas_io_queue_thread, q, bind_cpu,
			fmt, cache_num, cpu);
	if (!result) {
		ocf_queue_set_priv(q, info);
		_cas_start_thread(info);
	}

	return result;
}

int cas_create_queue_thread(ocf_cache_t cache, ocf_queue_t q, int cpu)
{
	if (cpu == CAS_CPUS_ALL)
		return _cas_create_queue_thread(cache, q, cpu, "cas_mngt_%s", 0);

	return _cas_create_queue_thread(cache, q, cpu, "cas_io_%s_%d", cpu);
}

/* Same thread body as the I/O queues, not bound to a CPU */
int cas_create_cleaner_queue_thread(ocf_cache_t cache, ocf_queue_t q)
{
	return _cas_create_queue_thread(cache, q, CAS_CPUS_ALL, "cas_clq_%s", 0);
}

void cas_kick_queue_thread(ocf_queue_t q)
{
	struct cas_thread_info *info = ocf_queue_get_priv(q);
	wake_up(&info->wq);
}


void cas_stop_queue_thread(ocf_queue_t q)
{
	struct cas_thread_info *info = ocf_queue_get_priv(q);
	ocf_queue_set_priv(q, NULL);
	_cas_stop_thread(info);
}

int cas_create_cleaner_thread(ocf_cleaner_t c)
{
	struct cas_thread_info *info;
	ocf_cache_t cache = ocf_cleaner_get_cache(c);
	int result;

	result = _cas_create_thread(&info, _cas_cleaner_thread, c,
			CAS_CPUS_ALL, "cas_cl_%s",
			ocf_cache_get_name(cache));
	if (!result) {
		ocf_cleaner_set_priv(c, info);
		_cas_start_thread(info);
	}

	return result;
}

void cas_kick_cleaner_thread(ocf_cleaner_t c)
{
	struct cas_thread_info *info = ocf_cleaner_get_priv(c);
	atomic_set(&info->kicked, 1);
	wake_up(&info->wq);
}

void cas_stop_cleaner_thread(ocf_cleaner_t c)
{
	struct cas_thread_info *info = ocf_cleaner_get_priv(c);
	_cas_stop_thread(info);
	ocf_cleaner_set_priv(c, NULL);
}

