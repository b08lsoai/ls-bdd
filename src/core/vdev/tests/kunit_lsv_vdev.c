// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/static_stub.h>
#include <kunit/test.h>

#include "core/vdev/vdev.h"
#include "utils/kunit.h"

struct lsv_vdev_test_ctx
{
	struct lsv_vdev vdev;
	struct lsv_back members[3];
	sector_t sector[3];
	u32 calls[3];
	s32 submit_error[3];
	blk_status_t status[3];
};

/* Record the target and report the configured result without issuing disk I/O. */
static s32 lsv_test_member_submit(struct lsv_vio *vio, const struct lsv_vdev_target *target)
{
	struct kunit *test = kunit_get_current_test();
	struct lsv_vdev_test_ctx *ctx = test->priv;
	u32 index;

	for (index = 0; index < vio->vdev->nr_members; index++)
		if (target->member == &ctx->members[index])
			break;

	if (index == vio->vdev->nr_members)
	{
		KUNIT_FAIL(test, "Unknown target member");
		return -EINVAL;
	}

	ctx->calls[index]++;
	ctx->sector[index] = target->member_sector;
	if (ctx->submit_error[index])
		return ctx->submit_error[index];

	if (vio->member_result)
		vio->member_result(vio, index, ctx->status[index]);

	return 0;
}

static int lsv_vdev_test_init(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	test->priv = ctx;
	ctx->vdev.members = ctx->members;
	ctx->vdev.nr_members = ARRAY_SIZE(ctx->members);
	ctx->vdev.cell_sectors = 8;
	ctx->vdev.chunk_sectors = 16;
	ctx->members[0].usable_sectors = 64;
	ctx->members[1].usable_sectors = 40;
	ctx->members[2].usable_sectors = 48;

	kunit_activate_static_stub(test, lsv_vdev_member_submit, lsv_test_member_submit);
	return 0;
}

static void lsv_vdev_test_exit(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;

	if (vdev->ops && vdev->ops->destroy)
		vdev->ops->destroy(vdev);
}

static void LSV_KTEST(linear_boundaries)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;
	struct lsv_vio vio = { .vdev = vdev };

	vdev->ops = lsv_layout_lookup("linear");
	KUNIT_ASSERT_NOT_NULL(test, vdev->ops);
	KUNIT_ASSERT_EQ(test, vdev->ops->geometry(vdev), 0);
	KUNIT_EXPECT_EQ(test, vdev->capacity_sectors, 152);

	/* Last cell of the second member and first cell of the third. */
	vio.vsector = 96;
	KUNIT_ASSERT_EQ(test, vdev->ops->submit(&vio), 0);
	KUNIT_EXPECT_EQ(test, ctx->sector[1], LSV_MEMBER_META_SECTORS + 32);
	vio.vsector = 104;
	KUNIT_ASSERT_EQ(test, vdev->ops->submit(&vio), 0);
	KUNIT_EXPECT_EQ(test, ctx->sector[2], LSV_MEMBER_META_SECTORS);

	vio.vsector = 152;
	KUNIT_EXPECT_EQ(test, vdev->ops->submit(&vio), -EIO);
}

static void LSV_KTEST(raid0_stripes)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;
	struct lsv_vio vio = { .vdev = vdev };

	vdev->ops = lsv_layout_lookup("raid0");
	KUNIT_ASSERT_NOT_NULL(test, vdev->ops);
	KUNIT_ASSERT_EQ(test, vdev->ops->geometry(vdev), 0);
	/* The smallest member fits two full chunks and one extra cell. */
	KUNIT_EXPECT_EQ(test, vdev->capacity_sectors, 96);

	vio.vsector = 40;
	KUNIT_ASSERT_EQ(test, vdev->ops->submit(&vio), 0);
	KUNIT_EXPECT_EQ(test, ctx->sector[2], LSV_MEMBER_META_SECTORS + 8);
	vio.vsector = 48;
	KUNIT_ASSERT_EQ(test, vdev->ops->submit(&vio), 0);
	KUNIT_EXPECT_EQ(test, ctx->sector[0], LSV_MEMBER_META_SECTORS + 16);
}

static void LSV_KTEST(raid0_large_sector)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;
	const sector_t base = 1ULL << 32;
	struct lsv_vio vio = { .vdev = vdev };
	u32 i;

	for (i = 0; i < vdev->nr_members; i++)
		ctx->members[i].usable_sectors = base + 16;

	vdev->ops = lsv_layout_lookup("raid0");
	KUNIT_ASSERT_NOT_NULL(test, vdev->ops);
	KUNIT_ASSERT_EQ(test, vdev->ops->geometry(vdev), 0);
	KUNIT_EXPECT_EQ(test, vdev->capacity_sectors, 3 * (base + 16));

	/* Both the array sector and the offset on member 1 exceed U32_MAX. */
	vio.vsector = 3 * base + 16 + 3;
	KUNIT_ASSERT_EQ(test, vdev->ops->submit(&vio), 0);
	KUNIT_EXPECT_EQ(test, ctx->sector[1], LSV_MEMBER_META_SECTORS + base + 3);
}

