/*
 * Copyright (c) 2024 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the VIRTIO virtqueue API.
 * @ingroup virtqueue_interface
 */

#ifndef ZEPHYR_VIRTIO_VIRTQUEUE_H_
#define ZEPHYR_VIRTIO_VIRTQUEUE_H_
#include <stdint.h>
#include <stddef.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Based on Virtual I/O Device (VIRTIO) Version 1.3 specification:
 * https://docs.oasis-open.org/virtio/virtio/v1.3/csd01/virtio-v1.3-csd01.pdf
 */

/**
 * @brief Virtqueue Interface
 * @defgroup virtqueue_interface Virtqueue Interface
 * @ingroup virtio_interface
 * @{
 */

/**
 * used in virtq_desc::flags, enables chaining descriptor via virtq_desc::next
 */
#define VIRTQ_DESC_F_NEXT 1
/**
 * used in virtq_desc::flags, makes descriptor device writeable
 */
#define VIRTQ_DESC_F_WRITE 2
/**
 * used in virtq_desc::flags, buffer holds a table of descriptors
 */
#define VIRTQ_DESC_F_INDIRECT 4

/**
 * @brief virtqueue descriptor
 *
 * Describes a single buffer
 */
struct virtq_desc {
	/**
	 * physical address of the buffer
	 */
	uint64_t addr;
	/**
	 * length of the buffer
	 */
	uint32_t len;
	/**
	 * buffer flags
	 */
	uint16_t flags;
	/**
	 * chaining next descriptor, valid if flags & VIRTQ_DESC_F_NEXT
	 */
	uint16_t next;
};

/**
 * @brief virtqueue available ring
 *
 * Used to pass descriptors to the virtio device. Driver writeable, device readable
 */
struct virtq_avail {
	/**
	 * ring flags, e.g. VIRTQ_AVAIL_F_NO_INTERRUPT, currently unused
	 */
	uint16_t flags;
	/**
	 * head of the ring, by increasing it newly added descriptors are committed
	 */
	uint16_t idx;
	/**
	 * ring with indexes of descriptors
	 */
	uint16_t ring[];
};

/**
 * @brief used descriptor chain
 *
 * Describes a single descriptor chain returned by the virtio device
 */
struct virtq_used_elem {
	/**
	 * index of the head of descriptor chain
	 */
	uint32_t id;
	/**
	 * total amount of bytes written to descriptor chain by the virtio device
	 */
	uint32_t len;
};

/**
 * @brief virtqueue used ring
 *
 * Used to receive descriptors from the virtio device. Driver readable, device writeable
 */
struct virtq_used {
	/**
	 * ring flags, see VIRTQ_USED_F_NO_NOTIFY
	 */
	uint16_t flags;
	/**
	 * head of the ring
	 */
	uint16_t idx;
	/**
	 * ring of struct virtq_used_elem
	 */
	struct virtq_used_elem ring[];
};

/**
 * @brief receive callback function type
 *
 * @param opaque argument passed to the callback
 * @param used_len total amount of bytes written to the descriptor chain by the virtio device
 */
typedef void (*virtq_receive_callback)(void *opaque, uint32_t used_len);

/**
 * @brief callback descriptor
 *
 * contains callback function ad its argument, invoked after virtio device return
 * descriptor chain its associated with
 */
struct virtq_receive_callback_entry {
	/**
	 * callback function pointer
	 */
	virtq_receive_callback cb;
	/**
	 * argument passed to the callback function
	 */
	void *opaque;
};

/**
 * @brief virtqueue
 *
 * contains structures required for virtqueue operation
 */
struct virtq {
	/**
	 * lock used to synchronize operations on virtqueue
	 */
	struct k_spinlock lock;

	/**
	 * size of virtqueue
	 */
	uint16_t num;
	/**
	 * array with descriptors
	 */
	struct virtq_desc *desc;
	/**
	 * available ring
	 */
	struct virtq_avail *avail;
	/**
	 * used ring
	 */
	struct virtq_used *used;

	/**
	 * last seen idx in used ring, used to determine first descriptor to process
	 * after receiving virtqueue interrupt
	 */
	uint16_t last_used_idx;
	/**
	 * Stack containing indexes of free descriptors. Because virtio devices are
	 * not required to use received descriptors in order (see 2.7.9) unless
	 * VIRTIO_F_IN_ORDER was offered, we can't use array with descriptors as another
	 * ring buffer, always taking next descriptor. This is an auxiliary structure to
	 * easily determine next free descriptor
	 */
	struct k_stack free_desc_stack;

