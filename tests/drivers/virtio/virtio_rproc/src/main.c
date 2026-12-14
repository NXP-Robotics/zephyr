/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test plays the remoteproc host: it reads the published resource
 * table, places vrings, writes the status and kicks through a fake mailbox.
 */

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/drivers/virtio/virtio_config.h>
#include <zephyr/drivers/virtio/virtio_rproc.h>
#include <zephyr/init.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define SHM              DT_REG_ADDR(DT_NODELABEL(shm))
#define POOL             DT_REG_ADDR(DT_NODELABEL(pool))
#define TABLE            ((uint8_t *)DT_REG_ADDR(DT_NODELABEL(rsc_table)))
#define DRIVER_OK_STATUS 0x0f
/* vring alignment without vring-align */
#define ALIGN_DEFAULT                                                                              \
	(IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE)                                   \
		 ? MAX(sys_cache_data_line_size_get(), 16U)                                        \
		 : 16U)

/* mirror of the resource table format */
struct rsc_vring {
	uint32_t da, align, num, notifyid, reserved;
};

struct rsc_vdev {
	uint32_t type, id, notifyid, dfeatures, gfeatures, config_len;
	uint8_t status, num_of_vrings, reserved[2];
	struct rsc_vring vring[];
};

/* fake mailbox */
#define DT_DRV_COMPAT vnd_mbox

static mbox_callback_t mbox_cb;
static void *mbox_user_data;
static uint32_t mbox_sent, mbox_last;
static int mbox_ret;

static int fmbox_send(const struct device *dev, mbox_channel_id_t ch, const struct mbox_msg *msg)
{
	mbox_sent++;
	memcpy(&mbox_last, msg->data, sizeof(mbox_last));

	return mbox_ret;
}

static int fmbox_register(const struct device *dev, mbox_channel_id_t ch, mbox_callback_t cb,
			  void *user_data)
{
	mbox_cb = cb;
	mbox_user_data = user_data;

	return 0;
}

static int fmbox_mtu(const struct device *dev)
{
	return 4;
}

static uint32_t fmbox_max_channels(const struct device *dev)
{
	return 4;
}

static int fmbox_set_enabled(const struct device *dev, mbox_channel_id_t ch, bool enabled)
{
	return 0;
}

static DEVICE_API(mbox, fmbox_api) = {
	.send = fmbox_send,
	.register_callback = fmbox_register,
	.mtu_get = fmbox_mtu,
	.max_channels_get = fmbox_max_channels,
	.set_enabled = fmbox_set_enabled,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, PRE_KERNEL_1, 0, &fmbox_api);

static void kick(void)
{
	mbox_cb(NULL, 2, mbox_user_data, NULL);
}

/* a kick that carries the notify id of a vring */
static void kick_id(uint32_t id)
{
	struct mbox_msg msg = {.data = &id, .size = sizeof(id)};

	mbox_cb(NULL, 2, mbox_user_data, &msg);
}

/* vdev0 is described by the test, like an rpmsg device served by OpenAMP */
static const struct device *const vdev0 = DEVICE_DT_GET(DT_NODELABEL(vdev0));
static const struct device *const vdev1 = DEVICE_DT_GET(DT_NODELABEL(vdev1));
static const struct device *const vdev2 = DEVICE_DT_GET(DT_NODELABEL(vdev2));
static int raw_attached, raw_detached, raw_kicked;

static void raw_attach(const struct device *dev, void *user_data)
{
	raw_attached++;
}

static void raw_detach(const struct device *dev, void *user_data)
{
	raw_detached++;
}

static int raw_kick(const struct device *dev, void *user_data)
{
	raw_kicked++;

	return 0;
}

static const struct virtio_dev_queue raw_queues[] = {{8}, {8}};

static const struct virtio_dev_desc raw_desc = {
	.device_id = 7,
	.features = BIT(0),
	.queues = raw_queues,
	.num_queues = 2,
	.attached = raw_attach,
	.detached = raw_detach,
	.kicked = raw_kick,
};

