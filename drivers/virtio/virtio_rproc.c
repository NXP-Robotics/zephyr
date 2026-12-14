/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Device role virtio transport for a remoteproc host (e.g. Linux imx_rproc):
 * the devices are described in a resource table in shared memory, the host
 * places the vrings and writes their addresses, notify ids and the device
 * status into the table, and both sides notify through a mailbox.
 *
 * The host writes the status without notifying, so one thread per vdev
 * polls it. Addresses written by the host are used unchanged as local
 * addresses (identity mapping) and checked against the shared window.
 *
 * The table holds 32 feature bits only, so VIRTIO_F_VERSION_1 (bit 32) can
 * be neither offered nor accepted through it. The host treats every vdev
 * except rpmsg as a modern device, as Linux remoteproc does for devices
 * other than rpmsg: the transport reports VIRTIO_F_VERSION_1 as accepted.
 */

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtio_config.h>
#include <zephyr/drivers/virtio/virtio_rproc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(virtio_rproc, CONFIG_VIRTIO_RPROC_LOG_LEVEL);

/* Resource table format of the Linux remoteproc framework */
#define RSC_VDEV     3
#define RSC_ADDR_ANY 0xffffffffU

struct rsc_table_hdr {
	uint32_t ver;
	uint32_t num;
	uint32_t reserved[2];
	uint32_t offset[];
};

struct rsc_vring {
	uint32_t da;
	uint32_t align;
	uint32_t num;
	uint32_t notifyid;
	uint32_t reserved;
};

struct rsc_vdev {
	uint32_t type;
	uint32_t id;
	uint32_t notifyid;
	uint32_t dfeatures;
	uint32_t gfeatures;
	uint32_t config_len;
	uint8_t status;
	uint8_t num_of_vrings;
	uint8_t reserved[2];
	struct rsc_vring vring[];
};

enum vdev_state {
	/* rings may be stale: wait for a status without DRIVER_OK */
	VDEV_WAIT_RESET,
	/* reset seen: wait for DRIVER_OK */
	VDEV_RESET,
	/* attached */
	VDEV_UP,
};

struct bus_config {
	struct mbox_dt_spec tx;
	struct mbox_dt_spec rx;
	uintptr_t win_start;
	size_t win_size;
	uint8_t *table;
	size_t table_size;
	const struct device *const *vdevs;
	uint8_t num_vdevs;
	/* notify-id-shift, -1 without it */
	int8_t notify_shift;
};

struct vdev_config {
	const struct bus_config *bus;
	uintptr_t pool_start;
	size_t pool_size;
	k_thread_stack_t *stack;
	/* vring-align values, the last one repeats; none: default */
	const uint32_t *align;
	uint8_t num_align;
	int prio;
	uint8_t index;
};

struct vdev_data {
	const struct virtio_dev_desc *desc;
	bool raw;
	struct rsc_vdev *rsc;
	enum vdev_state state;
	struct virtq_dev vq[CONFIG_VIRTIO_RPROC_MAX_QUEUES];
	void *ring[CONFIG_VIRTIO_RPROC_MAX_QUEUES];
	uint32_t notifyid[CONFIG_VIRTIO_RPROC_MAX_QUEUES];
	struct k_sem sem;
	struct k_thread thread;
};

/* Offset of the used ring in the legacy layout, see virtq_dev_init_ring() */
static size_t used_offset(uint16_t num, uint32_t align)
{
	return ROUND_UP(16U * num + 2U * (num + 3U), align);
}

static size_t vring_size(uint16_t num, uint32_t align)
{
	return used_offset(num, align) + 8U * num + 6U;
}

static bool in_range(uintptr_t start, size_t size, uint64_t addr, uint64_t len)
{
	return addr >= start && addr - start <= size && len <= size - (addr - start);
}

static void shm_invalidate(void *addr, size_t len)
{
	if (IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE)) {
		(void)sys_cache_data_invd_range(addr, len);
	}
}

static void shm_flush(void *addr, size_t len)
{
	if (IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE)) {
		(void)sys_cache_data_flush_range(addr, len);
	}
}

/* Cache line size the rings are laid out for, 0 without cache maintenance */
static size_t shm_line_size(void)
{
	return IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE)
		       ? sys_cache_data_line_size_get()
		       : 0U;
}

