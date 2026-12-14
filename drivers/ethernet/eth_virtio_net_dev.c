/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Device role virtio network device, registered as a Zephyr Ethernet
 * interface. Queue 0 (receiveq of the driver) carries frames to the driver,
 * queue 1 (transmitq of the driver) frames from the driver.
 *
 * To the driver: a frame sent by the interface takes one writable chain
 * and is copied into it behind a zeroed 12-byte header (num_buffers = 1).
 * Without an available chain the frame is dropped. The device does not ask
 * for notifications on this queue.
 *
 * From the driver: every frame is copied into a net_pkt, allocated before
 * the chain is taken; without one the chain stays in the ring and the queue
 * is served again after VNET_RETRY_MS. Notifications are off while the queue
 * is drained.
 *
 * Every buffer must lie in the pool of the vdev. A chain that breaks this
 * rule, has more than VNET_MAX_SEGS segments, has a buffer of the wrong
 * direction or uses indirect descriptors is returned unused and counted. A
 * malformed ring stops the device until the driver resets it. Right before a
 * chain is returned, the driver status and the used index are checked again
 * with interrupts locked, so a chain is not returned into rings the driver
 * has just reset.
 *
 * The mutex serializes the send path, which owns queue 0, with attach and
 * detach. Queue 1 is served by the transport thread only, which also runs
 * the IP input of the received frames when CONFIG_NET_TC_RX_COUNT is 0.
 *
 * The 12-byte header is the one of VIRTIO_F_VERSION_1; without that feature
 * the device stays down.
 */

#define DT_DRV_COMPAT virtio_net_device

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtio_config.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(eth_virtio_net_dev, CONFIG_ETHERNET_LOG_LEVEL);

#define VIRTIO_ID_NET    1
#define VIRTIO_NET_F_MAC 5
#define VNET_Q_TO_DRIVER   0
#define VNET_Q_FROM_DRIVER 1
#define VNET_ETH_HLEN      14
/* most segments with data in one chain; Linux without SG uses 1 or 2 */
#define VNET_MAX_SEGS      8
/* retry period while a frame from the driver waits for a net_pkt */
#define VNET_RETRY_MS      1

/* header in front of every frame, virtio 1.x layout */
struct vnet_hdr {
	uint8_t flags;
	uint8_t gso_type;
	uint16_t hdr_len;
	uint16_t gso_size;
	uint16_t csum_start;
	uint16_t csum_offset;
	uint16_t num_buffers;
} __packed;

#define VNET_HDR_LEN sizeof(struct vnet_hdr)

/* config space; status is present, VIRTIO_NET_F_STATUS is not offered */
struct vnet_config_space {
	uint8_t mac[6];
	uint16_t status;
} __packed;

struct vnet_seg {
	uint8_t *p;
	uint32_t len;
};

struct vnet_chain {
	uint16_t head;
	uint16_t nseg;
	size_t total;
	struct vnet_seg seg[VNET_MAX_SEGS];
};

/* rx: frames from the driver, tx: frames to the driver */
struct vnet_stats {
	uint32_t rx_frames;
	uint64_t rx_bytes;
	uint32_t rx_short;
	uint32_t rx_long;
	uint32_t rx_stack_drops;
	uint32_t rx_bad_chains;
	uint32_t tx_frames;
	uint64_t tx_bytes;
	uint32_t tx_no_buffer;
	uint32_t tx_bad_buffer;
	uint32_t tx_not_ready;
};

struct vnet_config {
	const struct device *vdev;
	struct net_eth_mac_config mac_cfg;
	struct virtio_dev_desc desc;
};

struct vnet_data {
	struct net_if *iface;
	struct k_mutex lock;
	/* keeps the last check and the return of a chain together */
	struct k_spinlock used_lock;
	uint8_t mac[NET_ETH_ADDR_LEN];
	/* attached; changed with the lock held */
	bool ready;
	/* set on a malformed ring, cleared on attach */
	bool stopped;
	struct vnet_stats stats;
#ifdef CONFIG_NET_STATISTICS_ETHERNET
	struct net_stats_eth eth_stats;
#endif
};

