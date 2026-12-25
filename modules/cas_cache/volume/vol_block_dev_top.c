/*
* Copyright(c) 2012-2022 Intel Corporation
* Copyright(c) 2024-2025 Huawei Technologies Co., Ltd.
* Copyright(c) 2026 Unvertical
* SPDX-License-Identifier: BSD-3-Clause
*/

#include "cas_cache.h"
#include "utils/cas_err.h"

static void blkdev_set_bio_data(struct blk_data *data, struct bio *bio)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 14, 0)
	struct bio_vec *bvec;
	uint32_t iter = 0, i = 0;

	bio_for_each_segment(bvec, bio, iter) {
		BUG_ON(i >= data->size);
		data->vec[i] = *bvec;
		i++;
	}
#else
	struct bio_vec bvec;
	struct bvec_iter iter;
	uint32_t i = 0;

	bio_for_each_segment(bvec, bio, iter) {
		BUG_ON(i >= data->size);
		data->vec[i] = bvec;
		i++;
	}
#endif
}

static void blkdev_set_exported_object_flush_fua(ocf_core_t core)
{
	ocf_cache_t cache = ocf_core_get_cache(core);
	ocf_volume_t core_vol = ocf_core_get_volume(core);
	struct bd_object *bd_core_vol;
	struct request_queue *core_q, *exp_q;
	bool flush, fua;
	struct cache_priv *cache_priv = ocf_cache_get_priv(cache);
	bd_core_vol = bd_object(core_vol);

	core_q = cas_disk_get_queue(bd_core_vol->dsk);
	exp_q = cas_exp_obj_get_queue(bd_core_vol->dsk);

	flush = (CAS_CHECK_QUEUE_FLUSH(core_q) ||
			cache_priv->device_properties.flush);
	fua = (CAS_CHECK_QUEUE_FUA(core_q) || cache_priv->device_properties.fua);

	cas_set_queue_flush_fua(exp_q, flush, fua);
}

static void blkdev_set_discard_properties(ocf_cache_t cache,
		struct request_queue *exp_q, struct block_device *core_bd,
		sector_t core_sectors)
{
	struct request_queue *core_q;

	core_q = bdev_get_queue(core_bd);

	cas_set_discard_flag(exp_q);

	CAS_SET_DISCARD_ZEROES_DATA(exp_q->limits, 0);
	if (core_q && cas_has_discard_support(core_bd)) {
		cas_queue_max_discard_sectors(exp_q,
				core_q->limits.max_discard_sectors);
		exp_q->limits.discard_alignment =
			bdev_discard_alignment(core_bd);
		exp_q->limits.discard_granularity =
			core_q->limits.discard_granularity;
	} else {
		cas_queue_max_discard_sectors(exp_q,
				min((uint64_t)core_sectors, (uint64_t)UINT_MAX));
		exp_q->limits.discard_granularity = ocf_cache_get_line_size(cache);
		exp_q->limits.discard_alignment = 0;
	}
}

/**
 * Map geometry of underlying (core) object geometry (sectors etc.)
 * to geometry of exported object.
 */
static int blkdev_core_set_geometry(struct cas_disk *dsk, void *private)
{
	ocf_core_t core;
	ocf_cache_t cache;
	ocf_volume_t core_vol;
	struct request_queue *core_q, *exp_q;
	struct block_device *core_bd;
	sector_t sectors;
	const char *path;
	struct cache_priv *cache_priv;

	BUG_ON(!private);
	core = private;
	cache = ocf_core_get_cache(core);
	core_vol = ocf_core_get_volume(core);
	cache_priv = ocf_cache_get_priv(cache);

	path = ocf_volume_get_uuid(core_vol)->data;

	core_bd = cas_disk_get_blkdev(dsk);
	BUG_ON(!core_bd);

	core_q = cas_bdev_whole(core_bd)->bd_disk->queue;
	exp_q = cas_exp_obj_get_queue(dsk);

	sectors = ocf_volume_get_length(core_vol) >> SECTOR_SHIFT;

	set_capacity(cas_exp_obj_get_gendisk(dsk), sectors);

	cas_copy_queue_limits(exp_q, &cache_priv->device_properties.queue_limits,
			core_q);

	if (exp_q->limits.logical_block_size >
		core_q->limits.logical_block_size) {
		printk(KERN_ERR "Cache device logical sector size is "
			"greater than core device %s logical sector size.\n",
			path);
		return -KCAS_ERR_UNALIGNED;
	}

	blk_stack_limits(&exp_q->limits, &core_q->limits, 0);

	/* The limits copied from the cache and core devices carry their poll
	 * and nowait support, but requests are handled asynchronously by OCF:
	 * a polled bio would never be polled and a nowait one may block.
	 */
	cas_queue_clear_poll_nowait(exp_q);
	cas_queue_clear_atomic_writes(exp_q);
	cas_queue_clear_secure_erase(exp_q);

	/* We don't want to receive splitted requests*/
	CAS_SET_QUEUE_CHUNK_SECTORS(exp_q, 0);

	blkdev_set_exported_object_flush_fua(core);

	blkdev_set_discard_properties(cache, exp_q, core_bd, sectors);

	cas_queue_set_nonrot(exp_q);

	return 0;
}