static void LSV_KTEST(invalid_geometry)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;

	vdev->ops = lsv_layout_lookup("linear");
	KUNIT_ASSERT_NOT_NULL(test, vdev->ops);
	ctx->members[1].usable_sectors = 0;
	KUNIT_EXPECT_EQ(test, vdev->ops->geometry(vdev), -ENOSPC);
	ctx->members[1].usable_sectors = 40;

	vdev->ops = lsv_layout_lookup("raid0");
	KUNIT_ASSERT_NOT_NULL(test, vdev->ops);
	vdev->chunk_sectors = 12;
	KUNIT_EXPECT_EQ(test, vdev->ops->geometry(vdev), -EINVAL);
	vdev->chunk_sectors = 16;
	vdev->nr_members = 1;
	KUNIT_EXPECT_EQ(test, vdev->ops->geometry(vdev), -EINVAL);

	vdev->ops = lsv_layout_lookup("raid1");
	KUNIT_ASSERT_NOT_NULL(test, vdev->ops);
	KUNIT_EXPECT_EQ(test, vdev->ops->geometry(vdev), -EINVAL);
}

static void lsv_test_raid1_init(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;

	vdev->ops = lsv_layout_lookup("raid1");
	KUNIT_ASSERT_NOT_NULL(test, vdev->ops);
	KUNIT_ASSERT_EQ(test, vdev->ops->geometry(vdev), 0);
}

static struct lsv_vio *lsv_test_raid1_request(struct kunit *test, enum req_op op)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;
	size_t size = op == REQ_OP_READ ? vdev->read_io_size : vdev->write_io_size;
	struct lsv_vio *vio;

	vio = kunit_kzalloc(test, size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vio);
	vio->vdev = vdev;
	vio->bio = kunit_kzalloc(test, sizeof(*vio->bio), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vio->bio);
	vio->bio->bi_opf = op;
	return vio;
}

static void lsv_test_raid1_write(struct kunit *test, blk_status_t expected)
{
	struct lsv_vio *vio = lsv_test_raid1_request(test, REQ_OP_WRITE);

	KUNIT_ASSERT_EQ(test, vio->vdev->ops->submit(vio), 0);
	KUNIT_ASSERT_NOT_NULL(test, vio->finish);
	vio->finish(vio);
	KUNIT_EXPECT_EQ(test, vio->status, expected);
}

static void LSV_KTEST(raid1_missed_write)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vdev *vdev = &ctx->vdev;
	struct lsv_vio *vio;

	lsv_test_raid1_init(test);
	KUNIT_EXPECT_EQ(test, vdev->capacity_sectors, 40);

	ctx->status[0] = BLK_STS_IOERR;
	lsv_test_raid1_write(test, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, ctx->calls[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->calls[1], 1U);
	KUNIT_EXPECT_EQ(test, ctx->calls[2], 1U);

	/* Member 0 can respond again but missed the previous write. */
	ctx->status[0] = BLK_STS_OK;
	vio = lsv_test_raid1_request(test, REQ_OP_READ);
	KUNIT_ASSERT_EQ(test, vdev->ops->submit(vio), 0);
	KUNIT_EXPECT_EQ(test, ctx->calls[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->calls[1], 2U);
	KUNIT_EXPECT_EQ(test, ctx->calls[2], 1U);

	ctx->status[1] = BLK_STS_IOERR;
	ctx->status[2] = BLK_STS_IOERR;
	lsv_test_raid1_write(test, BLK_STS_IOERR);
	KUNIT_EXPECT_EQ(test, ctx->calls[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->calls[1], 3U);
	KUNIT_EXPECT_EQ(test, ctx->calls[2], 2U);
}

static void LSV_KTEST(raid1_partial_submission)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;

	lsv_test_raid1_init(test);
	ctx->submit_error[1] = -ENOMEM;
	lsv_test_raid1_write(test, BLK_STS_OK);

	/* No endio ran for member 1, but it still missed the write. */
	ctx->submit_error[1] = 0;
	lsv_test_raid1_write(test, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, ctx->calls[0], 2U);
	KUNIT_EXPECT_EQ(test, ctx->calls[1], 1U);
	KUNIT_EXPECT_EQ(test, ctx->calls[2], 2U);
}

static void LSV_KTEST(raid1_no_submission)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vio *vio;
	s32 rc;
	u32 i;

	lsv_test_raid1_init(test);
	for (i = 0; i < ctx->vdev.nr_members; i++)
		ctx->submit_error[i] = -ENOMEM;

	vio = lsv_test_raid1_request(test, REQ_OP_WRITE);
	rc = ctx->vdev.ops->submit(vio);
	KUNIT_ASSERT_EQ(test, rc, -ENOMEM);
	/* The common submit path records the error before calling finish. */
	vio->status = errno_to_blk_status(rc);
	KUNIT_ASSERT_NOT_NULL(test, vio->finish);
	vio->finish(vio);
	KUNIT_EXPECT_EQ(test, vio->status, errno_to_blk_status(-ENOMEM));

	/* No disk changed, so every mirror must still accept writes. */
	for (i = 0; i < ctx->vdev.nr_members; i++)
		ctx->submit_error[i] = 0;
	lsv_test_raid1_write(test, BLK_STS_OK);
	for (i = 0; i < ctx->vdev.nr_members; i++)
		KUNIT_EXPECT_EQ(test, ctx->calls[i], 2U);
}