static const struct virtio_dev_queue vnet_queues[] = {
	{.size = 128},
	{.size = 128},
};

/* largest Ethernet frame without FCS the interface MTU allows */
static size_t vnet_frame_max(struct vnet_data *data)
{
	return net_if_get_mtu(data->iface) + VNET_ETH_HLEN;
}

static void vnet_stop(const struct device *vdev, struct vnet_data *data, const char *queue)
{
	if (!data->stopped) {
		LOG_ERR("%s queue malformed, device stopped until the driver resets it", queue);
	}
	data->stopped = true;
	virtio_dev_wake(vdev);
}

/* End the access to the buffers of a chain whose first written bytes were written */
static void vnet_chain_release(const struct device *vdev, const struct vnet_chain *ch,
			       size_t written)
{
	for (uint16_t s = 0; s < ch->nseg; s++) {
		size_t n = MIN(ch->seg[s].len, written);

		virtio_dev_buf_release(vdev, ch->seg[s].p, n);
		written -= n;
	}
}

/*
 * Take the next available chain of vq into ch. Returns 0 for a valid chain,
 * -EAGAIN if the queue is empty, -EBADMSG for a chain that has to be
 * returned unused (ch->head is valid), -EIO if the ring is malformed.
 */
static int vnet_pop_chain(const struct device *vdev, struct virtq_dev *vq, bool writable,
			  struct vnet_chain *ch)
{
	struct virtq_dev_seg segs[VNET_MAX_SEGS];
	int n = virtq_dev_get_chain(vq, &ch->head, segs, VNET_MAX_SEGS);

	ch->nseg = 0;
	ch->total = 0;
	for (int i = 0; i < n; i++) {
		uint8_t *p = NULL;

		if (segs[i].is_write == writable) {
			p = virtio_dev_buf_prepare(vdev, segs[i].addr, segs[i].len, writable);
		}
		if (p == NULL) {
			vnet_chain_release(vdev, ch, 0);
			ch->nseg = 0;
			return -EBADMSG;
		}
		ch->seg[i].p = p;
		ch->seg[i].len = segs[i].len;
		ch->nseg++;
		ch->total += segs[i].len;
	}

	return n < 0 ? n : 0;
}

/*
 * net_pkt_rx_alloc_with_buffer() logs an error whenever the buffer pool is
 * empty, which is the normal flow control here: take the buffers silently.
 */
static struct net_pkt *vnet_pkt_alloc(struct net_if *iface, size_t len)
{
	struct net_pkt *pkt = net_pkt_rx_alloc_on_iface(iface, K_NO_WAIT);

	while (pkt != NULL && net_pkt_available_buffer(pkt) < len) {
		size_t n = len - net_pkt_available_buffer(pkt);
		struct net_buf *buf = net_pkt_get_frag(
			pkt, COND_CODE_1(CONFIG_NET_BUF_FIXED_DATA_SIZE,
					 (MIN(n, CONFIG_NET_BUF_DATA_SIZE)), (n)), K_NO_WAIT);

		if (buf == NULL) {
			net_pkt_unref(pkt);
			return NULL;
		}
		net_pkt_append_buffer(pkt, buf);
	}

	return pkt;
}

/* Write len bytes into the chain, starting off bytes into it */
static void vnet_chain_write(const struct vnet_chain *ch, size_t off, const uint8_t *src,
			     size_t len)
{
	for (uint16_t s = 0; s < ch->nseg && len != 0U; s++) {
		const struct vnet_seg *sg = &ch->seg[s];
		size_t n;

		if (off >= sg->len) {
			off -= sg->len;
			continue;
		}
		n = MIN(sg->len - off, len);
		memcpy(sg->p + off, src, n);
		src += n;
		len -= n;
		off = 0;
	}
}