static int blkdev_core_set_queue_limits(struct cas_disk *dsk, void *private,
		cas_queue_limits_t *lim)
{
	ocf_core_t core = private;
	ocf_cache_t cache = ocf_core_get_cache(core);
	ocf_volume_t core_vol = ocf_core_get_volume(core);
	struct bd_object *bd_core_vol;
	struct request_queue *core_q;
	bool flush, fua;
	struct cache_priv *cache_priv = ocf_cache_get_priv(cache);

	bd_core_vol = bd_object(core_vol);
	core_q = cas_disk_get_queue(bd_core_vol->dsk);

	flush = (CAS_CHECK_QUEUE_FLUSH(core_q) ||
			cache_priv->device_properties.flush);
	fua = (CAS_CHECK_QUEUE_FUA(core_q) ||
			cache_priv->device_properties.fua);

	memset(lim, 0, sizeof(cas_queue_limits_t));

	if (flush)
		CAS_SET_QUEUE_LIMIT(lim, CAS_BLK_FEAT_WRITE_CACHE);

	if (fua)
		CAS_SET_QUEUE_LIMIT(lim, CAS_BLK_FEAT_FUA);

	return 0;
}

struct defer_bio_context {
	struct work_struct io_work;
	void (*cb)(struct bd_object *bvol, struct bio *bio);
	struct bd_object *bvol;
	struct bio *bio;
};

static void blkdev_defer_bio_work(struct work_struct *work)
{
	struct defer_bio_context *context;

	context = container_of(work, struct defer_bio_context, io_work);
	context->cb(context->bvol, context->bio);
	kfree(context);
}

static void blkdev_defer_bio(struct bd_object *bvol, struct bio *bio,
		void (*cb)(struct bd_object *bvol, struct bio *bio))
{
	struct defer_bio_context *context;

	BUG_ON(!bvol->expobj_wq);

	context = kmalloc(sizeof(*context), GFP_ATOMIC);
	if (!context) {
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio),
			CAS_ERRNO_TO_BLK_STS(-ENOMEM));
		return;
	}

	context->cb = cb;
	context->bio = bio;
	context->bvol = bvol;
	INIT_WORK(&context->io_work, blkdev_defer_bio_work);
	queue_work(bvol->expobj_wq, &context->io_work);
}

static void blkdev_complete_data_master(struct blk_data *master, int error)
{
	int result;

	/* Parts complete concurrently: keep the first error, never overwrite
	 * it with a later success. The fully ordered atomic_dec_return()
	 * makes every stored error visible to the last part.
	 */
	if (error)
		cmpxchg(&master->error, 0, error);

	if (atomic_dec_return(&master->master_remaining))
		return;

	cas_generic_end_io_acct(master->bio, master->start_time);

	result = map_cas_err_to_generic(master->error);
	CAS_BIO_ENDIO(master->bio, master->master_size,
			CAS_ERRNO_TO_BLK_STS(result));

	cas_free_blk_data(master);
}

static void blkdev_complete_data(ocf_io_t io, void *priv1, void *priv2,
		int error)
{
	struct bio *bio = priv1;
	struct blk_data *master = priv2;
	struct blk_data *data = ocf_io_get_data(io);

	ocf_io_put(io);
	if (data != master)
		cas_free_blk_data(data);
	if (bio != master->bio)
		bio_put(bio);

	blkdev_complete_data_master(master, error);
}

struct blkdev_data_master_ctx {
	struct blk_data *data;
	struct bio *bio;
	uint32_t master_size;
	unsigned long long start_time;
	bool classified;
	ocf_part_id_t part;
};

static int blkdev_handle_data_single(struct bd_object *bvol, struct bio *bio,
		struct blkdev_data_master_ctx *master_ctx)
{
	ocf_cache_t cache = ocf_volume_get_cache(bvol->front_volume);
	struct cache_priv *cache_priv = ocf_cache_get_priv(cache);
	ocf_queue_t queue;
	ocf_io_t io;
	struct blk_data *data;
	uint64_t flags = CAS_BIO_OP_FLAGS(bio);
	int ret;

	queue = cache_priv->io_queues[raw_smp_processor_id()];

	data = cas_alloc_blk_data(bio_segments(bio), GFP_NOIO);
	if (!data) {
		CAS_PRINT_RL(KERN_CRIT "BIO data vector allocation error\n");
		return -ENOMEM;
	}

	blkdev_set_bio_data(data, bio);

	io = ocf_volume_new_io(bvol->front_volume, queue,
			CAS_BIO_BISECTOR(bio) << SECTOR_SHIFT,
			CAS_BIO_BISIZE(bio), (bio_data_dir(bio) == READ) ?
					OCF_READ : OCF_WRITE,
			master_ctx->classified ? master_ctx->part :
					cas_cls_classify(cache, bio),
			CAS_CLEAR_FLUSH(flags));

	if (!io) {
		printk(KERN_CRIT "Out of memory. Ending IO processing.\n");
		cas_free_blk_data(data);
		return -ENOMEM;
	}

	ret = ocf_io_set_data(io, data, 0);
	if (ret < 0) {
		ocf_io_put(io);
		cas_free_blk_data(data);
		return -EINVAL;
	}

