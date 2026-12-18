// SPDX-License-Identifier: GPL-2.0-only

#include <linux/workqueue.h>

#include "core/vdev/vdev.h"

enum lsv_raid1_result
{
	LSV_RAID1_UNREPORTED,
	LSV_RAID1_OK,
	LSV_RAID1_MISSED,
};

struct lsv_raid1
{
	struct workqueue_struct *retry_wq;
	spinlock_t lock; // Protects in_sync[]
	bool in_sync[];
};

struct lsv_raid1_read
{
	struct lsv_vio vio;
	struct work_struct retry_work;
	u32 next_index;
};

// Writes and flushes share per-member results
struct lsv_raid1_write
{
	struct lsv_vio vio;
	u8 result[];
};

static void lsv_raid1_write_result(struct lsv_vio *vio, u32 index, blk_status_t status)
{
	struct lsv_raid1_write *write = container_of(vio, struct lsv_raid1_write, vio);

	write->result[index] = status == BLK_STS_OK ? LSV_RAID1_OK : LSV_RAID1_MISSED;
}

static void lsv_raid1_read_result(struct lsv_vio *vio, u32 index, blk_status_t status)
{
	struct lsv_raid1_read *read = container_of(vio, struct lsv_raid1_read, vio);
	struct lsv_raid1 *raid1 = vio->vdev->layout_priv;

	if (status == BLK_STS_OK)
		return;

	read->next_index = index + 1;
	// Keep vio alive until the worker can allocate and submit the next clone
	atomic_inc(&vio->pending);
	if (!queue_work(raid1->retry_wq, &read->retry_work))
		atomic_dec(&vio->pending);
}

static void lsv_raid1_finish_write(struct lsv_vio *vio)
{
	struct lsv_raid1_write *write = container_of(vio, struct lsv_raid1_write, vio);
	struct lsv_vdev *vdev = vio->vdev;
	struct lsv_raid1 *raid1 = vdev->layout_priv;
	blk_status_t status = BLK_STS_IOERR;
	unsigned long flags;
	u32 i;

	// Preserve the submission error when no clone was submitted
	if (vio->status != BLK_STS_OK)
		return;

	spin_lock_irqsave(&raid1->lock, flags);
	for (i = 0; i < vdev->nr_members; i++)
	{
		if (write->result[i] == LSV_RAID1_MISSED)
			raid1->in_sync[i] = false;
		else if (write->result[i] == LSV_RAID1_OK && raid1->in_sync[i])
			status = BLK_STS_OK;
	}
	spin_unlock_irqrestore(&raid1->lock, flags);
	vio->status = status;
}

static u32 lsv_raid1_next_in_sync(struct lsv_vdev *vdev, u32 index)
{
	struct lsv_raid1 *raid1 = vdev->layout_priv;
	unsigned long flags;

	spin_lock_irqsave(&raid1->lock, flags);
	while (index < vdev->nr_members && !raid1->in_sync[index])
		index++;
	spin_unlock_irqrestore(&raid1->lock, flags);

	return index;
}

static s32 lsv_raid1_geometry(struct lsv_vdev *vdev)
{
	struct lsv_raid1_write *write;
	struct lsv_raid1 *raid1;
	u32 i;

	if (vdev->nr_members < 2)
	{
		return -EINVAL;
	}

	vdev->capacity_sectors = lsv_vdev_min_usable_sectors(vdev);

	raid1 = kzalloc(struct_size(raid1, in_sync, vdev->nr_members), GFP_KERNEL);
	if (!raid1)
	{
		return -ENOMEM;
	}

	raid1->retry_wq = alloc_workqueue("lsv_raid1_retry", WQ_MEM_RECLAIM | WQ_PERCPU, 0);
	if (!raid1->retry_wq)
	{
		kfree(raid1);
		return -ENOMEM;
	}

	spin_lock_init(&raid1->lock);
	for (i = 0; i < vdev->nr_members; i++)
	{
		raid1->in_sync[i] = true;
	}
	vdev->layout_priv = raid1;
	vdev->read_io_size = sizeof(struct lsv_raid1_read);
	vdev->write_io_size = struct_size(write, result, vdev->nr_members);

	return 0;
}