	/**
	 * amount of free descriptors in the free_desc_stack
	 */
	uint16_t free_desc_n;

	/**
	 * array with callbacks invoked after receiving buffers back from the device
	 */
	struct virtq_receive_callback_entry *recv_cbs;
};


/**
 * @brief creates virtqueue
 *
 * @param v virtqueue to be created
 * @param size size of the virtqueue
 * @return 0 or error code on failure
 */
int virtq_create(struct virtq *v, size_t size);

/**
 * @brief frees virtqueue
 *
 * @param v virtqueue to be freed
 */
void virtq_free(struct virtq *v);

/**
 * @brief single buffer passed to virtq_add_buffer_chain
 */
struct virtq_buf {
	/**
	 * virtual address of the buffer
	 */
	void *addr;
	/**
	 * length of the buffer
	 */
	uint32_t len;
};

/**
 * @brief adds chain of buffers to the virtqueue
 *
 * Note that according to spec 2.7.13.3 the device may access the buffers as soon
 * as the avail->idx is increased, which is done at the end of this function, so
 * the device may access the buffers without notifying it with virtio_notify_virtqueue
 *
 * @param v virtqueue it operates on
 * @param bufs array of buffers to be added to the virtqueue
 * @param bufs_size amount of buffers
 * @param device_readable_count amount of buffers readable by the device, the first
 * device_readable_count buffers will be set as device readable
 * @param cb callback to be invoked after device returns the buffer chain, can be NULL
 * @param cb_opaque opaque value that will be passed to the cb
 * @param timeout amount of time it will wait for free descriptors, with K_NO_WAIT it
 * can be called from isr
 * @return 0 or error code on failure
 */
int virtq_add_buffer_chain(
	struct virtq *v, struct virtq_buf *bufs, uint16_t bufs_size,
	uint16_t device_readable_count, virtq_receive_callback cb, void *cb_opaque,
	k_timeout_t timeout
);

/**
 * @brief adds free descriptor back
 *
 * @param v virtqueue it operates on
 * @param desc_idx index of returned descriptor
 */
void virtq_add_free_desc(struct virtq *v, uint16_t desc_idx);

/**
 * @brief gets next free descriptor
 *
 * @param v virtqueue it operates on
 * @param desc_idx address where index of descriptor will be stored
 * @param timeout amount of time it will wait for free descriptor, with K_NO_WAIT it
 * can be called from isr
 * @return 0 or error code on failure
 */
int virtq_get_free_desc(struct virtq *v, uint16_t *desc_idx, k_timeout_t timeout);

/**
 * @brief cache maintenance hook of a device role virtqueue
 *
 * @param addr start of the ring memory range
 * @param len length of the range in bytes
 */
typedef void (*virtq_dev_cache_fn)(void *addr, size_t len);

/**
 * @brief device role virtqueue
 *
 * Device side view of a split virtqueue whose rings are owned and written by
 * an untrusted driver. All driver written fields are read once and validated.
 * Buffer addresses are handed out raw; translating and range checking them is
 * up to the caller. VIRTIO_RING_F_EVENT_IDX, VIRTIO_RING_F_INDIRECT_DESC and
 * packed rings are not supported. The functions are not reentrant per queue.
 */
struct virtq_dev {
	/**
	 * size of virtqueue
	 */
	uint16_t num;
	/**
	 * descriptor table
	 */
	struct virtq_desc *desc;
	/**
	 * available ring
	 */
	struct virtq_avail *avail;
	/**
	 * used ring
	 */
	struct virtq_used *used;
	/**
	 * available ring index of the next chain to take
	 */
	uint16_t last_avail_idx;
	/**
	 * used ring index the device wrote last
	 */
	uint16_t used_idx;
	/**
	 * optional, called before reading driver written ring memory
	 */
	virtq_dev_cache_fn invalidate;
	/**
	 * optional, called after writing ring memory the driver reads
	 */
	virtq_dev_cache_fn flush;
};