static void LSV_KTEST(raid1_overlapping_writes)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vio *first;

	lsv_test_raid1_init(test);
	/* Only member 0 confirmed the first write. Delay its finalization. */
	ctx->status[1] = BLK_STS_IOERR;
	ctx->status[2] = BLK_STS_IOERR;
	first = lsv_test_raid1_request(test, REQ_OP_WRITE);
	first->vsector = ctx->vdev.cell_sectors;
	KUNIT_ASSERT_EQ(test, ctx->vdev.ops->submit(first), 0);

	/* A write to another cell makes member 0 stale before finish runs. */
	ctx->status[0] = BLK_STS_IOERR;
	ctx->status[1] = BLK_STS_OK;
	ctx->status[2] = BLK_STS_OK;
	lsv_test_raid1_write(test, BLK_STS_OK);

	KUNIT_ASSERT_NOT_NULL(test, first->finish);
	first->finish(first);
	KUNIT_EXPECT_EQ(test, first->status, BLK_STS_IOERR);
}

static void LSV_KTEST(raid1_flush)(struct kunit *test)
{
	struct lsv_vdev_test_ctx *ctx = test->priv;
	struct lsv_vio *vio;

	lsv_test_raid1_init(test);
	ctx->status[0] = BLK_STS_IOERR;
	lsv_test_raid1_write(test, BLK_STS_OK);

	ctx->status[0] = BLK_STS_OK;
	ctx->status[1] = BLK_STS_IOERR;
	vio = lsv_test_raid1_request(test, REQ_OP_FLUSH);
	KUNIT_ASSERT_NOT_NULL(test, ctx->vdev.ops->flush);
	KUNIT_ASSERT_EQ(test, ctx->vdev.ops->flush(vio), 0);
	KUNIT_ASSERT_NOT_NULL(test, vio->finish);
	vio->finish(vio);
	KUNIT_EXPECT_EQ(test, vio->status, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, ctx->calls[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->calls[1], 2U);
	KUNIT_EXPECT_EQ(test, ctx->calls[2], 2U);
	KUNIT_EXPECT_EQ(test, ctx->sector[1], 0);
	KUNIT_EXPECT_EQ(test, ctx->sector[2], 0);

	/* Only member 2 is still in sync after the flush. */
	ctx->status[1] = BLK_STS_OK;
	lsv_test_raid1_write(test, BLK_STS_OK);
	KUNIT_EXPECT_EQ(test, ctx->calls[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->calls[1], 2U);
	KUNIT_EXPECT_EQ(test, ctx->calls[2], 3U);
}

static struct kunit_case __cases[] = {
	LSV_KUNIT_CASE(linear_boundaries),
	LSV_KUNIT_CASE(raid0_stripes),
	LSV_KUNIT_CASE(raid0_large_sector),
	LSV_KUNIT_CASE(invalid_geometry),
	LSV_KUNIT_CASE(raid1_missed_write),
	LSV_KUNIT_CASE(raid1_partial_submission),
	LSV_KUNIT_CASE(raid1_no_submission),
	LSV_KUNIT_CASE(raid1_overlapping_writes),
	LSV_KUNIT_CASE(raid1_flush),
	{}
};

static struct kunit_suite __suite = {
	.name		= "lsv_vdev",
	.init		= lsv_vdev_test_init,
	.exit		= lsv_vdev_test_exit,
	.test_cases	= __cases,
};

kunit_test_suites(&__suite);