static int describe_again;
static uint64_t early_features;

static int describe_raw(void)
{
	int ret = virtio_rproc_describe_raw(vdev0, &raw_desc);

	describe_again = virtio_rproc_describe_raw(vdev0, &raw_desc);
	/* before the table is published */
	virtio_dev_wake(vdev0);
	early_features = virtio_dev_read_driver_features(vdev0);

	return ret;
}

SYS_INIT(describe_raw, APPLICATION, 0);

static struct rsc_vdev *vdev_rsc(int i)
{
	return (struct rsc_vdev *)(TABLE + ((uint32_t *)TABLE)[4 + i]);
}

/* wait until cond holds, up to half a second */
#define SETTLE(cond) WAIT_FOR((cond), 500000, k_sleep(K_MSEC(5)))

/* driver side of a vring, using virtq_dev only for the layout */
static void ring_place(int vdev, int q, uintptr_t da, struct virtq_dev *r)
{
	struct rsc_vring *vr = &vdev_rsc(vdev)->vring[q];

	zassert_ok(virtq_dev_init_ring(r, (void *)da, vr->num, vr->align));
	memset((void *)da, 0, (uintptr_t)&r->used->ring[vr->num] + 2 - da);
	vr->da = da;
	vr->notifyid = 100 + 10 * vdev + q;
}

static void ring_post(struct virtq_dev *r, uint16_t head, void *buf, uint32_t len, uint16_t flags,
		      uint16_t next)
{
	r->desc[head] = (struct virtq_desc){
		.addr = (uintptr_t)buf, .len = len, .flags = flags, .next = next};
}

static void ring_avail(struct virtq_dev *r, uint16_t head)
{
	r->avail->ring[r->avail->idx & (r->num - 1)] = head;
	r->avail->idx++;
}

/* reset the device, as the driver does on a rebind */
static void drv_reset(int vdev)
{
	vdev_rsc(vdev)->status = 0;
	k_sleep(K_MSEC(50));
}

static void drv_ok(int vdev)
{
	vdev_rsc(vdev)->status = DRIVER_OK_STATUS;
	kick();
}

/* the table as published, before the tests play the driver */
static uint32_t published[220 / 4];

static void *snapshot(void)
{
	memcpy(published, TABLE, sizeof(published));

	return NULL;
}

ZTEST(virtio_rproc, test_table)
{
	const uint8_t mac[] = {2, 0, 0, 0, 0, 1};
	uint8_t *table = (uint8_t *)published;
	uint32_t *hdr = published;
	struct rsc_vdev *v;

	zassert_equal(hdr[0], 1);
	zassert_equal(hdr[1], 3);
	zassert_equal(hdr[4], 28);
	zassert_equal(hdr[5], 96);
	zassert_equal(hdr[6], 144);

	v = (struct rsc_vdev *)(table + hdr[4]);
	zassert_equal(v->type, 3);
	zassert_equal(v->id, 7);
	zassert_equal(v->dfeatures, 1);
	zassert_equal(v->num_of_vrings, 2);
	zassert_equal(v->config_len, 0);
	zassert_equal(v->vring[1].num, 8);
	zassert_equal(v->vring[1].align, ALIGN_DEFAULT);
	zassert_equal(v->vring[1].da, 0xffffffff);

	v = (struct rsc_vdev *)(table + hdr[5]);
	zassert_equal(v->id, 4);
	zassert_equal(v->num_of_vrings, 1);
	zassert_equal(v->vring[0].num, 1);
	zassert_equal(v->vring[0].align, ALIGN_DEFAULT);

	v = (struct rsc_vdev *)(table + hdr[6]);
	zassert_equal(v->id, 1);
	zassert_equal(v->dfeatures, BIT(5));
	zassert_equal(v->num_of_vrings, 2);
	zassert_equal(v->vring[0].num, 128);
	zassert_equal(v->vring[0].align, 64);
	zassert_equal(v->config_len, 8);
	zassert_mem_equal(&v->vring[2], mac, sizeof(mac));

	/* dump for comparison with other resource tables */
	for (int i = 0; i < ARRAY_SIZE(published); i++) {
		TC_PRINT("rsc %03d: %08x\n", i * 4, published[i]);
	}
}

