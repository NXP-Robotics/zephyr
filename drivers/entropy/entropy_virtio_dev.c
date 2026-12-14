/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Device role virtio entropy device (VIRTIO_ID_RNG): fills every buffer the
 * driver posts from sys_csrand_get(), up to VRNG_MAX_LEN bytes per request.
 */

#define DT_DRV_COMPAT virtio_entropy_device

#include <zephyr/device.h>
#include <zephyr/drivers/virtio.h>
#include <zephyr/random/random.h>

#define VIRTIO_ID_RNG 4
/* bounds the time one request takes; the driver asks again for more */
#define VRNG_MAX_LEN  64U

static const struct virtio_dev_queue vrng_queue = {
	.size = 1,
};

static int vrng_kicked(const struct device *vdev, void *user_data)
{
	struct virtq_dev *vq = virtio_dev_get_virtqueue(vdev, 0);
	struct virtq_dev_seg seg;
	bool used = false;
	uint16_t head;
	int ret = -EAGAIN;

	ARG_UNUSED(user_data);

	/* one device writable buffer per request, at most a full queue per call */
	for (uint16_t n = 0; n < vq->num; n++) {
		uint32_t len = 0;
		void *buf = NULL;

		ret = virtq_dev_get_chain(vq, &head, &seg, 1);
		if (ret == -EAGAIN || ret == -EIO) {
			break;
		}
		if (ret == 1 && seg.is_write) {
			buf = virtio_dev_buf_prepare(vdev, seg.addr, seg.len, true);
		}
		if (buf != NULL) {
			len = MIN(seg.len, VRNG_MAX_LEN);
			if (sys_csrand_get(buf, len) != 0) {
				len = 0;
			}
			virtio_dev_buf_release(vdev, buf, len);
		}
		(void)virtq_dev_add_used(vq, head, len);
		used = true;
	}
	if (used) {
		(void)virtio_dev_notify(vdev, 0);
	}

	/* after a full queue served, called again in 1 ms */
	return ret == -EAGAIN ? 0 : (ret == -EIO ? ret : 1);
}

struct vrng_config {
	const struct device *vdev;
	struct virtio_dev_desc desc;
};

static int vrng_init(const struct device *dev)
{
	const struct vrng_config *cfg = dev->config;

	return virtio_dev_describe(cfg->vdev, &cfg->desc);
}

#define VRNG_DEFINE(n)                                                                             \
	static const struct vrng_config vrng_config_##n = {                                        \
		.vdev = DEVICE_DT_GET(DT_INST_PARENT(n)),                                          \
		.desc =                                                                            \
			{                                                                          \
				.device_id = VIRTIO_ID_RNG,                                        \
				.queues = &vrng_queue,                                             \
				.num_queues = 1,                                                   \
				.kicked = vrng_kicked,                                             \
			},                                                                         \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, vrng_init, NULL, NULL, &vrng_config_##n, POST_KERNEL,             \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

DT_INST_FOREACH_STATUS_OKAY(VRNG_DEFINE)
