/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The network device and the entropy test device are served by their
 * drivers. This file
 * serves rpmsg on vdev0 with OpenAMP: the client sample echo and, with
 * CONFIG_RPROC_DEVICE_RPMSGFS, a mount of /tmp of the host.
 */

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/dt-bindings/memory-attr/memory-attr-arm.h>
#include <zephyr/drivers/virtio/virtio_rproc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#ifdef CONFIG_RPROC_DEVICE_RPMSGFS
#include <zephyr/fs/fs.h>
#include <zephyr/fs/rpmsgfs.h>
#endif

#include <metal/device.h>
#include <metal/io.h>
#include <metal/sys.h>
#include <openamp/open_amp.h>
#include <openamp/remoteproc_virtio.h>

LOG_MODULE_REGISTER(rproc_device);

#if defined(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE) && !defined(CONFIG_OPENAMP_WITH_DCACHE)
#error "Shared memory is maintained as cached: enable CONFIG_OPENAMP_WITH_DCACHE"
#endif

#define VDEV0_NODE      DT_NODELABEL(vdev0)
#define BUS_NODE        DT_PARENT(VDEV0_NODE)
#define SHM_NODE        DT_PHANDLE(BUS_NODE, memory_region)
#define RPMSG_VRING_NUM 8

/* Without cache maintenance the shared memory must not be cached */
#define SHM_NOCACHE (DT_PROP_OR(SHM_NODE, zephyr_memory_attr, 0) & DT_MEM_ARM_MPU_RAM_NOCACHE)
BUILD_ASSERT(IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE) ||
		     !IS_ENABLED(CONFIG_DCACHE) || SHM_NOCACHE,
	     "map the shared memory non-cacheable or enable cache maintenance");

#define CLIENT_PRIORITY 8

static const struct device *const vdev0 = DEVICE_DT_GET(VDEV0_NODE);

/*
 * The vdev entry OpenAMP reads, a local copy the driver cannot change;
 * status 0 stops rpmsg. With CONFIG_OPENAMP_WITH_DCACHE OpenAMP
 * invalidates it, so it fills whole cache lines and is flushed after
 * every write.
 */
static struct __aligned(64) {
	struct fw_rsc_vdev vdev;
	struct fw_rsc_vdev_vring vring[2];
} rpmsg_rsc;
static metal_phys_addr_t rsc_phys;
static struct metal_io_region rsc_io;
static metal_phys_addr_t shm_phys = DT_REG_ADDR(SHM_NODE);
static struct metal_io_region shm_io;

static struct virtio_device *rpmsg_vdev;
static struct rpmsg_virtio_device rpmsg_rvdev;

/* rpmsg is started once and not restarted after a driver reset */
static enum {
	RPMSG_IDLE,
	RPMSG_RUNNING,
	RPMSG_STOPPED,
} rpmsg_state;

static K_KERNEL_STACK_DEFINE(client_stack, 1024);
static struct k_thread client_thread;
static K_SEM_DEFINE(client_sem, 0, 1);
static char client_msg[20];
static size_t client_msg_len;

#ifdef CONFIG_RPROC_DEVICE_RPMSGFS
/* given when rpmsg is ready */
static K_SEM_DEFINE(rpmsgfs_sem, 0, 1);
#endif

static int client_cb(struct rpmsg_endpoint *ept, void *data, size_t len, uint32_t src, void *priv)
{
	ARG_UNUSED(ept);
	ARG_UNUSED(src);
	ARG_UNUSED(priv);

	client_msg_len = MIN(len, sizeof(client_msg));
	memcpy(client_msg, data, client_msg_len);
	k_sem_give(&client_sem);

	return RPMSG_SUCCESS;
}