/* Alignment of the used ring of a vring, from the devicetree */
static uint32_t vdev_align(const struct vdev_config *cfg, uint16_t queue_idx)
{
	if (cfg->num_align == 0U) {
		return MAX(shm_line_size(), 16U);
	}

	return cfg->align[MIN(queue_idx, cfg->num_align - 1U)];
}

static int describe(const struct device *dev, const struct virtio_dev_desc *desc, bool raw)
{
	const struct vdev_config *cfg = dev->config;
	struct vdev_data *data = dev->data;
	/* the used ring, which the device writes, must not share a cache line */
	size_t line = MAX(shm_line_size(), 1U);

	if (IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE) && shm_line_size() == 0U) {
		LOG_ERR("data cache line size unknown: set CONFIG_DCACHE_LINE_SIZE");
		return -ENOTSUP;
	}
	/* no EVENT_IDX or INDIRECT_DESC; the table holds 32 feature bits */
	if (desc->kicked == NULL || desc->num_queues > CONFIG_VIRTIO_RPROC_MAX_QUEUES ||
	    (desc->features & (BIT64(VIRTIO_RING_F_EVENT_IDX) | BIT64(VIRTIO_RING_F_INDIRECT_DESC) |
			       GENMASK64(63, 32))) != 0U ||
	    (desc->config_len != 0U && desc->config == NULL)) {
		return -EINVAL;
	}
	/* a function driver needs buffers, so the vdev needs a memory-region */
	if (!raw && cfg->pool_size == 0U) {
		LOG_ERR("vdev%u: no memory-region", cfg->index);
		return -EINVAL;
	}
	for (uint16_t i = 0; i < desc->num_queues; i++) {
		uint16_t num = desc->queues[i].size;
		uint32_t align = vdev_align(cfg, i);

		if (num == 0U || num > 32768U || !IS_POWER_OF_TWO(num) || align < 4U ||
		    !IS_POWER_OF_TWO(align) || used_offset(num, align) % line != 0U) {
			LOG_ERR("vdev%u: invalid queue %u (size %u, align %u)", cfg->index, i, num,
				align);
			return -EINVAL;
		}
	}
	if (data->rsc != NULL) {
		return -EBUSY;
	}
	if (data->desc != NULL) {
		return -EALREADY;
	}

	data->desc = desc;
	data->raw = raw;

	return 0;
}

static int vdev_describe(const struct device *dev, const struct virtio_dev_desc *desc)
{
	return describe(dev, desc, false);
}

int virtio_rproc_describe_raw(const struct device *dev, const struct virtio_dev_desc *desc)
{
	return describe(dev, desc, true);
}

static struct virtq_dev *vdev_get_virtqueue(const struct device *dev, uint16_t queue_idx)
{
	struct vdev_data *data = dev->data;

	if (data->raw || data->state != VDEV_UP || queue_idx >= data->desc->num_queues) {
		return NULL;
	}

	return &data->vq[queue_idx];
}

static uint64_t vdev_read_driver_features(const struct device *dev)
{
	struct vdev_data *data = dev->data;

	if (data->rsc == NULL) {
		return 0;
	}
	shm_invalidate(&data->rsc->gfeatures, sizeof(uint32_t));

	/* of the bits the driver reports, only offered ones count */
	return (*(volatile uint32_t *)&data->rsc->gfeatures & data->desc->features) |
	       (data->raw ? 0U : BIT64(VIRTIO_F_VERSION_1));
}

/* The driver has set DRIVER_OK and not FAILED */
static bool vdev_driver_ok(struct vdev_data *data)
{
	uint8_t status;

	shm_invalidate(&data->rsc->status, sizeof(uint8_t));
	status = *(volatile uint8_t *)&data->rsc->status;

	return (status & BIT(DEVICE_STATUS_DRIVER_OK)) != 0U &&
	       (status & BIT(DEVICE_STATUS_FAILED)) == 0U;
}

static bool vdev_is_attached(const struct device *dev, uint16_t queue_idx)
{
	struct vdev_data *data = dev->data;

	if (data->state == VDEV_UP && !data->raw && queue_idx < data->desc->num_queues &&
	    vdev_driver_ok(data) && !virtq_dev_used_idx_changed(&data->vq[queue_idx])) {
		return true;
	}
	/* the thread detaches */
	k_sem_give(&data->sem);

	return false;
}