	if (!master_ctx->data) {
		atomic_set(&data->master_remaining, 1);
		data->bio = master_ctx->bio;
		data->master_size = master_ctx->master_size;
		data->start_time = master_ctx->start_time;
		master_ctx->data = data;
	}

	atomic_inc(&master_ctx->data->master_remaining);

	ocf_io_set_cmpl(io, bio, master_ctx->data, blkdev_complete_data);

	ocf_volume_submit_io(io);

	return 0;
}

static bool blkdev_bio_data_aligned(struct bd_object *bvol, struct bio *bio)
{
	struct request_queue *exp_q = cas_exp_obj_get_queue(bvol->dsk);
	unsigned int mask = exp_q->limits.logical_block_size - 1;
	struct bio_vec bvec;
	struct bvec_iter iter;

	bio_for_each_segment(bvec, bio, iter) {
		if ((bvec.bv_offset | bvec.bv_len) & mask)
			return false;
	}

	return true;
}

static void blkdev_submit_data(struct bd_object *bvol, struct bio *bio,
		struct blkdev_data_master_ctx *master_ctx)
{
	const uint32_t max_io_sectors = (32*MiB) >> SECTOR_SHIFT;
	const uint32_t align_sectors = (128*KiB) >> SECTOR_SHIFT;
	struct bio *split = NULL;
	uint32_t sectors, to_submit;
	int error;

	for (sectors = bio_sectors(bio); sectors > 0;) {
		if (sectors <= max_io_sectors) {
			split = bio;
			sectors = 0;
		} else {
			to_submit = max_io_sectors -
					CAS_BIO_BISECTOR(bio) % align_sectors;
			split = cas_bio_split(bio, to_submit);
			sectors -= to_submit;
		}

		error = blkdev_handle_data_single(bvol, split, master_ctx);
		if (error)
			goto err;
	}

	blkdev_complete_data_master(master_ctx->data, 0);

	return;

err:
	if (split != bio)
		bio_put(split);
	if (master_ctx->data) {
		blkdev_complete_data_master(master_ctx->data, error);
	} else {
		cas_generic_end_io_acct(bio, master_ctx->start_time);
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio),
				CAS_ERRNO_TO_BLK_STS(error));
	}
}

static void blkdev_handle_data(struct bd_object *bvol, struct bio *bio)
{
	struct blkdev_data_master_ctx master_ctx = {
		.bio = bio,
		.master_size = CAS_BIO_BISIZE(bio),
	};

	if (unlikely(CAS_BIO_BISIZE(bio) == 0)) {
		CAS_PRINT_RL(KERN_ERR
			"Not able to handle empty BIO, flags = "
			CAS_BIO_OP_FLAGS_FORMAT "\n",  CAS_BIO_OP_FLAGS(bio));
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio),
				CAS_ERRNO_TO_BLK_STS(-EINVAL));
		return;
	}

	if (unlikely(!blkdev_bio_data_aligned(bvol, bio))) {
		CAS_PRINT_RL(KERN_ERR
			"Not able to handle BIO unaligned to logical block "
			"size, flags = " CAS_BIO_OP_FLAGS_FORMAT "\n",
			CAS_BIO_OP_FLAGS(bio));
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio),
				CAS_ERRNO_TO_BLK_STS(-EINVAL));
		return;
	}

	master_ctx.start_time = cas_generic_start_io_acct(bio);
	blkdev_submit_data(bvol, bio, &master_ctx);
}

static void blkdev_complete_discard(ocf_io_t io, void *priv1, void *priv2,
		int error)
{
	struct bio *bio = priv1;
	int result = map_cas_err_to_generic(error);

	CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio), CAS_ERRNO_TO_BLK_STS(result));
	ocf_io_put(io);
}

static void blkdev_handle_discard(struct bd_object *bvol, struct bio *bio)
{
	ocf_cache_t cache = ocf_volume_get_cache(bvol->front_volume);
	struct cache_priv *cache_priv = ocf_cache_get_priv(cache);
	ocf_queue_t queue;
	ocf_io_t io;

	queue = cache_priv->io_queues[raw_smp_processor_id()];

	io = ocf_volume_new_io(bvol->front_volume, queue,
			CAS_BIO_BISECTOR(bio) << SECTOR_SHIFT,
			CAS_BIO_BISIZE(bio), OCF_WRITE, 0, 0);
	if (!io) {
		CAS_PRINT_RL(KERN_CRIT
			"Out of memory. Ending IO processing.\n");
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio), CAS_ERRNO_TO_BLK_STS(-ENOMEM));
		return;
	}

	ocf_io_set_cmpl(io, bio, NULL, blkdev_complete_discard);

	ocf_volume_submit_discard(io);
}

static void blkdev_handle_bio_noflush(struct bd_object *bvol, struct bio *bio)
{
	if (CAS_IS_DISCARD(bio))
		blkdev_handle_discard(bvol, bio);
	else
		blkdev_handle_data(bvol, bio);
}