/* Append len bytes of the chain, starting off bytes into it, to pkt */
static int vnet_chain_to_pkt(const struct vnet_chain *ch, size_t off, struct net_pkt *pkt,
			     size_t len)
{
	for (uint16_t s = 0; s < ch->nseg && len != 0U; s++) {
		const struct vnet_seg *sg = &ch->seg[s];
		size_t n;

		if (off >= sg->len) {
			off -= sg->len;
			continue;
		}
		n = MIN(sg->len - off, len);
		if (net_pkt_write(pkt, sg->p + off, n) != 0) {
			return -ENOBUFS;
		}
		len -= n;
		off = 0;
	}

	return 0;
}

/*
 * Return a chain unless the driver reset the device or the rings meanwhile;
 * the spinlock keeps the check and the update of the used ring close.
 */
static bool vnet_add_used(const struct device *vdev, struct vnet_data *data, struct virtq_dev *vq,
			  uint16_t queue_idx, uint16_t head, uint32_t len)
{
	k_spinlock_key_t key = k_spin_lock(&data->used_lock);
	bool attached = virtio_dev_is_attached(vdev, queue_idx);

	if (attached) {
		(void)virtq_dev_add_used(vq, head, len);
	}
	k_spin_unlock(&data->used_lock, key);

	return attached;
}

/* Frames from the driver, called from the transport thread */
static int vnet_kicked(const struct device *vdev, void *user_data)
{
	const struct device *dev = user_data;
	struct vnet_data *data = dev->data;
	struct virtq_dev *vq = virtio_dev_get_virtqueue(vdev, VNET_Q_FROM_DRIVER);
	size_t frame_max = vnet_frame_max(data);
	bool consumed = false;
	bool pending = false;
	struct vnet_chain ch;
	int ret;

	if (data->stopped) {
		return -EIO;
	}
	if (!data->ready) {
		return 0;
	}

	/* no notifications from the driver while the queue is drained */
	(void)virtq_dev_set_notify(vq, false);

	for (;;) {
		struct net_pkt *pkt = NULL;
		size_t len;

		ret = vnet_pop_chain(vdev, vq, false, &ch);
		if (ret == -EAGAIN) {
			/* the driver may have added a chain before it saw the flag */
			if (!virtq_dev_set_notify(vq, true)) {
				break;
			}
			(void)virtq_dev_set_notify(vq, false);
			continue;
		}
		if (ret == -EIO) {
			vnet_stop(vdev, data, "transmitq");
			break;
		}

		if (ret == -EBADMSG) {
			data->stats.rx_bad_chains++;
		} else if (ch.total < VNET_HDR_LEN + VNET_ETH_HLEN) {
			data->stats.rx_short++;
		} else if (ch.total - VNET_HDR_LEN > frame_max) {
			data->stats.rx_long++;
		} else {
			len = ch.total - VNET_HDR_LEN;
			pkt = vnet_pkt_alloc(data->iface, len);
			if (pkt == NULL) {
				/* leave the frame in the ring, notifications off */
				vnet_chain_release(vdev, &ch, 0);
				virtq_dev_unget_avail(vq);
				pending = true;
				break;
			}
			if (vnet_chain_to_pkt(&ch, VNET_HDR_LEN, pkt, len) != 0) {
				net_pkt_unref(pkt);
				pkt = NULL;
				data->stats.rx_stack_drops++;
			} else {
				data->stats.rx_frames++;
				data->stats.rx_bytes += len;
			}
		}

		vnet_chain_release(vdev, &ch, 0);
		if (!vnet_add_used(vdev, data, vq, VNET_Q_FROM_DRIVER, ch.head, 0)) {
			if (pkt != NULL) {
				net_pkt_unref(pkt);
			}
			break;
		}
		consumed = true;

		if (pkt != NULL && net_recv_data(data->iface, pkt) < 0) {
			net_pkt_unref(pkt);
			data->stats.rx_stack_drops++;
		}
	}

	/* one notification for the whole batch */
	if (consumed && !data->stopped) {
		(void)virtio_dev_notify(vdev, VNET_Q_FROM_DRIVER);
	}

	return data->stopped ? -EIO : (pending ? VNET_RETRY_MS : 0);
}