static void *vdev_buf_prepare(const struct device *dev, uint64_t addr, uint32_t len, bool is_write)
{
	const struct vdev_config *cfg = dev->config;

	if (!in_range(cfg->pool_start, cfg->pool_size, addr, len)) {
		return NULL;
	}
	if (!is_write) {
		shm_invalidate((void *)(uintptr_t)addr, len);
	}

	return (void *)(uintptr_t)addr;
}

static void vdev_buf_release(const struct device *dev, void *buf, uint32_t written)
{
	ARG_UNUSED(dev);

	shm_flush(buf, written);
}

int virtio_rproc_notify_id(const struct device *dev, uint32_t notifyid)
{
	const struct vdev_config *cfg = dev->config;
	struct mbox_msg msg = {
		.data = &notifyid,
		.size = sizeof(notifyid),
	};
	int ret;

	ret = mbox_send_dt(&cfg->bus->tx, &msg);

	/*
	 * A previous notification still unread: the driver reads it after the
	 * rings were updated and then checks every virtqueue
	 */
	return ret == -EBUSY ? 0 : ret;
}

static int vdev_notify(const struct device *dev, uint16_t queue_idx)
{
	struct vdev_data *data = dev->data;

	if (data->raw || data->state != VDEV_UP || queue_idx >= data->desc->num_queues) {
		return -ENODEV;
	}
	if (!virtq_dev_notification_needed(&data->vq[queue_idx])) {
		return 0;
	}

	return virtio_rproc_notify_id(dev, data->notifyid[queue_idx]);
}

static void vdev_wake(const struct device *dev)
{
	struct vdev_data *data = dev->data;

	k_sem_give(&data->sem);
}

void *virtio_rproc_get_vring(const struct device *dev, uint16_t queue_idx, uint32_t *notifyid,
			     uint32_t *align)
{
	struct vdev_data *data = dev->data;

	if (data->state != VDEV_UP || queue_idx >= data->desc->num_queues) {
		return NULL;
	}
	*notifyid = data->notifyid[queue_idx];
	*align = vdev_align(dev->config, queue_idx);

	return data->ring[queue_idx];
}

static DEVICE_API(virtio_dev, vdev_api) = {
	.describe = vdev_describe,
	.get_virtqueue = vdev_get_virtqueue,
	.read_driver_features = vdev_read_driver_features,
	.is_attached = vdev_is_attached,
	.buf_prepare = vdev_buf_prepare,
	/* nothing to do with the shared memory mapped non-cacheable */
	.buf_release = IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE) ? vdev_buf_release : NULL,
	.notify = vdev_notify,
	.wake = vdev_wake,
};

/*
 * Read the vrings the driver placed and accept them only on fresh rings. On
 * stale rings the used index found there is kept, so a later change of it
 * shows that the driver reset the rings.
 */
static int vdev_attach(const struct device *dev)
{
	const struct vdev_config *cfg = dev->config;
	struct vdev_data *data = dev->data;
	const struct virtio_dev_desc *desc = data->desc;
	bool stale = false;

	memset(data->vq, 0, sizeof(data->vq));
	for (uint16_t i = 0; i < desc->num_queues; i++) {
		volatile struct rsc_vring *vr = &data->rsc->vring[i];
		size_t size = vring_size(desc->queues[i].size, vdev_align(cfg, i));
		uintptr_t da;

		shm_invalidate((void *)vr, sizeof(*vr));
		da = vr->da;
		data->notifyid[i] = vr->notifyid;

		if (!in_range(cfg->bus->win_start, cfg->bus->win_size, da, size) ||
		    da % MAX(shm_line_size(), 16U) != 0U) {
			LOG_ERR("vdev%u: vring%u at 0x%lx is outside the shared memory", cfg->index,
				i, (unsigned long)da);
			return -EINVAL;
		}
		data->ring[i] = (void *)da;
	}

	for (uint16_t i = 0; !data->raw && i < desc->num_queues; i++) {
		struct virtq_dev *vq = &data->vq[i];
		size_t size = vring_size(desc->queues[i].size, vdev_align(cfg, i));

		/* drop stale cache lines of the rings the driver zeroed */
		shm_invalidate(data->ring[i], size);
		(void)virtq_dev_init_ring(vq, data->ring[i], desc->queues[i].size,
					  vdev_align(cfg, i));
		if (IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE)) {
			vq->invalidate = shm_invalidate;
			vq->flush = shm_flush;
		}
		if (virtq_dev_used_idx_changed(vq)) {
			vq->used_idx = sys_le16_to_cpu(*(volatile uint16_t *)&vq->used->idx);
			stale = true;
		}
	}
	if (stale) {
		LOG_WRN("vdev%u: stale rings, waiting for a driver reset", cfg->index);
		return -ESTALE;
	}

	return 0;
}