static void blkdev_complete_flush(ocf_io_t io, void *priv1, void *priv2,
		int error)
{
	struct bio *bio = priv1;
	struct bd_object *bvol = priv2;
	int result = map_cas_err_to_generic(error);

	ocf_io_put(io);

	if (CAS_BIO_BISIZE(bio) == 0 || error) {
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio),
				CAS_ERRNO_TO_BLK_STS(result));
		return;
	}

	blkdev_defer_bio(bvol, bio, blkdev_handle_bio_noflush);
}

static void blkdev_handle_flush(struct bd_object *bvol, struct bio *bio)
{
	ocf_cache_t cache = ocf_volume_get_cache(bvol->front_volume);
	struct cache_priv *cache_priv = ocf_cache_get_priv(cache);
	ocf_queue_t queue;
	ocf_io_t io;

	queue = cache_priv->io_queues[raw_smp_processor_id()];

	io = ocf_volume_new_io(bvol->front_volume, queue, 0, 0, OCF_WRITE, 0,
			CAS_SET_FLUSH(0));
	if (!io) {
		CAS_PRINT_RL(KERN_CRIT
			"Out of memory. Ending IO processing.\n");
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio), CAS_ERRNO_TO_BLK_STS(-ENOMEM));
		return;
	}

	ocf_io_set_cmpl(io, bio, bvol, blkdev_complete_flush);

	ocf_volume_submit_flush(io);
}

static void blkdev_handle_bio(struct bd_object *bvol, struct bio *bio)
{
	if (CAS_IS_SET_FLUSH(CAS_BIO_OP_FLAGS(bio)))
		blkdev_handle_flush(bvol, bio);
	else
		blkdev_handle_bio_noflush(bvol, bio);
}

/*
 * Coalescing: contiguous writes submitted under one plug are collected in a
 * run hung on the plug (blk_check_plugged, as md raid1 does) and reach OCF as
 * one request. The block layer plugs every ->submit_bio call, so a lone
 * direct write forms a run of one, which goes out on the normal path.
 *
 * Lifetime: a pending run implies an opener of the exported device, and the
 * exported object cannot be removed while it is open. Runs deferred to
 * expobj_wq finish before the exported object is destroyed.
 */
/* cas_bvec_pool has slab classes up to 128 bvecs */
#define BLKDEV_RUN_MAX_SEGS 128

enum blkdev_run_end {
	BLKDEV_RUN_END_UNPLUG,
	BLKDEV_RUN_END_SCHEDULE,	/* deferred to expobj_wq */
	BLKDEV_RUN_END_CAP,
	BLKDEV_RUN_END_MISMATCH,	/* gap, other flags or class */
	BLKDEV_RUN_END_OTHER,		/* another bio to this device */
	BLKDEV_RUN_END_MAX,
	BLKDEV_RUN_FITS = BLKDEV_RUN_END_MAX,
};

static const char * const blkdev_run_end_names[BLKDEV_RUN_END_MAX] = {
	[BLKDEV_RUN_END_UNPLUG] = "unplug",
	[BLKDEV_RUN_END_SCHEDULE] = "schedule",
	[BLKDEV_RUN_END_CAP] = "cap",
	[BLKDEV_RUN_END_MISMATCH] = "mismatch",
	[BLKDEV_RUN_END_OTHER] = "other",
};

/* Module-wide, summed over all exported objects. */
struct blkdev_coalesce_stats {
	u64 runs;
	u64 run_bios;
	u64 merged;		/* runs of 2+ bios sent as one request */
	u64 end[BLKDEV_RUN_END_MAX];
	u64 no_cb;		/* plug callback allocation failed */
	u64 split;		/* run sent bio by bio, allocation failed */
};

static DEFINE_PER_CPU(struct blkdev_coalesce_stats, blkdev_coalesce_stats);

struct blkdev_run {
	struct blk_plug_cb cb;		/* cb.data is the bd_object */
	struct work_struct work;
	struct bio_list bios;
	sector_t end;			/* first sector after the run */
	unsigned long long start_time;	/* of the first bio */
	unsigned int nr_bios;
	unsigned int nr_segs;
	uint64_t opf;
	unsigned short ioprio;
#ifdef CAS_WLTH_SUPPORT
	int write_hint;
#endif
	ocf_part_id_t part;
};

static void blkdev_complete_run(ocf_io_t io, void *priv1, void *priv2,
		int error)
{
	struct blk_data *data = priv1;
	struct bio *bio = data->bio, *next;
	int result = map_cas_err_to_generic(error);

	ocf_io_put(io);

	for (; bio; bio = next) {
		next = bio->bi_next;
		bio->bi_next = NULL;
		cas_generic_end_io_acct(bio, data->start_time);
		CAS_BIO_ENDIO(bio, CAS_BIO_BISIZE(bio),
				CAS_ERRNO_TO_BLK_STS(result));
	}

	cas_free_blk_data(data);
}

/* Takes the bios off @run; never collects. May sleep. */
static void blkdev_run_submit(struct bd_object *bvol, struct blkdev_run *run,
		enum blkdev_run_end why)
{
	ocf_cache_t cache = ocf_volume_get_cache(bvol->front_volume);
	struct cache_priv *cache_priv = ocf_cache_get_priv(cache);
	struct blkdev_data_master_ctx ctx;
	struct blk_data *data;
	struct bio_vec bvec;
	struct bvec_iter iter;
	struct bio *bio;
	ocf_io_t io;
	uint32_t i = 0;

