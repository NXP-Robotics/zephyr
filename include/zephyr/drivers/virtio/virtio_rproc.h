/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Raw access to a vdev of the remoteproc virtio transport.
 * @ingroup virtio_dev_interface
 *
 * For a device whose rings are served outside the virtq_dev operations,
 * e.g. by the OpenAMP rpmsg stack.
 */

#ifndef ZEPHYR_DRIVERS_VIRTIO_VIRTIO_RPROC_H_
#define ZEPHYR_DRIVERS_VIRTIO_VIRTIO_RPROC_H_

#include <zephyr/drivers/virtio.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Describes a vdev whose rings the caller serves itself
 *
 * Like virtio_dev_describe(), but the transport neither creates virtq_dev
 * objects nor checks the rings: it attaches when the driver sets
 * DRIVER_OK and detaches when the driver clears it.
 *
 * @param dev vdev device
 * @param desc description, must stay valid
 * @return see virtio_dev_describe()
 */
int virtio_rproc_describe_raw(const struct device *dev, const struct virtio_dev_desc *desc);

/**
 * @brief Returns a vring the driver placed, checked against the shared memory window
 *
 * Valid from the attached callback until the detached callback.
 *
 * @param dev vdev device
 * @param queue_idx vring index
 * @param notifyid where the notify id the driver assigned is stored
 * @param align where the alignment of the used ring is stored
 * @return vring address or NULL if not attached
 */
void *virtio_rproc_get_vring(const struct device *dev, uint16_t queue_idx, uint32_t *notifyid,
			     uint32_t *align);

/**
 * @brief Notifies the driver with a notify id
 *
 * A mailbox still holding the previous notification counts as sent.
 *
 * @param dev vdev device
 * @param notifyid notify id of a vring
 * @return 0 or negative error code of the mailbox
 */
int virtio_rproc_notify_id(const struct device *dev, uint32_t notifyid);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_VIRTIO_VIRTIO_RPROC_H_ */