ZTEST(virtio_rproc, test_raw_vdev)
{
	uint32_t notifyid, align;
	int attached = raw_attached;
	int detached = raw_detached;
	int kicked;
	struct virtq_dev r0, r1;

	drv_reset(0);
	ring_place(0, 0, SHM, &r0);
	ring_place(0, 1, SHM + 0x1000, &r1);
	/* history on the rings does not matter: the caller serves them */
	r0.used->idx = 5;
	drv_ok(0);
	zassert_true(SETTLE(raw_attached == attached + 1));
	zassert_equal_ptr(virtio_rproc_get_vring(vdev0, 1, &notifyid, &align),
			  (void *)(SHM + 0x1000));
	zassert_equal(notifyid, 101);
	zassert_equal(align, ALIGN_DEFAULT);
	zassert_is_null(virtio_dev_get_virtqueue(vdev0, 0));

	mbox_sent = 0;
	zassert_ok(virtio_rproc_notify_id(vdev0, 42));
	zassert_equal(mbox_sent, 1);
	zassert_equal(mbox_last, 42);

	kick();
	zassert_true(SETTLE(raw_kicked > 0));
	kicked = raw_kicked;
	kick_id(101);
	zassert_true(SETTLE(raw_kicked > kicked));
	kicked = raw_kicked;
	kick_id(7);
	zassert_true(SETTLE(raw_kicked > kicked));

	drv_reset(0);
	zassert_equal(raw_detached, detached + 1);
	zassert_is_null(virtio_rproc_get_vring(vdev0, 1, &notifyid, &align));
}

static uint8_t *const rng_buf = (uint8_t *)POOL;

static void rng_attach(struct virtq_dev *r)
{
	drv_reset(1);
	ring_place(1, 0, SHM + 0x10000, r);
	drv_ok(1);
	zassert_true(SETTLE(virtio_dev_get_virtqueue(vdev1, 0) != NULL));
}

static bool rng_request(struct virtq_dev *r, void *buf, uint32_t len)
{
	uint16_t used = r->used->idx;

	ring_post(r, 0, buf, len, VIRTQ_DESC_F_WRITE, 0);
	ring_avail(r, 0);
	kick();

	return SETTLE(r->used->idx != used);
}

ZTEST(virtio_rproc, test_entropy)
{
	static const uint8_t zero[16];
	struct virtq_dev r;

	rng_attach(&r);
	memset(rng_buf, 0, 16);
	mbox_sent = 0;
	zassert_true(rng_request(&r, rng_buf, 16));
	zassert_equal(r.used->ring[0].id, 0);
	zassert_equal(r.used->ring[0].len, 16);
	zassert_true(memcmp(rng_buf, zero, sizeof(zero)) != 0);
	zassert_equal(mbox_sent, 1);
	zassert_equal(mbox_last, 110);

	/* buffer outside the pool of the vdev: returned empty */
	zassert_true(rng_request(&r, (void *)SHM, 16));
	zassert_equal(r.used->ring[0].len, 0);

	/* suppressed notification */
	r.avail->flags = VIRTQ_AVAIL_F_NO_INTERRUPT;
	mbox_sent = 0;
	zassert_true(rng_request(&r, rng_buf, 16));
	zassert_equal(mbox_sent, 0);
	r.avail->flags = 0;

	/* a long request gets a bounded part */
	zassert_true(rng_request(&r, rng_buf, 4096));
	zassert_equal(r.used->ring[0].len, 64);

	/* a device readable buffer is returned empty */
	ring_post(&r, 0, rng_buf, 16, 0, 0);
	ring_avail(&r, 0);
	kick();
	zassert_true(SETTLE(r.used->idx == 5));
	zassert_equal(r.used->ring[0].len, 0);

	/* a busy mailbox counts as notified */
	mbox_ret = -EBUSY;
	zassert_ok(virtio_rproc_notify_id(vdev1, 3));
	mbox_ret = 0;
}