/* Whether the driver reset the rings; vrings without a virtq_dev do not count */
static bool vdev_rings_changed(struct vdev_data *data)
{
	for (uint16_t i = 0; !data->raw && i < data->desc->num_queues; i++) {
		if (data->vq[i].num != 0U && virtq_dev_used_idx_changed(&data->vq[i])) {
			return true;
		}
	}

	return false;
}

static void vdev_detach(const struct device *dev, enum vdev_state state, const char *reason)
{
	struct vdev_data *data = dev->data;

	LOG_INF("vdev%u: %s", ((const struct vdev_config *)dev->config)->index, reason);
	data->state = state;
	if (data->desc->detached != NULL) {
		data->desc->detached(dev, data->desc->user_data);
	}
}

/* Follow the status the driver writes without notifying */
static void vdev_poll(const struct device *dev)
{
	struct vdev_data *data = dev->data;
	bool driver_ok = vdev_driver_ok(data);

	switch (data->state) {
	case VDEV_WAIT_RESET:
		/* a fast rebind clears the status for less than a poll period */
		if (!driver_ok || vdev_rings_changed(data)) {
			data->state = VDEV_RESET;
		}
		break;
	case VDEV_RESET:
		if (driver_ok) {
			if (vdev_attach(dev) != 0) {
				data->state = VDEV_WAIT_RESET;
				break;
			}
			data->state = VDEV_UP;
			if (data->desc->attached != NULL) {
				data->desc->attached(dev, data->desc->user_data);
			}
		}
		break;
	case VDEV_UP:
		if (!driver_ok) {
			vdev_detach(dev, VDEV_RESET, "driver reset");
		} else if (vdev_rings_changed(data)) {
			vdev_detach(dev, VDEV_RESET, "rings reinitialized by the driver");
		}
		break;
	}
}

static void vdev_lock(const struct virtio_dev_desc *desc)
{
	if (desc->lock != NULL) {
		(void)k_mutex_lock(desc->lock, K_FOREVER);
	}
}

static void vdev_unlock(const struct virtio_dev_desc *desc)
{
	if (desc->lock != NULL) {
		(void)k_mutex_unlock(desc->lock);
	}
}

static void vdev_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	struct vdev_data *data = dev->data;
	const struct virtio_dev_desc *desc = data->desc;
	int delay = 0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		enum vdev_state state;

		(void)k_sem_take(&data->sem,
				 K_MSEC(delay > 0 ? delay : CONFIG_VIRTIO_RPROC_POLL_PERIOD_MS));

		vdev_lock(desc);
		do {
			state = data->state;
			vdev_poll(dev);
		} while (data->state != state);
		vdev_unlock(desc);

		/* only this thread changes the state */
		delay = data->state == VDEV_UP ? desc->kicked(dev, desc->user_data) : 0;
		if (delay < 0) {
			vdev_lock(desc);
			/* rings the driver reset look malformed: the next poll detaches */
			if (vdev_driver_ok(data) && !vdev_rings_changed(data)) {
				vdev_detach(dev, VDEV_WAIT_RESET,
					    "malformed ring, waiting for a driver reset");
			} else {
				k_sem_give(&data->sem);
			}
			vdev_unlock(desc);
		}
	}
}

static void mbox_callback(const struct device *mbox, mbox_channel_id_t channel, void *user_data,
			  struct mbox_msg *msg)
{
	const struct bus_config *bus = user_data;
	uint32_t id = UINT32_MAX;
	bool woken = false;

	ARG_UNUSED(mbox);
	ARG_UNUSED(channel);

	if (bus->notify_shift >= 0 && msg != NULL && msg->size == sizeof(id)) {
		memcpy(&id, msg->data, sizeof(id));
		id >>= bus->notify_shift;
	}

	/* wake the attached vdev the notify id names; UINT32_MAX names none */
	for (uint8_t i = 0; id != UINT32_MAX && i < bus->num_vdevs; i++) {
		struct vdev_data *data = bus->vdevs[i]->data;

		for (uint16_t q = 0; data->state == VDEV_UP && q < data->desc->num_queues; q++) {
			if (data->notifyid[q] == id) {
				k_sem_give(&data->sem);
				woken = true;
				break;
			}
		}
	}

