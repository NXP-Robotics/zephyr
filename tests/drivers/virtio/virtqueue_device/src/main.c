/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/virtio/virtio_config.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define NUM 8U

/* driver half and device half on the same rings */
static struct virtq drv;
static struct virtq_dev dev;

static uint8_t bufs[3][16];

/* driver side: take the next entry of the used ring */
static void driver_get_used(uint16_t n, uint32_t *id, uint32_t *len)
{
	zassert_equal(sys_le16_to_cpu(drv.used->idx), n + 1U);
	*id = sys_le32_to_cpu(drv.used->ring[n % NUM].id);
	*len = sys_le32_to_cpu(drv.used->ring[n % NUM].len);
}

/* takes the next chain and expects n buffers */
static uint16_t get_chain(struct virtq_dev_seg *segs, int n)
{
	uint16_t head;

	zassert_equal(virtq_dev_get_chain(&dev, &head, segs, NUM), n);

	return head;
}

/* driver side: describe descriptor i */
static void desc_set(uint16_t i, void *buf, uint32_t len, uint16_t flags, uint16_t next)
{
	drv.desc[i].addr = sys_cpu_to_le64((uintptr_t)buf);
	drv.desc[i].len = sys_cpu_to_le32(len);
	drv.desc[i].flags = sys_cpu_to_le16(flags);
	drv.desc[i].next = sys_cpu_to_le16(next);
}

/* driver side: make the chain at head available */
static void avail_push(uint16_t head)
{
	uint16_t idx = sys_le16_to_cpu(drv.avail->idx);

	drv.avail->ring[idx % NUM] = sys_cpu_to_le16(head);
	drv.avail->idx = sys_cpu_to_le16(idx + 1U);
}

/* driver side: post a chain of bufs[0] to bufs[count - 1], device readable ones first */
static void driver_add(uint16_t count, uint16_t readable)
{
	for (uint16_t i = 0; i < count; i++) {
		desc_set(i, bufs[i], sizeof(bufs[i]),
			 (i < readable ? 0 : VIRTQ_DESC_F_WRITE) |
				 (i + 1U < count ? VIRTQ_DESC_F_NEXT : 0),
			 i + 1U);
	}
	avail_push(0);
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(virtq_create(&drv, NUM));
	zassert_ok(virtq_dev_init(&dev, NUM, drv.desc, drv.avail, drv.used));
	memset(bufs, 0, sizeof(bufs));
}

static void after_each(void *fixture)
{
	ARG_UNUSED(fixture);

	virtq_free(&drv);
}

ZTEST(virtqueue_device, test_single_buffer_round_trip)
{
	struct virtq_dev_seg seg[NUM];
	uint32_t id, len;
	uint16_t head;

	driver_add(1, 0);
	head = get_chain(seg, 1);
	zassert_equal(seg[0].addr, (uintptr_t)bufs[0]);
	zassert_equal(seg[0].len, sizeof(bufs[0]));
	zassert_true(seg[0].is_write);

	memcpy((void *)(uintptr_t)seg[0].addr, "pong", 4);
	zassert_ok(virtq_dev_add_used(&dev, head, 4));

	driver_get_used(0, &id, &len);
	zassert_equal(id, head);
	zassert_equal(len, 4);
	zassert_mem_equal(bufs[0], "pong", 4);
	zassert_equal(virtq_dev_get_chain(&dev, &head, seg, NUM), -EAGAIN);
}

ZTEST(virtqueue_device, test_chain_readable_and_writable)
{
	struct virtq_dev_seg seg[NUM];
	uint32_t id, len;
	uint16_t head;

	driver_add(3, 2);
	head = get_chain(seg, 3);
	for (uint16_t i = 0; i < 3; i++) {
		zassert_equal(seg[i].addr, (uintptr_t)bufs[i]);
		zassert_equal(seg[i].len, sizeof(bufs[i]));
		zassert_equal(seg[i].is_write, i == 2U);
	}

	zassert_ok(virtq_dev_add_used(&dev, head, sizeof(bufs[2])));
	driver_get_used(0, &id, &len);
	zassert_equal(id, head);
	zassert_equal(len, sizeof(bufs[2]));
}

ZTEST(virtqueue_device, test_empty_ring)
{
	struct virtq_dev_seg seg[NUM];
	uint16_t head;

	zassert_equal(virtq_dev_get_chain(&dev, &head, seg, NUM), -EAGAIN);
}

ZTEST(virtqueue_device, test_unget_returns_same_head)
{
	struct virtq_dev_seg seg[NUM];
	uint16_t head;

	driver_add(1, 1);
	head = get_chain(seg, 1);
	virtq_dev_unget_avail(&dev);
	zassert_equal(get_chain(seg, 1), head);
	get_chain(seg, -EAGAIN);
}