/* a kick naming a vdev serves it at once and leaves the others to their poll */
ZTEST(virtio_rproc, test_wake)
{
	int attached = raw_attached;
	struct virtq_dev r, r0, r1;
	uint16_t used;
	int kicked;

	drv_reset(0);
	ring_place(0, 0, SHM, &r0);
	ring_place(0, 1, SHM + 0x1000, &r1);
	drv_ok(0);
	zassert_true(SETTLE(raw_attached == attached + 1));
	rng_attach(&r);

	used = r.used->idx;
	ring_post(&r, 0, rng_buf, 16, VIRTQ_DESC_F_WRITE, 0);
	ring_avail(&r, 0);
	kick_id(110);
	k_sleep(K_MSEC(2));
	zassert_equal(r.used->idx, (uint16_t)(used + 1));

	/* after the second call of the entropy device the next poll is a period away */
	k_sleep(K_MSEC(5));
	ring_avail(&r, 0);
	kicked = raw_kicked;
	kick_id(100);
	k_sleep(K_MSEC(2));
	zassert_true(raw_kicked > kicked);
	zassert_equal(r.used->idx, (uint16_t)(used + 1));
	kick_id(110);
	k_sleep(K_MSEC(2));
	zassert_equal(r.used->idx, (uint16_t)(used + 2));

	drv_reset(0);
}

ZTEST(virtio_rproc, test_entropy_reset)
{
	struct virtq_dev r;

	rng_attach(&r);
	zassert_true(rng_request(&r, rng_buf, 8));

	/* the driver went away and came back with stale rings */
	drv_reset(1);
	zassert_is_null(virtio_dev_get_virtqueue(vdev1, 0));
	drv_ok(1);
	zassert_false(rng_request(&r, rng_buf, 8));

	/* the next reset with fresh rings attaches */
	rng_attach(&r);
	zassert_true(rng_request(&r, rng_buf, 8));

	/* rings zeroed behind the device while DRIVER_OK stays set */
	memset((uint8_t *)SHM + 0x10000, 0, 0x100);
	zassert_true(rng_request(&r, rng_buf, 8));

	/* stale rings, then a rebind that keeps DRIVER_OK but zeroes them */
	r.used->idx = 7;
	drv_reset(1);
	drv_ok(1);
	zassert_false(rng_request(&r, rng_buf, 8));
	memset((uint8_t *)SHM + 0x10000, 0, 0x100);
	kick();
	zassert_true(SETTLE(virtio_dev_get_virtqueue(vdev1, 0) != NULL));
	zassert_true(rng_request(&r, rng_buf, 8));
}

ZTEST(virtio_rproc, test_entropy_malformed)
{
	struct virtq_dev r;

	rng_attach(&r);
	/* avail index jumps by more than the ring size */
	r.avail->idx += 5;
	kick();
	zassert_true(SETTLE(virtio_dev_get_virtqueue(vdev1, 0) == NULL));
	r.avail->idx -= 5;
	zassert_false(rng_request(&r, rng_buf, 8));

	/* served again after a reset */
	rng_attach(&r);
	zassert_true(rng_request(&r, rng_buf, 8));

	/* a rebind faster than the poll period: the rings change, the status not */
	r.avail->idx += 5;
	kick();
	zassert_true(SETTLE(virtio_dev_get_virtqueue(vdev1, 0) == NULL));
	memset((uint8_t *)SHM + 0x10000, 0, 0x100);
	kick();
	zassert_true(SETTLE(virtio_dev_get_virtqueue(vdev1, 0) != NULL));
	zassert_true(rng_request(&r, rng_buf, 8));
}