/* Answers the rpmsg-client-sample driver of Linux with its own messages */
static void client_run(void *p1, void *p2, void *p3)
{
	struct rpmsg_device *rpdev = p1;
	struct rpmsg_endpoint ept = {0};
	unsigned int count = 0;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ret = rpmsg_create_ept(&ept, rpdev, "rpmsg-client-sample", RPMSG_ADDR_ANY, RPMSG_ADDR_ANY,
			       client_cb, NULL);
	if (ret != 0) {
		LOG_ERR("rpmsg-client-sample endpoint: %d", ret);
		return;
	}

	while (CONFIG_RPROC_DEVICE_RPMSG_CLIENT_MSG_COUNT == 0 ||
	       count < CONFIG_RPROC_DEVICE_RPMSG_CLIENT_MSG_COUNT) {
		k_sem_take(&client_sem, K_FOREVER);
		count++;
		rpmsg_send(&ept, client_msg, client_msg_len);
	}
	rpmsg_destroy_ept(&ept);
	LOG_INF("rpmsg client sample responder ended");
}

static void rpmsg_ns_cb(struct rpmsg_device *rdev, const char *name, uint32_t src)
{
	ARG_UNUSED(rdev);
	ARG_UNUSED(src);

	LOG_ERR("unexpected name service announcement %s", name);
}

static int rpmsg_notify(void *priv, uint32_t id)
{
	ARG_UNUSED(priv);

	return virtio_rproc_notify_id(vdev0, id);
}

static void rpmsg_stop(void)
{
	/* OpenAMP sends only while the status has DRIVER_OK, and a sender
	 * waiting for a TX buffer stops at its next rpmsg_wait(); the invalidate
	 * of OpenAMP must not drop the store before the flush
	 */
	unsigned int key = irq_lock();

	rpmsg_rsc.vdev.status = 0;
	(void)sys_cache_data_flush_range(&rpmsg_rsc, sizeof(rpmsg_rsc));
	irq_unlock(key);
	rpmsg_state = RPMSG_STOPPED;
	LOG_ERR("driver reset, rpmsg stopped until restart");
}

/* Ends the wait for a TX buffer once rpmsg stopped; otherwise OpenAMP sleeps */
static int rpmsg_wait(struct rpmsg_device *rdev, uint32_t id)
{
	ARG_UNUSED(rdev);
	ARG_UNUSED(id);

	return rpmsg_state == RPMSG_RUNNING ? RPMSG_EOPNOTSUPP : RPMSG_ERR_DEV_STATE;
}

/* The driver set DRIVER_OK: start rpmsg on the vrings it placed */
static void rpmsg_attached(const struct device *dev, void *user_data)
{
	uint32_t features = (uint32_t)virtio_dev_read_driver_features(dev);
	struct rpmsg_device *rpdev;
	int ret;

	ARG_UNUSED(user_data);

	if (rpmsg_state != RPMSG_IDLE) {
		return;
	}
	/* no second try on a failure */
	rpmsg_state = RPMSG_STOPPED;

	rpmsg_rsc.vdev = (struct fw_rsc_vdev){
		.type = RSC_VDEV,
		.id = VIRTIO_ID_RPMSG,
		.dfeatures = features,
		.gfeatures = features,
		.status = VIRTIO_CONFIG_STATUS_DRIVER_OK,
		.num_of_vrings = 2,
	};
	(void)sys_cache_data_flush_range(&rpmsg_rsc, sizeof(rpmsg_rsc));

	rpmsg_vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE, 0, &rpmsg_rsc, &rsc_io, NULL,
					      rpmsg_notify, NULL);
	if (rpmsg_vdev == NULL) {
		LOG_ERR("rpmsg vdev not created");
		return;
	}

	for (uint16_t i = 0; i < 2; i++) {
		uint32_t notifyid, align;
		void *ring = virtio_rproc_get_vring(dev, i, &notifyid, &align);

		ret = rproc_virtio_init_vring(rpmsg_vdev, i, notifyid, ring, &shm_io,
					      RPMSG_VRING_NUM, align);
		if (ret != 0) {
			LOG_ERR("rpmsg vring%u: %d", i, ret);
			return;
		}
	}

	ret = rpmsg_init_vdev(&rpmsg_rvdev, rpmsg_vdev, rpmsg_ns_cb, &shm_io, NULL);
	if (ret != 0) {
		LOG_ERR("rpmsg init: %d", ret);
		return;
	}
	rpmsg_virtio_set_wait_cb(&rpmsg_rvdev, rpmsg_wait);
	rpdev = rpmsg_virtio_get_rpmsg_device(&rpmsg_rvdev);
	rpmsg_state = RPMSG_RUNNING;
	LOG_INF("rpmsg ready");

	k_thread_create(&client_thread, client_stack, K_KERNEL_STACK_SIZEOF(client_stack),
			client_run, rpdev, NULL, NULL, CLIENT_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&client_thread, "rpmsg-client");