/* Pass one frame to the driver; called with the lock held */
static int vnet_to_driver(const struct device *dev, struct net_pkt *pkt)
{
	const struct vnet_config *cfg = dev->config;
	struct vnet_data *data = dev->data;
	struct virtq_dev *vq = virtio_dev_get_virtqueue(cfg->vdev, VNET_Q_TO_DRIVER);
	struct vnet_hdr hdr = {
		.num_buffers = sys_cpu_to_le16(1),
	};
	size_t len = net_pkt_get_len(pkt);
	size_t used = 0;
	struct vnet_chain ch;
	struct net_buf *frag;
	int ret;

	if (len < VNET_ETH_HLEN || len > vnet_frame_max(data)) {
		return -EMSGSIZE;
	}

	ret = vnet_pop_chain(cfg->vdev, vq, true, &ch);
	if (ret == -EAGAIN) {
		data->stats.tx_no_buffer++;
		return -ENOBUFS;
	}
	if (ret == -EIO) {
		vnet_stop(cfg->vdev, data, "receiveq");
		return -EIO;
	}

	if (ret == 0 && ch.total >= VNET_HDR_LEN + len) {
		/* header, then the fragments of the frame, straight into the chain */
		vnet_chain_write(&ch, 0, (const uint8_t *)&hdr, VNET_HDR_LEN);
		used = VNET_HDR_LEN;
		for (frag = pkt->buffer; frag != NULL; frag = frag->frags) {
			vnet_chain_write(&ch, used, frag->data, frag->len);
			used += frag->len;
		}
	} else {
		/* give the buffer back empty; the driver counts a length error */
		data->stats.tx_bad_buffer++;
		ret = -ENOBUFS;
	}

	vnet_chain_release(cfg->vdev, &ch, used);
	if (!vnet_add_used(cfg->vdev, data, vq, VNET_Q_TO_DRIVER, ch.head, used)) {
		return -ENETDOWN;
	}
	(void)virtio_dev_notify(cfg->vdev, VNET_Q_TO_DRIVER);
	if (ret == 0) {
		data->stats.tx_frames++;
		data->stats.tx_bytes += len;
	}

	return ret;
}

static int vnet_send(const struct device *dev, struct net_pkt *pkt)
{
	const struct vnet_config *cfg = dev->config;
	struct vnet_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	/* only the send path takes chains of the queue to the driver */
	if (!data->ready || data->stopped || !virtio_dev_is_attached(cfg->vdev, VNET_Q_TO_DRIVER)) {
		data->stats.tx_not_ready++;
		ret = -ENETDOWN;
	} else {
		ret = vnet_to_driver(dev, pkt);
	}
	(void)k_mutex_unlock(&data->lock);

	return ret;
}

/* Called by the transport with the lock held */
static void vnet_attached(const struct device *vdev, void *user_data)
{
	const struct device *dev = user_data;
	struct vnet_data *data = dev->data;

	data->stopped = false;
	if ((virtio_dev_read_driver_features(vdev) & BIT64(VIRTIO_F_VERSION_1)) == 0U) {
		LOG_ERR("driver without VIRTIO_F_VERSION_1, device stays down");
		return;
	}
	/* the device looks for receive buffers when it has a frame */
	(void)virtq_dev_set_notify(virtio_dev_get_virtqueue(vdev, VNET_Q_TO_DRIVER), false);
	data->ready = true;
	net_eth_carrier_on(data->iface);
	LOG_INF("driver attached");
}