ZTEST(virtio_rproc, test_describe)
{
	static const struct virtio_dev_queue q = {.size = 3};
	struct virtio_dev_desc d = raw_desc;

	zassert_equal(describe_again, -EALREADY);
	zassert_equal(early_features, 0);
	zassert_equal(virtio_dev_describe(vdev1, &raw_desc), -EBUSY);

	d.kicked = NULL;
	zassert_equal(virtio_dev_describe(vdev1, &d), -EINVAL);
	d = raw_desc;
	d.features = BIT64(VIRTIO_RING_F_EVENT_IDX);
	zassert_equal(virtio_dev_describe(vdev1, &d), -EINVAL);
	d.features = BIT64(VIRTIO_F_VERSION_1);
	zassert_equal(virtio_dev_describe(vdev1, &d), -EINVAL);
	d = raw_desc;
	d.queues = &q;
	d.num_queues = 1;
	zassert_equal(virtio_dev_describe(vdev1, &d), -EINVAL);
	d.num_queues = CONFIG_VIRTIO_RPROC_MAX_QUEUES + 1;
	zassert_equal(virtio_dev_describe(vdev1, &d), -EINVAL);

	/* rpmsg is not a modern device, the others are */
	zassert_equal(virtio_dev_read_driver_features(vdev0) & BIT64(VIRTIO_F_VERSION_1), 0);
	zassert_not_equal(virtio_dev_read_driver_features(vdev1) & BIT64(VIRTIO_F_VERSION_1), 0);

	/* bits that were not offered are not reported */
	vdev_rsc(0)->gfeatures = UINT32_MAX;
	zassert_equal(virtio_dev_read_driver_features(vdev0), BIT(0));
	vdev_rsc(0)->gfeatures = 0;

	/* no memory-region: no buffers, and only a raw description */
	zassert_is_null(virtio_dev_buf_prepare(vdev0, SHM, 4, true));
	zassert_equal(virtio_dev_describe(vdev0, &raw_desc), -EINVAL);
}

ZTEST(virtio_rproc, test_vring_outside_window)
{
	struct virtq_dev r;

	drv_reset(1);
	ring_place(1, 0, SHM + 0x10000, &r);
	vdev_rsc(1)->vring[0].da = SHM + 0x100000 - 16;
	drv_ok(1);
	k_sleep(K_MSEC(50));
	zassert_is_null(virtio_dev_get_virtqueue(vdev1, 0));

	rng_attach(&r);
}

static const uint8_t arp_request[] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0,   1, 0x08, 0x06,
	0,    1,    0x08, 0,    6,    4,    0, 1, 2, 0, 0,   0, 0,    1,
	192,  0,    2,    1,    0,    0,    0, 0, 0, 0, 192, 0, 2,    2,
};
static uint8_t *const tx_buf = (uint8_t *)POOL + 0x1000;
static uint8_t *const rx_buf = (uint8_t *)POOL + 0x2000;

static void net_attach(struct virtq_dev *rx, struct virtq_dev *tx)
{
	drv_reset(2);
	ring_place(2, 0, SHM + 0x20000, rx);
	ring_place(2, 1, SHM + 0x28000, tx);
	drv_ok(2);
	zassert_true(SETTLE(virtio_dev_get_virtqueue(vdev2, 0) != NULL));
	/* let the interface come up after the carrier */
	k_sleep(K_MSEC(100));

	memset(tx_buf, 0, 12);
	memcpy(tx_buf + 12, arp_request, sizeof(arp_request));
}

/* the driver transmits the ARP request: header and frame in two segments */
static void net_send_arp(struct virtq_dev *tx)
{
	ring_post(tx, 0, tx_buf, 12, VIRTQ_DESC_F_NEXT, 1);
	ring_post(tx, 1, tx_buf + 12, sizeof(arp_request), 0, 0);
	ring_avail(tx, 0);
	kick();
}