	if (!run->nr_bios)
		return;

	might_sleep();

	this_cpu_inc(blkdev_coalesce_stats.runs);
	this_cpu_add(blkdev_coalesce_stats.run_bios, run->nr_bios);
	this_cpu_inc(blkdev_coalesce_stats.end[why]);

	if (run->nr_bios == 1)
		goto one_by_one;

	data = cas_alloc_blk_data(run->nr_segs, GFP_NOIO);
	if (!data)
		goto split;

	bio_list_for_each(bio, &run->bios) {
		bio_for_each_segment(bvec, bio, iter)
			data->vec[i++] = bvec;
	}

	bio = run->bios.head;
	io = ocf_volume_new_io(bvol->front_volume,
			cache_priv->io_queues[raw_smp_processor_id()],
			CAS_BIO_BISECTOR(bio) << SECTOR_SHIFT,
			(run->end - CAS_BIO_BISECTOR(bio)) << SECTOR_SHIFT,
			OCF_WRITE, run->part, CAS_CLEAR_FLUSH(run->opf));
	if (!io) {
		cas_free_blk_data(data);
		goto split;
	}

	if (ocf_io_set_data(io, data, 0) < 0) {
		ocf_io_put(io);
		cas_free_blk_data(data);
		goto split;
	}

	data->bio = bio_list_get(&run->bios);
	data->start_time = run->start_time;
	run->nr_bios = 0;
	this_cpu_inc(blkdev_coalesce_stats.merged);

	ocf_io_set_cmpl(io, data, NULL, blkdev_complete_run);
	ocf_volume_submit_io(io);
	return;

split:
	this_cpu_inc(blkdev_coalesce_stats.split);
one_by_one:
	while ((bio = bio_list_pop(&run->bios))) {
		ctx = (struct blkdev_data_master_ctx) {
			.bio = bio,
			.master_size = CAS_BIO_BISIZE(bio),
			.start_time = run->start_time,
			.classified = true,
			.part = run->part,
		};
		blkdev_submit_data(bvol, bio, &ctx);
	}
	run->nr_bios = 0;
}

static void blkdev_run_work(struct work_struct *work)
{
	struct blkdev_run *run = container_of(work, struct blkdev_run, work);

	blkdev_run_submit(run->cb.data, run, BLKDEV_RUN_END_SCHEDULE);
	kfree(run);
}

static void blkdev_run_unplug(struct blk_plug_cb *cb, bool from_schedule)
{
	struct blkdev_run *run = container_of(cb, struct blkdev_run, cb);
	struct bd_object *bvol = cb->data;

	if (run->nr_bios && from_schedule) {
		/* Must not sleep here; the rescuer guarantees progress */
		INIT_WORK(&run->work, blkdev_run_work);
		queue_work(bvol->expobj_wq, &run->work);
		return;
	}

	blkdev_run_submit(bvol, run, BLKDEV_RUN_END_UNPLUG);
	kfree(run);
}

/* Moves the pending bios to @to and leaves @run empty. Does not sleep. */
static void blkdev_run_detach(struct blkdev_run *run, struct blkdev_run *to)
{
	*to = *run;
	bio_list_init(&run->bios);
	run->nr_bios = 0;
	run->nr_segs = 0;
}

static enum blkdev_run_end blkdev_run_fits(struct blkdev_run *run,
		struct bio *bio, unsigned int segs, ocf_part_id_t part)
{
	if (run->end != CAS_BIO_BISECTOR(bio) ||
			run->opf != CAS_BIO_OP_FLAGS(bio) ||
			run->ioprio != bio->bi_ioprio ||
#ifdef CAS_WLTH_SUPPORT
			run->write_hint != bio->bi_write_hint ||
#endif
			run->part != part)
		return BLKDEV_RUN_END_MISMATCH;

	if (run->nr_segs + segs > BLKDEV_RUN_MAX_SEGS)
		return BLKDEV_RUN_END_CAP;

	return BLKDEV_RUN_FITS;
}

/* Submits this device's pending run of the current plug, if any */
static void blkdev_run_flush(struct bd_object *bvol)
{
	struct blk_plug *plug = current->plug;
	struct blkdev_run *run, pending;
	struct blk_plug_cb *cb;

	if (!plug || list_empty(&plug->cb_list))
		return;

	list_for_each_entry(cb, &plug->cb_list, list) {
		if (cb->callback != blkdev_run_unplug || cb->data != bvol)
			continue;

		run = container_of(cb, struct blkdev_run, cb);
		blkdev_run_detach(run, &pending);
		blkdev_run_submit(bvol, &pending, BLKDEV_RUN_END_OTHER);
		return;
	}
}