/* Called by the transport with the lock held */
static void vnet_detached(const struct device *vdev, void *user_data)
{
	const struct device *dev = user_data;
	struct vnet_data *data = dev->data;

	ARG_UNUSED(vdev);

	data->ready = false;
	net_eth_carrier_off(data->iface);
}

static void vnet_iface_init(struct net_if *iface)
{
	struct vnet_data *data = net_if_get_device(iface)->data;

	data->iface = iface;
	net_if_set_link_addr(iface, data->mac, sizeof(data->mac), NET_LINK_ETHERNET);
	ethernet_init(iface);

	/* no carrier until the driver has set DRIVER_OK */
	net_if_carrier_off(iface);
}

static enum ethernet_hw_caps vnet_get_capabilities(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	/* a shared memory link has no line speed to report */
	return 0;
}

#ifdef CONFIG_NET_STATISTICS_ETHERNET
static struct net_stats_eth *vnet_get_stats(const struct device *dev, struct net_if *iface)
{
	struct vnet_data *data = dev->data;
	struct net_stats_eth *st = &data->eth_stats;
	struct vnet_stats s;

	ARG_UNUSED(iface);

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	s = data->stats;
	(void)k_mutex_unlock(&data->lock);

	st->pkts.rx = s.rx_frames;
	st->bytes.received = s.rx_bytes;
	st->error_details.rx_short_length_errors = s.rx_short;
	st->error_details.rx_long_length_errors = s.rx_long;
	st->errors.rx = s.rx_short + s.rx_long + s.rx_stack_drops + s.rx_bad_chains;
	st->pkts.tx = s.tx_frames;
	st->bytes.sent = s.tx_bytes;
	st->tx_dropped = s.tx_no_buffer + s.tx_bad_buffer + s.tx_not_ready;
	st->errors.tx = st->tx_dropped;

	return st;
}
#endif

static DEVICE_API(ethernet, vnet_api) = {
	.iface_api.init = vnet_iface_init,
	.get_capabilities = vnet_get_capabilities,
#ifdef CONFIG_NET_STATISTICS_ETHERNET
	.get_stats = vnet_get_stats,
#endif
	.send = vnet_send,
};

static int vnet_init(const struct device *dev)
{
	const struct vnet_config *cfg = dev->config;
	struct vnet_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);

	ret = net_eth_mac_load(&cfg->mac_cfg, data->mac);
	if (ret != 0) {
		LOG_ERR("no MAC address configured: %d", ret);
		return ret;
	}

	return virtio_dev_describe(cfg->vdev, &cfg->desc);
}

#define VNET_DEFINE(n)                                                                             \
	static struct vnet_data vnet_data_##n;                                                     \
	static const struct vnet_config_space vnet_config_space_##n = {                            \
		.mac = DT_INST_PROP(n, driver_mac_address),                                        \
	};                                                                                         \
	static const struct vnet_config vnet_config_##n = {                                        \
		.vdev = DEVICE_DT_GET(DT_INST_PARENT(n)),                                          \
		.mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(n),                                     \
		.desc =                                                                            \
			{                                                                          \
				.device_id = VIRTIO_ID_NET,                                        \
				.features = BIT64(VIRTIO_NET_F_MAC),                               \
				.queues = vnet_queues,                                             \
				.num_queues = ARRAY_SIZE(vnet_queues),                             \
				.config = &vnet_config_space_##n,                                  \
				.config_len = sizeof(struct vnet_config_space),                    \
				.lock = &vnet_data_##n.lock,                                       \
				.attached = vnet_attached,                                         \
				.detached = vnet_detached,                                         \
				.kicked = vnet_kicked,                                             \
				.user_data = (void *)DEVICE_DT_INST_GET(n),                        \
			},                                                                         \
	};                                                                                         \
	ETH_NET_DEVICE_DT_INST_DEFINE(n, vnet_init, NULL, &vnet_data_##n, &vnet_config_##n,        \
				      CONFIG_ETH_INIT_PRIORITY, &vnet_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(VNET_DEFINE)