ZTEST(virtqueue_device, test_head_out_of_range)
{
	struct virtq_dev_seg seg[NUM];
	uint16_t head = 0xabcd;

	drv.avail->ring[0] = sys_cpu_to_le16(NUM);
	drv.avail->idx = sys_cpu_to_le16(1);
	zassert_equal(virtq_dev_get_chain(&dev, &head, seg, NUM), -EIO);
	zassert_equal(head, 0xabcd);
	zassert_equal(dev.last_avail_idx, 0);
}

ZTEST(virtqueue_device, test_avail_idx_jump)
{
	struct virtq_dev_seg seg[NUM];

	drv.avail->idx = sys_cpu_to_le16(NUM + 1U);
	get_chain(seg, -EIO);
	/* a driver reset that zeroes the ring looks the same from the device */
	dev.last_avail_idx = 5;
	drv.avail->idx = 0;
	get_chain(seg, -EIO);
	/* a full ring is fine */
	dev.last_avail_idx = 0;
	drv.avail->idx = sys_cpu_to_le16(NUM);
	get_chain(seg, 0);
}

ZTEST(virtqueue_device, test_bad_chains)
{
	struct virtq_dev_seg seg[NUM];
	uint16_t head;

	/* loop 0 -> 1 -> 0 */
	desc_set(0, bufs[0], 4, VIRTQ_DESC_F_NEXT, 1);
	desc_set(1, bufs[1], 4, VIRTQ_DESC_F_NEXT, 0);
	avail_push(0);
	zassert_equal(virtq_dev_get_chain(&dev, &head, seg, NUM), -EBADMSG);
	zassert_equal(head, 0);

	/* next out of range */
	desc_set(1, bufs[1], 4, VIRTQ_DESC_F_NEXT, NUM);
	avail_push(0);
	get_chain(seg, -EBADMSG);

	/* indirect */
	desc_set(1, bufs[1], 4, VIRTQ_DESC_F_INDIRECT, 0);
	avail_push(0);
	get_chain(seg, -EBADMSG);

	/* readable after writable */
	desc_set(0, bufs[0], 4, VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE, 1);
	desc_set(1, bufs[1], 4, 0, 0);
	avail_push(0);
	get_chain(seg, -EBADMSG);

	/* more buffers than the caller takes */
	desc_set(0, bufs[0], 4, VIRTQ_DESC_F_NEXT, 1);
	avail_push(0);
	zassert_equal(virtq_dev_get_chain(&dev, &head, seg, 1), -EBADMSG);

	/* a bad chain is taken: the ring goes on */
	zassert_equal(dev.last_avail_idx, 5);
	get_chain(seg, -EAGAIN);

	zassert_equal(virtq_dev_add_used(&dev, NUM, 0), -EINVAL);
	zassert_equal(drv.used->idx, 0);
}

ZTEST(virtqueue_device, test_zero_length_skipped)
{
	struct virtq_dev_seg seg[NUM];

	/* empty readable, writable, empty writable */
	desc_set(0, bufs[0], 0, VIRTQ_DESC_F_NEXT, 1);
	desc_set(1, bufs[1], 4, VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE, 2);
	desc_set(2, bufs[2], 0, VIRTQ_DESC_F_WRITE, 0);
	avail_push(0);
	get_chain(seg, 1);
	zassert_equal(seg[0].addr, (uintptr_t)bufs[1]);
	zassert_true(seg[0].is_write);

	/* a zero length readable buffer after a writable one is skipped too */
	desc_set(2, bufs[2], 0, 0, 0);
	avail_push(0);
	get_chain(seg, 1);

	/* the longest chain without a loop */
	for (uint16_t i = 0; i < NUM; i++) {
		desc_set(i, bufs[0], 1, i + 1U < NUM ? VIRTQ_DESC_F_NEXT : 0, i + 1U);
	}
	avail_push(0);
	get_chain(seg, NUM);
}

ZTEST(virtqueue_device, test_64bit_address)
{
	struct virtq_dev_seg seg[NUM];

	desc_set(0, NULL, 4, 0, 0);
	drv.desc[0].addr = sys_cpu_to_le64(0x123456789abcdef0ULL);
	avail_push(0);
	get_chain(seg, 1);
	zassert_equal(seg[0].addr, 0x123456789abcdef0ULL);
}

ZTEST(virtqueue_device, test_index_wrap)
{
	struct virtq_dev_seg seg[NUM];
	uint16_t head;

	/* both sides just before the wrap of the 16 bit indexes */
	drv.avail->idx = sys_cpu_to_le16(0xfffe);
	drv.used->idx = sys_cpu_to_le16(0xfffe);
	dev.last_avail_idx = 0xfffe;
	dev.used_idx = 0xfffe;

	for (uint16_t i = 0; i < 4; i++) {
		desc_set(i, bufs[0], 4, VIRTQ_DESC_F_WRITE, 0);
		avail_push(i);
	}
	zassert_equal(sys_le16_to_cpu(drv.avail->idx), 2);
	for (uint16_t i = 0; i < 4; i++) {
		head = get_chain(seg, 1);
		zassert_equal(head, i);
		zassert_ok(virtq_dev_add_used(&dev, head, i));
		zassert_false(virtq_dev_used_idx_changed(&dev));
	}
	get_chain(seg, -EAGAIN);
	zassert_equal(sys_le16_to_cpu(drv.used->idx), 2);
	zassert_equal(sys_le32_to_cpu(drv.used->ring[(0xfffeU + 3U) % NUM].id), 3);
	zassert_equal(sys_le32_to_cpu(drv.used->ring[(0xfffeU + 3U) % NUM].len), 3);
}