static bool blkdev_bio_collectable(struct bd_object *bvol, struct bio *bio,
		unsigned int *segs)
{
	if (bio_op(bio) != REQ_OP_WRITE || !CAS_BIO_BISIZE(bio))
		return false;
	/* REQ_NOMERGE_FLAGS covers these today; a flush or FUA write must
	 * never join a run whatever it holds.
	 */
	if ((CAS_BIO_OP_FLAGS(bio) & (REQ_NOMERGE_FLAGS | REQ_FUA)) ||
			CAS_IS_SET_FLUSH(CAS_BIO_OP_FLAGS(bio)))
		return false;

	*segs = bio_segments(bio);
	if (*segs > BLKDEV_RUN_MAX_SEGS)
		return false;

	return blkdev_bio_data_aligned(bvol, bio);
}

/* Returns false if @bio is to take the normal path */
static bool blkdev_collect(struct bd_object *bvol, struct bio *bio)
{
	ocf_cache_t cache = ocf_volume_get_cache(bvol->front_volume);
	struct blkdev_data_master_ctx ctx;
	struct blkdev_run *run, pending;
	struct blk_plug_cb *cb;
	enum blkdev_run_end why;
	unsigned long long start_time;
	unsigned int segs;
	ocf_part_id_t part;

	if (!current->plug)
		return false;

	if (!blkdev_bio_collectable(bvol, bio, &segs)) {
		blkdev_run_flush(bvol);
		return false;
	}

	/*
	 * Everything that can sleep comes first: a sleep flushes the plug,
	 * and the unplug callback frees the run.
	 */
	part = cas_cls_classify(cache, bio);
	start_time = cas_generic_start_io_acct(bio);

	for (;;) {
		cb = blk_check_plugged(blkdev_run_unplug, bvol, sizeof(*run));
		if (!cb) {
			this_cpu_inc(blkdev_coalesce_stats.no_cb);
			ctx = (struct blkdev_data_master_ctx) {
				.bio = bio,
				.master_size = CAS_BIO_BISIZE(bio),
				.start_time = start_time,
				.classified = true,
				.part = part,
			};
			blkdev_submit_data(bvol, bio, &ctx);
			return true;
		}

		run = container_of(cb, struct blkdev_run, cb);
		if (!run->nr_bios)
			break;

		why = blkdev_run_fits(run, bio, segs, part);
		if (why == BLKDEV_RUN_FITS)
			break;

		/* May sleep, so @run may be gone afterwards */
		blkdev_run_detach(run, &pending);
		blkdev_run_submit(bvol, &pending, why);
	}

	/* Nothing that can sleep from here on */
	if (!run->nr_bios) {
		run->opf = CAS_BIO_OP_FLAGS(bio);
		run->ioprio = bio->bi_ioprio;
#ifdef CAS_WLTH_SUPPORT
		run->write_hint = bio->bi_write_hint;
#endif
		run->part = part;
		run->start_time = start_time;
	}
	bio_list_add(&run->bios, bio);
	run->end = CAS_BIO_BISECTOR(bio) + bio_sectors(bio);
	run->nr_bios++;
	run->nr_segs += segs;

	return true;
}

static int blkdev_coalesce_stats_get(char *buf, const struct kernel_param *kp)
{
	struct blkdev_coalesce_stats sum = {}, *s;
	int cpu, i, n;

	BUILD_BUG_ON(ARRAY_SIZE(blkdev_run_end_names) != BLKDEV_RUN_END_MAX);

	for_each_possible_cpu(cpu) {
		s = per_cpu_ptr(&blkdev_coalesce_stats, cpu);
		sum.runs += s->runs;
		sum.run_bios += s->run_bios;
		sum.merged += s->merged;
		sum.no_cb += s->no_cb;
		sum.split += s->split;
		for (i = 0; i < BLKDEV_RUN_END_MAX; i++)
			sum.end[i] += s->end[i];
	}

	n = scnprintf(buf, PAGE_SIZE, "runs %llu\nrun_bios %llu\nmerged %llu\n"
			"no_cb %llu\nsplit %llu\n", sum.runs, sum.run_bios,
			sum.merged, sum.no_cb, sum.split);
	for (i = 0; i < BLKDEV_RUN_END_MAX; i++)
		n += scnprintf(buf + n, PAGE_SIZE - n, "end_%s %llu\n",
				blkdev_run_end_names[i], sum.end[i]);

	return n;
}

/* Read only; also rejects coalesce_stats= at module load. */
static int blkdev_coalesce_stats_set(const char *val,
		const struct kernel_param *kp)
{
	return -EPERM;
}

static const struct kernel_param_ops blkdev_coalesce_stats_ops = {
	.set = blkdev_coalesce_stats_set,
	.get = blkdev_coalesce_stats_get,
};
module_param_cb(coalesce_stats, &blkdev_coalesce_stats_ops, NULL, S_IRUSR);
MODULE_PARM_DESC(coalesce_stats, "Coalescing counters (read only)");

static void blkdev_submit_bio(struct bd_object *bvol, struct bio *bio)
{
	if (in_interrupt())
		blkdev_defer_bio(bvol, bio, blkdev_handle_bio);
	else if (!blkdev_collect(bvol, bio))
		blkdev_handle_bio(bvol, bio);
}

static void blkdev_core_submit_bio(struct cas_disk *dsk,
		struct bio *bio, void *private)
{
	ocf_core_t core = private;
	struct bd_object *bvol;

	BUG_ON(!core);

	bvol = bd_object(ocf_core_get_volume(core));