/**
 * @brief initializes a device role virtqueue on existing rings
 *
 * The ring memory is neither allocated nor cleared. Both indexes start at
 * zero, as on a freshly reset ring. Cache hooks can be set after this call.
 *
 * @param vq virtqueue to be initialized
 * @param num size of the virtqueue, a power of two no greater than 32768
 * @param desc descriptor table, 16 byte aligned
 * @param avail available ring, 2 byte aligned
 * @param used used ring, 4 byte aligned
 * @return 0 or -EINVAL on invalid size or alignment
 */
int virtq_dev_init(struct virtq_dev *vq, size_t num, struct virtq_desc *desc,
		   struct virtq_avail *avail, struct virtq_used *used);

/**
 * @brief initializes a device role virtqueue on rings in the legacy layout
 *
 * Descriptor table at @p ring, available ring right after it, used ring at the
 * next multiple of @p align (see spec 2.7.2), as used by remoteproc.
 *
 * @param vq virtqueue to be initialized
 * @param ring start of the ring memory
 * @param num size of the virtqueue
 * @param align alignment of the used ring, a power of two of at least 4
 * @return 0 or -EINVAL, see virtq_dev_init()
 */
int virtq_dev_init_ring(struct virtq_dev *vq, void *ring, size_t num, size_t align);

/**
 * @brief one buffer of a descriptor chain, as taken by virtq_dev_get_chain()
 */
struct virtq_dev_seg {
	/** buffer address as written by the driver */
	uint64_t addr;
	/** buffer length, never 0 */
	uint32_t len;
	/** the device writes the buffer (@ref VIRTQ_DESC_F_WRITE) */
	bool is_write;
};

/**
 * @brief takes the next available descriptor chain and lists its buffers
 *
 * Descriptors of length 0 are skipped. A chain is bad if a descriptor index
 * is out of range, the chain loops, uses an indirect descriptor, has a
 * device readable buffer after a device writable one or has more than
 * @p max_segs buffers. A bad chain is taken: the caller returns it with
 * virtq_dev_add_used().
 *
 * @param vq virtqueue it operates on
 * @param head where the index of the chain head is stored
 * @param segs where the buffers are stored
 * @param max_segs size of @p segs
 * @return number of buffers, -EAGAIN if no chain is available, -EBADMSG for a
 * bad chain, -EIO if the driver corrupted the ring (available index moved by
 * more than the queue size or head index out of range); nothing is taken then
 */
int virtq_dev_get_chain(struct virtq_dev *vq, uint16_t *head, struct virtq_dev_seg *segs,
			uint16_t max_segs);

/**
 * @brief puts the chain taken last back, so the next virtq_dev_get_chain()
 * returns it again
 *
 * @param vq virtqueue it operates on
 */
void virtq_dev_unget_avail(struct virtq_dev *vq);

/**
 * @brief returns a descriptor chain to the driver
 *
 * @param vq virtqueue it operates on
 * @param head index of the chain head
 * @param len number of bytes written to the chain
 * @return 0 or -EINVAL if @p head is out of range
 */
int virtq_dev_add_used(struct virtq_dev *vq, uint16_t head, uint32_t len);

/**
 * @brief checks whether the driver wants a notification about used chains
 *
 * Must be called after virtq_dev_add_used().
 *
 * @param vq virtqueue it operates on
 * @return false if the driver set VIRTQ_AVAIL_F_NO_INTERRUPT
 */
bool virtq_dev_notification_needed(struct virtq_dev *vq);

/**
 * @brief asks the driver to send or to suppress available buffer notifications
 *
 * Clears or sets VIRTQ_USED_F_NO_NOTIFY. After enabling, the available
 * index is checked again, since the driver may have added a chain while it
 * still saw notifications suppressed.
 *
 * @param vq virtqueue it operates on
 * @param enable true to request notifications
 * @return true if notifications were enabled and a chain is available
 */
bool virtq_dev_set_notify(struct virtq_dev *vq, bool enable);

/**
 * @brief checks whether the used index in the ring is not the one the device
 * wrote last
 *
 * Right after initialization this means the rings are stale (not reset by the
 * driver); later it means the driver reset the rings, unless the device had
 * returned a multiple of 65536 chains.
 *
 * @param vq virtqueue it operates on
 * @return true if the used index differs from virtq_dev::used_idx
 */
bool virtq_dev_used_idx_changed(struct virtq_dev *vq);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_VIRTIO_VIRTQUEUE_H_ */