ZTEST(virtqueue_device, test_notification_suppression)
{
	struct virtq_dev_seg seg[NUM];

	driver_add(1, 1);
	zassert_true(virtq_dev_notification_needed(&dev));
	drv.avail->flags = sys_cpu_to_le16(VIRTQ_AVAIL_F_NO_INTERRUPT);
	zassert_false(virtq_dev_notification_needed(&dev));

	zassert_false(virtq_dev_set_notify(&dev, false));
	zassert_equal(sys_le16_to_cpu(drv.used->flags), VIRTQ_USED_F_NO_NOTIFY);

	/* the chain added above is not taken yet: re-enabling reports it */
	zassert_true(virtq_dev_set_notify(&dev, true));
	zassert_equal(drv.used->flags, 0);
	get_chain(seg, 1);
	zassert_false(virtq_dev_set_notify(&dev, true));
}

ZTEST(virtqueue_device, test_used_idx_changed)
{
	struct virtq_dev_seg seg[NUM];

	zassert_false(virtq_dev_used_idx_changed(&dev));
	driver_add(1, 1);
	zassert_ok(virtq_dev_add_used(&dev, get_chain(seg, 1), 0));
	zassert_false(virtq_dev_used_idx_changed(&dev));

	/* driver reset zeroes the rings */
	drv.used->idx = 0;
	zassert_true(virtq_dev_used_idx_changed(&dev));

	/* rings left over from an earlier driver are stale after init */
	drv.used->idx = sys_cpu_to_le16(3);
	zassert_ok(virtq_dev_init(&dev, NUM, drv.desc, drv.avail, drv.used));
	zassert_true(virtq_dev_used_idx_changed(&dev));
}

static int invalidates, flushes;
static void *last_flush;

static void count_invalidate(void *addr, size_t len)
{
	zassert_not_null(addr);
	zassert_true(len > 0);
	invalidates++;
}

static void count_flush(void *addr, size_t len)
{
	zassert_true(len > 0);
	last_flush = addr;
	flushes++;
}

ZTEST(virtqueue_device, test_cache_hooks)
{
	struct virtq_dev_seg seg[NUM];
	uint16_t head;

	invalidates = 0;
	flushes = 0;
	dev.invalidate = count_invalidate;
	dev.flush = count_flush;

	driver_add(1, 0);
	head = get_chain(seg, 1);
	zassert_equal(invalidates, 3); /* avail idx, ring entry, descriptor */

	zassert_ok(virtq_dev_add_used(&dev, head, 1));
	zassert_equal(flushes, 2); /* ring entry, used idx */
	zassert_equal(last_flush, &drv.used->idx);

	zassert_true(virtq_dev_notification_needed(&dev));
	zassert_false(virtq_dev_set_notify(&dev, true));
	zassert_false(virtq_dev_used_idx_changed(&dev));
	zassert_equal(invalidates, 6);
	zassert_equal(flushes, 3);
}

ZTEST(virtqueue_device, test_init_validation)
{
	static uint8_t ring[8192] __aligned(4096);
	struct virtq_dev q;

	zassert_equal(virtq_dev_init(&q, 0, drv.desc, drv.avail, drv.used), -EINVAL);
	zassert_equal(virtq_dev_init(&q, 6, drv.desc, drv.avail, drv.used), -EINVAL);
	zassert_equal(virtq_dev_init(&q, 65536U, drv.desc, drv.avail, drv.used), -EINVAL);
	zassert_equal(virtq_dev_init(&q, NUM, (void *)(ring + 8), drv.avail, drv.used), -EINVAL);
	zassert_equal(virtq_dev_init(&q, NUM, drv.desc, drv.avail, (void *)(ring + 2)), -EINVAL);
	zassert_equal(virtq_dev_init_ring(&q, ring, 4, 2), -EINVAL);
	zassert_equal(virtq_dev_init_ring(&q, ring, 4, 24), -EINVAL);
	zassert_equal(virtq_dev_init_ring(&q, ring, 4, 0), -EINVAL);

	/* layout as vring_init(): 64 byte table, avail ring of 14 bytes */
	zassert_ok(virtq_dev_init_ring(&q, ring, 4, 4096));
	zassert_equal_ptr(q.desc, ring);
	zassert_equal_ptr(q.avail, ring + 64);
	zassert_equal_ptr(q.used, ring + 4096);
	zassert_ok(virtq_dev_init_ring(&q, ring, 4, 16));
	zassert_equal_ptr(q.used, ring + 80);
}

ZTEST_SUITE(virtqueue_device, NULL, NULL, before_each, after_each, NULL);