static s32 lsv_raid1_submit_read(struct lsv_vio *vio, u32 start)
{
	struct lsv_vdev_target target;
	u32 index = lsv_raid1_next_in_sync(vio->vdev, start);

	if (index >= vio->vdev->nr_members)
		return -EIO;

	vio->member_result = lsv_raid1_read_result;

	target.member_sector = LSV_MEMBER_META_SECTORS + vio->vsector;
	target.member = &vio->vdev->members[index];
	return lsv_vdev_member_submit(vio, &target);
}

static void lsv_raid1_retry_read(struct work_struct *work)
{
	struct lsv_raid1_read *read = container_of(work, struct lsv_raid1_read, retry_work);
	struct lsv_vio *vio = &read->vio;
	s32 rc;

	rc = lsv_raid1_submit_read(vio, read->next_index);
	if (rc < 0)
		vio->status = errno_to_blk_status(rc);

	if (atomic_dec_and_test(&vio->pending))
		lsv_vio_complete(vio);
}

/*
 * Submit a write or flush to the in-sync mirrors. The caller sets both
 * completion callbacks before calling this function. Report clone submission
 * failures through member_result since those clones have no endio callback.
 * Return zero if any clone was submitted, or a negative errno otherwise.
 */
static s32 lsv_raid1_submit_to_mirrors(struct lsv_vio *vio, sector_t member_sector)
{
	struct lsv_vdev *vdev = vio->vdev;
	bool submitted = false;
	struct lsv_vdev_target target;
	u32 i;
	s32 rc = -EIO;

	target.member_sector = member_sector;
	for (i = lsv_raid1_next_in_sync(vdev, 0); i < vdev->nr_members;
	     i = lsv_raid1_next_in_sync(vdev, i + 1))
	{
		target.member = &vdev->members[i];

		rc = lsv_vdev_member_submit(vio, &target);
		if (rc < 0)
		{
			vio->member_result(vio, i, errno_to_blk_status(rc));
			continue;
		}

		submitted = true;
	}

	return submitted ? 0 : rc;
}

static s32 lsv_raid1_submit_write(struct lsv_vio *vio)
{
	vio->member_result = lsv_raid1_write_result;
	vio->finish = lsv_raid1_finish_write;

	return lsv_raid1_submit_to_mirrors(vio, LSV_MEMBER_META_SECTORS + vio->vsector);
}

static s32 lsv_raid1_submit(struct lsv_vio *vio)
{
	if (bio_op(vio->bio) == REQ_OP_READ)
	{
		struct lsv_raid1_read *read = container_of(vio, struct lsv_raid1_read, vio);

		INIT_WORK(&read->retry_work, lsv_raid1_retry_read);
		return lsv_raid1_submit_read(vio, 0);
	}

	if (bio_op(vio->bio) == REQ_OP_WRITE)
		return lsv_raid1_submit_write(vio);

	return -EOPNOTSUPP;
}

static s32 lsv_raid1_flush(struct lsv_vio *vio)
{
	vio->member_result = lsv_raid1_write_result;
	vio->finish = lsv_raid1_finish_write;

	return lsv_raid1_submit_to_mirrors(vio, 0);
}

static void lsv_raid1_destroy(struct lsv_vdev *vdev)
{
	struct lsv_raid1 *raid1 = vdev->layout_priv;

	if (!raid1)
		return;

	destroy_workqueue(raid1->retry_wq);
	kfree(raid1);
}

const struct lsv_layout_ops lsv_layout_raid1_ops = {
	.name = "raid1",
	.type = LSV_LAYOUT_RAID1,
	.geometry = lsv_raid1_geometry,
	.submit = lsv_raid1_submit,
	.flush = lsv_raid1_flush,
	.destroy = lsv_raid1_destroy,
};