	blkdev_submit_bio(bvol, bio);
}

static struct cas_exp_obj_ops kcas_core_exp_obj_ops = {
	.set_geometry = blkdev_core_set_geometry,
	.set_queue_limits = blkdev_core_set_queue_limits,
	.submit_bio = blkdev_core_submit_bio,
};

static int blkdev_cache_set_geometry(struct cas_disk *dsk, void *private)
{
	ocf_cache_t cache;
	ocf_volume_t volume;
	struct bd_object *bvol;
	struct request_queue *cache_q, *exp_q;
	struct block_device *bd;
	sector_t sectors;

	BUG_ON(!private);
	cache = private;
	volume = ocf_cache_get_volume(cache);

	bvol = bd_object(volume);

	bd = cas_disk_get_blkdev(bvol->dsk);
	BUG_ON(!bd);

	cache_q = bd->bd_disk->queue;
	exp_q = cas_exp_obj_get_queue(dsk);

	sectors = ocf_volume_get_length(volume) >> SECTOR_SHIFT;

	set_capacity(cas_exp_obj_get_gendisk(dsk), sectors);

	cas_copy_queue_limits(exp_q, &cache_q->limits, cache_q);
	cas_cache_set_no_merges_flag(cache_q);

	blk_stack_limits(&exp_q->limits, &cache_q->limits, 0);
	cas_queue_clear_poll_nowait(exp_q);
	cas_queue_clear_atomic_writes(exp_q);
	cas_queue_clear_secure_erase(exp_q);

	/* We don't want to receive splitted requests*/
	CAS_SET_QUEUE_CHUNK_SECTORS(exp_q, 0);

	cas_set_queue_flush_fua(exp_q, CAS_CHECK_QUEUE_FLUSH(cache_q),
			CAS_CHECK_QUEUE_FUA(cache_q));

	return 0;
}

static int blkdev_cache_set_queue_limits(struct cas_disk *dsk, void *private,
		cas_queue_limits_t *lim)
{
	ocf_cache_t cache;
	ocf_volume_t volume;
	struct bd_object *bvol;
	struct request_queue *cache_q;
	struct block_device *bd;

	BUG_ON(!private);
	cache = private;
	volume = ocf_cache_get_volume(cache);

	bvol = bd_object(volume);

	bd = cas_disk_get_blkdev(bvol->dsk);
	BUG_ON(!bd);

	cache_q = bd->bd_disk->queue;

	memset(lim, 0, sizeof(cas_queue_limits_t));

	if (CAS_CHECK_QUEUE_FLUSH(cache_q))
		CAS_SET_QUEUE_LIMIT(lim, CAS_BLK_FEAT_WRITE_CACHE);

	if (CAS_CHECK_QUEUE_FUA(cache_q))
		CAS_SET_QUEUE_LIMIT(lim, CAS_BLK_FEAT_FUA);

	return 0;
}

static void blkdev_cache_submit_bio(struct cas_disk *dsk,
		struct bio *bio, void *private)
{
	ocf_cache_t cache = private;
	struct bd_object *bvol;

	BUG_ON(!cache);

	bvol = bd_object(ocf_cache_get_volume(cache));

	blkdev_submit_bio(bvol, bio);
}

static struct cas_exp_obj_ops kcas_cache_exp_obj_ops = {
	.set_geometry = blkdev_cache_set_geometry,
	.set_queue_limits = blkdev_cache_set_queue_limits,
	.submit_bio = blkdev_cache_submit_bio,
};

/****************************************
 * Exported object management functions *
 ****************************************/


static const char *get_cache_id_string(ocf_cache_t cache)
{
	return ocf_cache_get_name(cache) + sizeof("cache") - 1;
}

static const char *get_core_id_string(ocf_core_t core)
{
	return ocf_core_get_name(core) + sizeof("core") - 1;
}

static int kcas_volume_create_exported_object(ocf_volume_t volume,
		const char *name, void *priv, struct cas_exp_obj_ops *ops)
{
	struct bd_object *bvol = bd_object(volume);
	int result;

	bvol->expobj_wq = alloc_workqueue("expobj_wq_%s",
			WQ_MEM_RECLAIM | WQ_HIGHPRI, 0,
			name);
	if (!bvol->expobj_wq) {
		result = -ENOMEM;
		goto end;
	}

	result = cas_exp_obj_create(bvol->dsk, name,
			THIS_MODULE, ops, priv);
	if (result) {
		destroy_workqueue(bvol->expobj_wq);
		goto end;
	}

	bvol->expobj_valid = true;

end:
	if (result) {
		printk(KERN_ERR "Cannot create exported object %s. Error code %d\n",
				name, result);
	}
	return result;
}