#ifdef CONFIG_RPROC_DEVICE_RPMSGFS
	rpmsgfs_init_rpmsg(rpdev);
	k_sem_give(&rpmsgfs_sem);
#endif
}

static void rpmsg_detached(const struct device *dev, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	if (rpmsg_state == RPMSG_RUNNING) {
		rpmsg_stop();
	}
}

static int rpmsg_kicked(const struct device *dev, void *user_data)
{
	struct virtqueue *rvq = rpmsg_rvdev.rvq;

	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	if (rpmsg_state != RPMSG_RUNNING) {
		return 0;
	}

	/*
	 * Only this thread takes and returns chains of the receive queue, so
	 * its used index equals the chains taken unless the driver zeroed the
	 * ring in a rebind whose status 0 phase was not seen.
	 */
	if (IS_ENABLED(CONFIG_VIRTIO_RPROC_CACHE_MAINTENANCE)) {
		(void)sys_cache_data_invd_range(&rvq->vq_ring.used->idx,
						sizeof(rvq->vq_ring.used->idx));
	}
	if (rvq->vq_ring.used->idx != rvq->vq_available_idx) {
		rpmsg_stop();
		return 0;
	}

	rproc_virtio_notified(rpmsg_vdev, RSC_NOTIFY_ID_ANY);

	return 0;
}

static const struct virtio_dev_queue rpmsg_queues[] = {
	{.size = RPMSG_VRING_NUM},
	{.size = RPMSG_VRING_NUM},
};

static const struct virtio_dev_desc rpmsg_desc = {
	.device_id = VIRTIO_ID_RPMSG,
	.features = BIT(VIRTIO_RPMSG_F_NS),
	.queues = rpmsg_queues,
	.num_queues = ARRAY_SIZE(rpmsg_queues),
	.attached = rpmsg_attached,
	.detached = rpmsg_detached,
	.kicked = rpmsg_kicked,
};

/* Before the transport publishes the resource table */
static int rpmsg_describe(void)
{
	struct metal_init_params params = METAL_INIT_DEFAULTS;
	int ret = metal_init(&params);

	if (ret != 0) {
		return ret;
	}
	rsc_phys = (uintptr_t)&rpmsg_rsc;
	metal_io_init(&rsc_io, &rpmsg_rsc, &rsc_phys, sizeof(rpmsg_rsc), -1, 0, NULL);
	metal_io_init(&shm_io, (void *)DT_REG_ADDR(SHM_NODE), &shm_phys, DT_REG_SIZE(SHM_NODE), -1,
		      0, NULL);

	return virtio_rproc_describe_raw(vdev0, &rpmsg_desc);
}

SYS_INIT(rpmsg_describe, APPLICATION, 0);

#ifdef CONFIG_RPROC_DEVICE_RPMSGFS
static struct fs_mount_t rpmsgfs_mnt = {
	.type = FS_RPMSGFS,
	.mnt_point = "/rpmsgfs",
	.fs_data = "/tmp",
};

/*
 * fs_mount() waits without a bound until the server has sent its first
 * message on the announced channel; the server may start much later.
 * CONFIG_FILE_SYSTEM_RPMSGFS_TIMEOUT_MS bounds only the reply waits of
 * later file operations.
 */
static void rpmsgfs_run(void)
{
	int ret;

	k_sem_take(&rpmsgfs_sem, K_FOREVER);
	LOG_INF("waiting for the rpmsgfs server");
	ret = fs_mount(&rpmsgfs_mnt);
	if (ret != 0) {
		LOG_ERR("mount %s: %d", rpmsgfs_mnt.mnt_point, ret);
		return;
	}
	LOG_INF("%s mounted", rpmsgfs_mnt.mnt_point);
}
#endif

int main(void)
{
#ifdef CONFIG_RPROC_DEVICE_RPMSGFS
	rpmsgfs_run();
#endif

	return 0;
}