	/* no id, or one of no attached vdev: wake all, each checks its rings */
	for (uint8_t i = 0; !woken && i < bus->num_vdevs; i++) {
		vdev_wake(bus->vdevs[i]);
	}
}

static int no_kick(const struct device *dev, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	return 0;
}

/* Keeps the index of the vdevs after a vdev without function driver */
static const struct virtio_dev_desc no_desc = {
	.kicked = no_kick,
};

/* Build the resource table from the descriptions and start serving it */
static int bus_publish(const struct bus_config *bus)
{
	struct rsc_table_hdr *hdr = (struct rsc_table_hdr *)bus->table;
	size_t off = sizeof(*hdr) + bus->num_vdevs * sizeof(hdr->offset[0]);
	uint32_t notifyid = 0;
	int ret;

	/* no half written table of an earlier boot for the host */
	hdr->num = 0;
	shm_flush(&hdr->num, sizeof(hdr->num));

	if (!mbox_is_ready_dt(&bus->tx) || !mbox_is_ready_dt(&bus->rx)) {
		LOG_ERR("mailbox not ready");
		return -ENODEV;
	}

	for (uint8_t i = 0; i < bus->num_vdevs; i++) {
		const struct device *dev = bus->vdevs[i];
		const struct vdev_config *cfg = dev->config;
		struct vdev_data *data = dev->data;
		const struct virtio_dev_desc *desc;
		struct rsc_vdev *rsc;
		size_t size;

		if (data->desc == NULL) {
			LOG_WRN("vdev%u has no function driver: published without vrings", i);
			data->desc = &no_desc;
			data->raw = true;
		}
		desc = data->desc;
		size = sizeof(*rsc) + desc->num_queues * sizeof(rsc->vring[0]) +
		       ROUND_UP(desc->config_len, 4);
		if (size > bus->table_size - off) {
			LOG_ERR("resource table does not fit");
			return -ENOSPC;
		}

		hdr->offset[i] = off;
		rsc = (struct rsc_vdev *)(bus->table + off);
		*rsc = (struct rsc_vdev){
			.type = RSC_VDEV,
			.id = desc->device_id,
			.notifyid = i,
			.dfeatures = (uint32_t)desc->features,
			.config_len = desc->config_len,
			.num_of_vrings = desc->num_queues,
		};
		for (uint16_t q = 0; q < desc->num_queues; q++) {
			/* the driver assigns da and notifyid */
			rsc->vring[q] = (struct rsc_vring){
				.da = RSC_ADDR_ANY,
				.align = vdev_align(cfg, q),
				.num = desc->queues[q].size,
				.notifyid = notifyid++,
			};
		}
		memset(&rsc->vring[desc->num_queues], 0, ROUND_UP(desc->config_len, 4));
		if (desc->config_len != 0U) {
			memcpy(&rsc->vring[desc->num_queues], desc->config, desc->config_len);
		}
		data->rsc = rsc;
		/* rings of an earlier driver may still be there */
		data->state = VDEV_RESET;
		off += size;
	}
	*hdr = (struct rsc_table_hdr){
		.ver = 1,
		.num = bus->num_vdevs,
	};
	shm_flush(bus->table, off);

	ret = mbox_register_callback_dt(&bus->rx, mbox_callback, (void *)bus);
	if (ret == 0) {
		ret = mbox_set_enabled_dt(&bus->rx, true);
	}
	if (ret != 0) {
		LOG_ERR("mailbox setup failed: %d", ret);
		return ret;
	}

	for (uint8_t i = 0; i < bus->num_vdevs; i++) {
		const struct device *dev = bus->vdevs[i];
		const struct vdev_config *cfg = dev->config;
		struct vdev_data *data = dev->data;
		k_tid_t tid;

		tid = k_thread_create(&data->thread, cfg->stack, CONFIG_VIRTIO_RPROC_STACK_SIZE,
				      vdev_thread, (void *)dev, NULL, NULL, cfg->prio, 0,
				      K_NO_WAIT);
		k_thread_name_set(tid, dev->name);
	}

	return 0;
}

#define BUS_CONFIG(node)  _CONCAT(virtio_rproc_bus_, node)
#define BUS_VDEVS(node)   _CONCAT(virtio_rproc_vdevs_, node)
#define VDEV_ENTRY(child) [DT_REG_ADDR(child)] = DEVICE_DT_GET(child),

