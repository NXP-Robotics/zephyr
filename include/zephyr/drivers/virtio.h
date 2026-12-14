/*
 * Copyright (c) 2024 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup virtio_interface
 * @brief Main header file for Virtio driver API.
 */

#ifndef ZEPHYR_VIRTIO_VIRTIO_H_
#define ZEPHYR_VIRTIO_VIRTIO_H_
#include <zephyr/device.h>
#include "virtio/virtqueue.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Interfaces for Virtual I/O (VIRTIO) devices.
 * @defgroup virtio_interface VIRTIO
 * @since 4.2
 * @version 0.1.0
 * @ingroup io_interfaces
 * @{
 */

/**
 * Callback used during virtqueue enumeration
 *
 * @param queue_idx index of currently inspected queue
 * @param max_queue_size maximum permitted size of currently inspected queue
 * @param opaque pointer to user provided data
 * @return the size of currently inspected virtqueue we want to set
 */
typedef uint16_t (*virtio_enumerate_queues)(
	uint16_t queue_idx, uint16_t max_queue_size, void *opaque
);

/**
 * @def_driverbackendgroup{VIRTIO,virtio_interface}
 * @{
 */

/**
 * @brief Type definition of VIRTIO API function for getting a virtqueue.
 * See virtio_get_virtqueue() for argument descriptions.
 */
typedef struct virtq *(*virtio_api_get_virtqueue)(const struct device *dev, uint16_t queue_idx);

/**
 * @brief Type definition of VIRTIO API function for notifying a virtqueue.
 * See virtio_notify_virtqueue() for argument descriptions.
 */
typedef void (*virtio_api_notify_virtqueue)(const struct device *dev, uint16_t queue_idx);

/**
 * @brief Type definition of VIRTIO API function for getting the device specific config.
 * See virtio_get_device_specific_config() for argument descriptions.
 */
typedef void *(*virtio_api_get_device_specific_config)(const struct device *dev, size_t *len);

/**
 * @brief Type definition of VIRTIO API function for reading a device feature bit.
 * See virtio_read_device_feature_bit() for argument descriptions.
 */
typedef bool (*virtio_api_read_device_feature_bit)(const struct device *dev, int bit);

/**
 * @brief Type definition of VIRTIO API function for writing a driver feature bit.
 * See virtio_write_driver_feature_bit() for argument descriptions.
 */
typedef int (*virtio_api_write_driver_feature_bit)(const struct device *dev, int bit, bool value);

/**
 * @brief Type definition of VIRTIO API function for committing the feature bits.
 * See virtio_commit_feature_bits() for argument descriptions.
 */
typedef int (*virtio_api_commit_feature_bits)(const struct device *dev);

/**
 * @brief Type definition of VIRTIO API function for initializing the virtqueues.
 * See virtio_init_virtqueues() for argument descriptions.
 */
typedef int (*virtio_api_init_virtqueues)(
	const struct device *dev, uint16_t num_queues, virtio_enumerate_queues cb, void *opaque
);

/**
 * @brief Type definition of VIRTIO API function for finalizing the initialization.
 * See virtio_finalize_init() for argument descriptions.
 */
typedef void (*virtio_api_finalize_init)(const struct device *dev);

/**
 * @driver_ops{VIRTIO}
 */
__subsystem struct virtio_driver_api {
	/** @driver_ops_mandatory @copybrief virtio_get_virtqueue */
	virtio_api_get_virtqueue get_virtqueue;
	/** @driver_ops_mandatory @copybrief virtio_notify_virtqueue */
	virtio_api_notify_virtqueue notify_virtqueue;
	/** @driver_ops_mandatory @copybrief virtio_get_device_specific_config */
	virtio_api_get_device_specific_config get_device_specific_config;
	/** @driver_ops_mandatory @copybrief virtio_read_device_feature_bit */
	virtio_api_read_device_feature_bit read_device_feature_bit;
	/** @driver_ops_mandatory @copybrief virtio_write_driver_feature_bit */
	virtio_api_write_driver_feature_bit write_driver_feature_bit;
	/** @driver_ops_mandatory @copybrief virtio_commit_feature_bits */
	virtio_api_commit_feature_bits commit_feature_bits;
	/** @driver_ops_mandatory @copybrief virtio_init_virtqueues */
	virtio_api_init_virtqueues init_virtqueues;
	/** @driver_ops_mandatory @copybrief virtio_finalize_init */
	virtio_api_finalize_init finalize_init;
};

/** @} */

/**
 * Returns virtqueue at given idx
 *
 * @param dev virtio device it operates on
 * @param queue_idx index of virtqueue to get
 * @return pointer to virtqueue or NULL if not present
 */
static inline struct virtq *virtio_get_virtqueue(const struct device *dev, uint16_t queue_idx)
{
	return DEVICE_API_GET(virtio, dev)->get_virtqueue(dev, queue_idx);
}

/**
 * Notifies virtqueue
 *
 * Note that according to spec 2.7.13.3 the device may access the buffers as soon
 * as the avail->idx is increased, which is done by virtq_add_buffer_chain, so the
 * device may access the buffers even without notifying it with virtio_notify_virtqueue.
 * The notification is skipped while the device has suppressed notifications for the
 * virtqueue, see virtq_notification_needed().
 *
 * @param dev virtio device it operates on
 * @param queue_idx virtqueue to be notified
 */
static inline void virtio_notify_virtqueue(const struct device *dev, uint16_t queue_idx)
{
	DEVICE_API_GET(virtio, dev)->notify_virtqueue(dev, queue_idx);
}

/**
 * Returns device specific config
 *
 * @param dev virtio device it operates on
 * @param len where to store the length of the device specific config in bytes,
 *            set to 0 if the config is not present; may be NULL
 * @return pointer to the device specific config or NULL if its not present
 */
static inline void *virtio_get_device_specific_config(const struct device *dev, size_t *len)
{
	return DEVICE_API_GET(virtio, dev)->get_device_specific_config(dev, len);
}

/**
 * Returns feature bit offered by virtio device
 *
 * @param dev virtio device it operates on
 * @param bit selected bit
 * @return value of the offered feature bit
 */
static inline bool virtio_read_device_feature_bit(const struct device *dev, int bit)
{
	return DEVICE_API_GET(virtio, dev)->read_device_feature_bit(dev, bit);
}

/**
 * Sets feature bit
 *
 * @param dev virtio device it operates on
 * @param bit selected bit
 * @param value bit value to write
 * @return 0 on success or negative error code on failure
 */
static inline int virtio_write_driver_feature_bit(const struct device *dev, int bit, bool value)
{
	return DEVICE_API_GET(virtio, dev)->write_driver_feature_bit(dev, bit, value);
}

/**
 * Commits feature bits
 *
 * @param dev virtio device it operates on
 * @return 0 on success or negative error code on failure
 */
static inline int virtio_commit_feature_bits(const struct device *dev)
{
	return DEVICE_API_GET(virtio, dev)->commit_feature_bits(dev);
}

/**
 * Initializes virtqueues
 *
 * @param dev virtio device it operates on
 * @param num_queues number of queues to initialize
 * @param cb callback called for each available virtqueue
 * @param opaque pointer to user provided data that will be passed to the callback
 * @return 0 on success or negative error code on failure
 */
static inline int virtio_init_virtqueues(
	const struct device *dev, uint16_t num_queues, virtio_enumerate_queues cb, void *opaque)
{
	return DEVICE_API_GET(virtio, dev)->init_virtqueues(dev, num_queues, cb, opaque);
}

/**
 * Finalizes initialization of the virtio device
 *
 * @param dev virtio device it operates on
 */
static inline void virtio_finalize_init(const struct device *dev)
{
	DEVICE_API_GET(virtio, dev)->finalize_init(dev);
}

/**
 * @}
 */

/**
 * @brief Device role of VIRTIO: a function driver serves a virtio device to a
 * driver running elsewhere, through a transport.
 * @defgroup virtio_dev_interface VIRTIO device role
 * @ingroup virtio_interface
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief virtqueue offered by a device role virtio device
 */
struct virtio_dev_queue {
	/** number of entries, a power of two */
	uint16_t size;
};

/**
 * @brief description of a device role virtio device
 *
 * The callbacks run in a thread of the transport, one thread per device.
 */
struct virtio_dev_desc {
	/** virtio device id, e.g. 1 for a network device */
	uint32_t device_id;
	/** feature bits offered to the driver */
	uint64_t features;
	/** virtqueues */
	const struct virtio_dev_queue *queues;
	/** number of virtqueues */
	uint16_t num_queues;
	/** initial content of the device specific config space, can be NULL */
	const void *config;
	/** length of the device specific config space */
	uint16_t config_len;
	/**
	 * optional, held by the transport while it checks the rings and calls
	 * attached and detached, so other users of the virtqueues stay out
	 */
	struct k_mutex *lock;
	/** optional, the driver is ready on fresh rings: the virtqueues can be used */
	void (*attached)(const struct device *dev, void *user_data);
	/** optional, the driver reset the device: the virtqueues must not be used any more */
	void (*detached)(const struct device *dev, void *user_data);
	/**
	 * the driver notified the device, or a poll period passed; every
	 * virtqueue is to be checked. Returns the delay in milliseconds after
	 * which it is to be called again (0: on the next notification), or a
	 * negative error code for a malformed ring, after which the device is
	 * detached until the driver resets it.
	 */
	int (*kicked)(const struct device *dev, void *user_data);
	/** argument of the callbacks */
	void *user_data;
};

/**
 * @def_driverbackendgroup{VIRTIO device role,virtio_dev_interface}
 * @{
 */

/** @brief See virtio_dev_describe() for argument descriptions. */
typedef int (*virtio_dev_api_describe)(const struct device *dev,
				       const struct virtio_dev_desc *desc);

/** @brief See virtio_dev_get_virtqueue() for argument descriptions. */
typedef struct virtq_dev *(*virtio_dev_api_get_virtqueue)(const struct device *dev,
							  uint16_t queue_idx);

/** @brief See virtio_dev_read_driver_features() for argument descriptions. */
typedef uint64_t (*virtio_dev_api_read_driver_features)(const struct device *dev);

/** @brief See virtio_dev_is_attached() for argument descriptions. */
typedef bool (*virtio_dev_api_is_attached)(const struct device *dev, uint16_t queue_idx);

/** @brief See virtio_dev_buf_prepare() for argument descriptions. */
typedef void *(*virtio_dev_api_buf_prepare)(const struct device *dev, uint64_t addr, uint32_t len,
					    bool is_write);

/** @brief See virtio_dev_buf_release() for argument descriptions. */
typedef void (*virtio_dev_api_buf_release)(const struct device *dev, void *buf, uint32_t written);

/** @brief See virtio_dev_notify() for argument descriptions. */
typedef int (*virtio_dev_api_notify)(const struct device *dev, uint16_t queue_idx);

/** @brief See virtio_dev_wake() for argument descriptions. */
typedef void (*virtio_dev_api_wake)(const struct device *dev);

/**
 * @driver_ops{VIRTIO device role}
 */
__subsystem struct virtio_dev_driver_api {
	/** @driver_ops_mandatory @copybrief virtio_dev_describe */
	virtio_dev_api_describe describe;
	/** @driver_ops_mandatory @copybrief virtio_dev_get_virtqueue */
	virtio_dev_api_get_virtqueue get_virtqueue;
	/** @driver_ops_mandatory @copybrief virtio_dev_read_driver_features */
	virtio_dev_api_read_driver_features read_driver_features;
	/** @driver_ops_mandatory @copybrief virtio_dev_is_attached */
	virtio_dev_api_is_attached is_attached;
	/** @driver_ops_mandatory @copybrief virtio_dev_buf_prepare */
	virtio_dev_api_buf_prepare buf_prepare;
	/** @driver_ops_optional @copybrief virtio_dev_buf_release */
	virtio_dev_api_buf_release buf_release;
	/** @driver_ops_mandatory @copybrief virtio_dev_notify */
	virtio_dev_api_notify notify;
	/** @driver_ops_mandatory @copybrief virtio_dev_wake */
	virtio_dev_api_wake wake;
};

/** @} */

/**
 * @brief Describes the device served by a function driver
 *
 * Called once from the init function of the function driver, before the
 * transport makes the device visible to the driver.
 *
 * @param dev device role virtio device
 * @param desc description, must stay valid
 * @return 0, -EINVAL for an invalid description, -EALREADY if called twice,
 * -EBUSY once the device is visible to the driver
 */
static inline int virtio_dev_describe(const struct device *dev, const struct virtio_dev_desc *desc)
{
	return DEVICE_API_GET(virtio_dev, dev)->describe(dev, desc);
}

/**
 * @brief Returns a virtqueue for the ring operations of virtq_dev
 *
 * Valid from the attached callback until the detached callback.
 *
 * @param dev device role virtio device
 * @param queue_idx virtqueue index
 * @return virtqueue or NULL if not present
 */
static inline struct virtq_dev *virtio_dev_get_virtqueue(const struct device *dev,
							 uint16_t queue_idx)
{
	return DEVICE_API_GET(virtio_dev, dev)->get_virtqueue(dev, queue_idx);
}

/**
 * @brief Returns the feature bits the driver accepted
 *
 * @param dev device role virtio device
 * @return feature bits
 */
static inline uint64_t virtio_dev_read_driver_features(const struct device *dev)
{
	return DEVICE_API_GET(virtio_dev, dev)->read_driver_features(dev);
}

/**
 * @brief Checks that the driver still uses the device and the rings of a virtqueue
 *
 * For a data path outside the transport thread, before it takes or returns
 * chains. When the driver reset the device or the rings of the virtqueue,
 * the transport thread is woken to detach the device. Does not block, so it
 * can be called with a spinlock held.
 *
 * @param dev device role virtio device
 * @param queue_idx virtqueue index
 * @return true while the virtqueue can be used
 */
static inline bool virtio_dev_is_attached(const struct device *dev, uint16_t queue_idx)
{
	return DEVICE_API_GET(virtio_dev, dev)->is_attached(dev, queue_idx);
}

/**
 * @brief Gives access to a buffer taken from a descriptor
 *
 * Checks the buffer against the memory the device accepts buffers from and
 * makes a device readable buffer's content visible to the device. Every
 * prepared buffer is released with virtio_dev_buf_release().
 *
 * @param dev device role virtio device
 * @param addr buffer address as written by the driver
 * @param len buffer length
 * @param is_write the device writes the buffer
 * @return local address, or NULL if any byte of the buffer lies outside that
 * memory
 */
static inline void *virtio_dev_buf_prepare(const struct device *dev, uint64_t addr, uint32_t len,
					   bool is_write)
{
	return DEVICE_API_GET(virtio_dev, dev)->buf_prepare(dev, addr, len, is_write);
}

/**
 * @brief Ends the access to a prepared buffer
 *
 * Makes the bytes the device wrote visible to the driver. Call before the
 * chain is returned with virtq_dev_add_used().
 *
 * @param dev device role virtio device
 * @param buf local address from virtio_dev_buf_prepare()
 * @param written number of bytes written from the start of the buffer, 0 for
 * a device readable buffer
 */
static inline void virtio_dev_buf_release(const struct device *dev, void *buf, uint32_t written)
{
	const struct virtio_dev_driver_api *api = DEVICE_API_GET(virtio_dev, dev);

	if (api->buf_release != NULL) {
		api->buf_release(dev, buf, written);
	}
}

/**
 * @brief Notifies the driver about used buffers of a virtqueue
 *
 * The notification is skipped while the driver suppresses notifications,
 * see virtq_dev_notification_needed(). Call after virtq_dev_add_used().
 *
 * @param dev device role virtio device
 * @param queue_idx virtqueue index
 * @return 0, -ENODEV if the device is not attached, or a negative error code
 * of the transport
 */
static inline int virtio_dev_notify(const struct device *dev, uint16_t queue_idx)
{
	return DEVICE_API_GET(virtio_dev, dev)->notify(dev, queue_idx);
}

/**
 * @brief Wakes the transport thread of the device
 *
 * The thread then checks the driver status and calls the kicked callback,
 * e.g. after a data path outside that thread found a ring malformed.
 *
 * @param dev device role virtio device
 */
static inline void virtio_dev_wake(const struct device *dev)
{
	DEVICE_API_GET(virtio_dev, dev)->wake(dev);
}

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_VIRTIO_VIRTIO_H_ */