static void net_check_reply(void)
{
	zassert_equal(sys_get_le16(rx_buf + 10), 1);
	zassert_mem_equal(rx_buf + 12, &arp_request[6], 6);
	zassert_equal(rx_buf[12 + 12], 0x08);
	zassert_equal(rx_buf[12 + 13], 0x06);
	zassert_equal(rx_buf[12 + 21], 2);
}

ZTEST(virtio_rproc, test_net_arp)
{
	struct virtq_dev rx, tx;

	net_attach(&rx, &tx);
	ring_post(&rx, 0, rx_buf, 1536, VIRTQ_DESC_F_WRITE, 0);
	ring_avail(&rx, 0);

	net_send_arp(&tx);
	zassert_true(SETTLE(tx.used->idx == 1));
	zassert_true(SETTLE(rx.used->idx == 1));
	zassert_equal(rx.used->ring[0].len, 12 + 42);
	net_check_reply();

	/* no receive buffer left: the next frame is dropped */
	ring_avail(&tx, 0);
	kick();
	zassert_true(SETTLE(tx.used->idx == 2));
	k_sleep(K_MSEC(50));
	zassert_equal(rx.used->idx, 1);
}

ZTEST(virtio_rproc, test_net_bad_chains)
{
	struct virtq_dev rx, tx;

	net_attach(&rx, &tx);

	/* transmit chains returned unused: outside the pool, device writable, 9 segments */
	ring_post(&tx, 0, (void *)SHM, 12, VIRTQ_DESC_F_NEXT, 1);
	ring_post(&tx, 1, tx_buf + 12, sizeof(arp_request), 0, 0);
	ring_avail(&tx, 0);
	ring_post(&tx, 2, tx_buf, 12 + sizeof(arp_request), VIRTQ_DESC_F_WRITE, 0);
	ring_avail(&tx, 2);
	for (uint16_t i = 0; i < 9; i++) {
		ring_post(&tx, 3 + i, tx_buf + i * 6, i < 8 ? 6 : 6 + sizeof(arp_request) - 36,
			  i < 8 ? VIRTQ_DESC_F_NEXT : 0, 4 + i);
	}
	ring_avail(&tx, 3);
	kick();
	zassert_true(SETTLE(tx.used->idx == 3));
	zassert_equal(tx.used->ring[2].len, 0);

	/* a device readable receive buffer is returned empty */
	ring_post(&rx, 0, rx_buf, 1536, 0, 0);
	ring_avail(&rx, 0);
	net_send_arp(&tx);
	zassert_true(SETTLE(rx.used->idx == 1));
	zassert_equal(rx.used->ring[0].len, 0);

	/* the device still works */
	memset(rx_buf, 0, 64);
	ring_post(&rx, 1, rx_buf, 1536, VIRTQ_DESC_F_WRITE, 0);
	ring_avail(&rx, 1);
	net_send_arp(&tx);
	zassert_true(SETTLE(rx.used->idx == 2));
	zassert_equal(rx.used->ring[1].len, 12 + 42);
	net_check_reply();

	/* a frame of the driver over two receive segments */
	memset(rx_buf, 0, 64);
	ring_post(&rx, 2, rx_buf, 20, VIRTQ_DESC_F_WRITE | VIRTQ_DESC_F_NEXT, 3);
	ring_post(&rx, 3, rx_buf + 20, 1516, VIRTQ_DESC_F_WRITE, 0);
	ring_avail(&rx, 2);
	net_send_arp(&tx);
	zassert_true(SETTLE(rx.used->idx == 3));
	zassert_equal(rx.used->ring[2].len, 12 + 42);
	net_check_reply();
}

ZTEST_SUITE(virtio_rproc, NULL, snapshot, NULL, NULL, NULL);