static int kcas_volume_destroy_exported_object(ocf_volume_t volume)
{
	struct bd_object *bvol;
	int result;

	BUG_ON(!volume);

	bvol = bd_object(volume);
	BUG_ON(!bvol);

	if (!bvol->expobj_valid)
		return 0;

	result = cas_exp_obj_lock(bvol->dsk);
	if (result == -EBUSY)
		return -KCAS_ERR_DEV_PENDING;
	else if (result)
		return result;

	/* Deferred work on expobj_wq ends bios on this disk:
	 * finish it before the disk goes away.
	 */
	flush_workqueue(bvol->expobj_wq);

	result = cas_exp_obj_destroy(bvol->dsk);
	if (result)
		goto err;

	bvol->expobj_valid = false;
	destroy_workqueue(bvol->expobj_wq);

	cas_exp_obj_unlock(bvol->dsk);
	cas_exp_obj_cleanup(bvol->dsk);

	return 0;

err:
	cas_exp_obj_unlock(bvol->dsk);

	return result;
}

/**
 * @brief this routine actually adds /dev/casM-N inode
 */
int kcas_core_create_exported_object(ocf_core_t core)
{
	ocf_cache_t cache = ocf_core_get_cache(core);
	ocf_volume_t volume = ocf_core_get_volume(core);
	struct bd_object *bvol = bd_object(volume);
	char dev_name[DISK_NAME_LEN];

	snprintf(dev_name, DISK_NAME_LEN, "cas%s-%s",
			get_cache_id_string(cache),
			get_core_id_string(core));

	bvol->front_volume = ocf_core_get_front_volume(core);

	return kcas_volume_create_exported_object(volume, dev_name, core,
			&kcas_core_exp_obj_ops);
}

int kcas_core_destroy_exported_object(ocf_core_t core)
{
	ocf_volume_t volume = ocf_core_get_volume(core);

	return kcas_volume_destroy_exported_object(volume);
}

int kcas_cache_create_exported_object(ocf_cache_t cache)
{
	ocf_volume_t volume = ocf_cache_get_volume(cache);
	struct bd_object *bvol = bd_object(volume);
	char dev_name[DISK_NAME_LEN];

	snprintf(dev_name, DISK_NAME_LEN, "cas-cache-%s",
			get_cache_id_string(cache));

	bvol->front_volume = ocf_cache_get_front_volume(cache);

	return kcas_volume_create_exported_object(volume, dev_name, cache,
			&kcas_cache_exp_obj_ops);
}

int kcas_cache_destroy_exported_object(ocf_cache_t cache)
{
	ocf_volume_t volume = ocf_cache_get_volume(cache);

	return kcas_volume_destroy_exported_object(volume);
}

static int kcas_core_lock_exported_object(ocf_core_t core, void *cntx)
{
	int result;
	struct bd_object *bvol = bd_object(
			ocf_core_get_volume(core));

	if (!bvol->expobj_valid)
		return 0;

	result = cas_exp_obj_lock(bvol->dsk);

	if (-EBUSY == result) {
		printk(KERN_WARNING "Stopping %s failed - device in use\n",
			cas_exp_obj_get_gendisk(bvol->dsk)->disk_name);
		return -KCAS_ERR_DEV_PENDING;
	} else if (result) {
		printk(KERN_WARNING "Stopping %s failed - device unavailable\n",
			cas_exp_obj_get_gendisk(bvol->dsk)->disk_name);
		return -OCF_ERR_CORE_NOT_AVAIL;
	}

	bvol->expobj_locked = true;

	return 0;
}


static int kcas_core_unlock_exported_object(ocf_core_t core, void *cntx)
{
	struct bd_object *bvol = bd_object(ocf_core_get_volume(core));

	if (bvol->expobj_locked) {
		cas_exp_obj_unlock(bvol->dsk);
		bvol->expobj_locked = false;
	}

	return 0;
}

static int kcas_core_stop_exported_object(ocf_core_t core, void *cntx)
{
	struct bd_object *bvol = bd_object(
			ocf_core_get_volume(core));
	int ret;

	if (bvol->expobj_valid) {
		BUG_ON(!bvol->expobj_locked);

		printk(KERN_INFO "Stopping device %s\n",
			cas_exp_obj_get_gendisk(bvol->dsk)->disk_name);

		/* Deferred work on expobj_wq ends bios on this disk:
		 * finish it before the disk goes away.
		 */
		flush_workqueue(bvol->expobj_wq);

		ret = cas_exp_obj_destroy(bvol->dsk);
		if (!ret) {
			bvol->expobj_valid = false;
			destroy_workqueue(bvol->expobj_wq);
		}
	}

	if (bvol->expobj_locked) {
		cas_exp_obj_unlock(bvol->dsk);
		bvol->expobj_locked = false;
	}

	return 0;
}

static int kcas_core_cleanup_exported_object(ocf_core_t core, void *cntx)
{
	struct bd_object *bvol = bd_object(ocf_core_get_volume(core));

	cas_exp_obj_cleanup(bvol->dsk);

	return 0;
}

int kcas_cache_destroy_all_core_exported_objects(ocf_cache_t cache)
{
	int result;

	/* Try lock exported objects */
	result = ocf_core_visit(cache, kcas_core_lock_exported_object, NULL,
			true);
	if (result) {
		/* Failure, unlock already locked exported objects */
		ocf_core_visit(cache, kcas_core_unlock_exported_object, NULL,
				true);
		return result;
	}

	ocf_core_visit(cache, kcas_core_stop_exported_object, NULL, true);
	ocf_core_visit(cache, kcas_core_cleanup_exported_object, NULL, true);

	return 0;
}