#define BUS_DEFINE(node)                                                                           \
	static const struct device *const BUS_VDEVS(node)[] = {                                    \
		DT_FOREACH_CHILD_STATUS_OKAY(node, VDEV_ENTRY)};                                   \
	BUILD_ASSERT(ARRAY_SIZE(BUS_VDEVS(node)) == DT_CHILD_NUM_STATUS_OKAY(node),                \
		     "vdev reg values must be 0, 1, 2, ... without holes");                        \
	BUILD_ASSERT(DT_REG_SIZE(DT_PHANDLE(node, resource_table)) >=                              \
			     4 * (4 + ARRAY_SIZE(BUS_VDEVS(node))),                                \
		     "resource table region too small");                                           \
	BUILD_ASSERT(DT_PROP_OR(node, notify_id_shift, 0) < 32, "notify-id-shift out of range");  \
	static const struct bus_config BUS_CONFIG(node) = {                                        \
		.tx = MBOX_DT_SPEC_GET(node, tx),                                                  \
		.rx = MBOX_DT_SPEC_GET(node, rx),                                                  \
		.win_start = DT_REG_ADDR(DT_PHANDLE(node, memory_region)),                         \
		.win_size = DT_REG_SIZE(DT_PHANDLE(node, memory_region)),                          \
		.table = (uint8_t *)DT_REG_ADDR(DT_PHANDLE(node, resource_table)),                 \
		.table_size = DT_REG_SIZE(DT_PHANDLE(node, resource_table)),                       \
		.vdevs = BUS_VDEVS(node),                                                          \
		.num_vdevs = ARRAY_SIZE(BUS_VDEVS(node)),                                          \
		.notify_shift = DT_PROP_OR(node, notify_id_shift, -1),                             \
	};

DT_FOREACH_STATUS_OKAY(zephyr_virtio_rproc, BUS_DEFINE)

#define DT_DRV_COMPAT zephyr_virtio_rproc_vdev

static int vdev_init(const struct device *dev)
{
	struct vdev_data *data = dev->data;

	k_sem_init(&data->sem, 1, 1);

	return 0;
}

/* Address or size of the buffer pool, none without memory-region */
#define VDEV_POOL(n, fn)                                                                           \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, memory_region),                                       \
		    (fn(DT_INST_PHANDLE(n, memory_region))), (0))

#define VDEV_DEFINE(n)                                                                             \
	BUILD_ASSERT(DT_INST_REG_ADDR(n) < 256, "vdev index out of range");                        \
	static const uint32_t vdev_align_##n[] = DT_INST_PROP_OR(n, vring_align, {0});             \
	static K_KERNEL_STACK_DEFINE(vdev_stack_##n, CONFIG_VIRTIO_RPROC_STACK_SIZE);              \
	static struct vdev_data vdev_data_##n;                                                     \
	static const struct vdev_config vdev_config_##n = {                                        \
		.bus = &BUS_CONFIG(DT_INST_PARENT(n)),                                             \
		.pool_start = VDEV_POOL(n, DT_REG_ADDR),                                           \
		.pool_size = VDEV_POOL(n, DT_REG_SIZE),                                            \
		.stack = vdev_stack_##n,                                                           \
		.align = vdev_align_##n,                                                           \
		.num_align = DT_INST_PROP_LEN_OR(n, vring_align, 0),                               \
		.prio = DT_INST_PROP_OR(n, zephyr_priority, 8),                                    \
		.index = DT_INST_REG_ADDR(n),                                                      \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, vdev_init, NULL, &vdev_data_##n, &vdev_config_##n, POST_KERNEL,   \
			      CONFIG_VIRTIO_RPROC_INIT_PRIORITY, &vdev_api);

DT_INST_FOREACH_STATUS_OKAY(VDEV_DEFINE)

#define BUS_REF(node) &BUS_CONFIG(node),

/* After every function driver described its device */
static int virtio_rproc_publish(void)
{
	static const struct bus_config *const buses[] = {
		DT_FOREACH_STATUS_OKAY(zephyr_virtio_rproc, BUS_REF)};

	for (size_t i = 0; i < ARRAY_SIZE(buses); i++) {
		int ret = bus_publish(buses[i]);

		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

SYS_INIT(virtio_rproc_publish, APPLICATION, CONFIG_VIRTIO_RPROC_PUBLISH_PRIORITY);
