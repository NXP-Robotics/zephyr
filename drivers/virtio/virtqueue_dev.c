/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/drivers/virtio/virtio_config.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

/*
 * Device side of a split virtqueue, see spec 2.7. The rings are written by an
 * untrusted driver: every driver written field is read once through a
 * volatile access into a local copy, and only the copy is checked and used.
 */

static void cache_invalidate(struct virtq_dev *vq, void *addr, size_t len)
{
	if (vq->invalidate != NULL) {
		vq->invalidate(addr, len);
	}
}

static void cache_flush(struct virtq_dev *vq, void *addr, size_t len)
{
	if (vq->flush != NULL) {
		vq->flush(addr, len);
	}
}

static uint16_t read16(struct virtq_dev *vq, uint16_t *field)
{
	cache_invalidate(vq, field, sizeof(*field));

	return sys_le16_to_cpu(*(volatile uint16_t *)field);
}

static void write16(struct virtq_dev *vq, uint16_t *field, uint16_t val)
{
	*field = sys_cpu_to_le16(val);
	cache_flush(vq, field, sizeof(*field));
}

int virtq_dev_init(struct virtq_dev *vq, size_t num, struct virtq_desc *desc,
		   struct virtq_avail *avail, struct virtq_used *used)
{
	/* alignments from the table in spec 2.7 */
	if (num > 32768U || !IS_POWER_OF_TWO(num) || !IS_ALIGNED(desc, 16) ||
	    !IS_ALIGNED(avail, 2) || !IS_ALIGNED(used, 4)) {
		return -EINVAL;
	}

	*vq = (struct virtq_dev){
		.num = num,
		.desc = desc,
		.avail = avail,
		.used = used,
	};

	return 0;
}

int virtq_dev_init_ring(struct virtq_dev *vq, void *ring, size_t num, size_t align)
{
	uintptr_t avail = (uintptr_t)ring + num * sizeof(struct virtq_desc);
	uintptr_t used;

	if (align < 4U || !IS_POWER_OF_TWO(align)) {
		return -EINVAL;
	}

	/* flags, idx, ring[num] and used_event */
	used = ROUND_UP(avail + (num + 3U) * sizeof(uint16_t), align);

	return virtq_dev_init(vq, num, ring, (struct virtq_avail *)avail,
			      (struct virtq_used *)used);
}

static int get_avail(struct virtq_dev *vq, uint16_t *head)
{
	uint16_t pending = read16(vq, &vq->avail->idx) - vq->last_avail_idx;
	uint16_t h;

	if (pending == 0U) {
		return -EAGAIN;
	}
	if (pending > vq->num) {
		return -EIO;
	}

	/* the ring entry is read only after the index that published it */
	barrier_dmem_fence_full();

	h = read16(vq, &vq->avail->ring[vq->last_avail_idx & (vq->num - 1U)]);
	if (h >= vq->num) {
		return -EIO;
	}

	vq->last_avail_idx++;
	*head = h;

	return 0;
}

void virtq_dev_unget_avail(struct virtq_dev *vq)
{
	vq->last_avail_idx--;
}

int virtq_dev_get_chain(struct virtq_dev *vq, uint16_t *head, struct virtq_dev_seg *segs,
			uint16_t max_segs)
{
	int ret = get_avail(vq, head);
	uint16_t idx;
	uint16_t n = 0;

	if (ret != 0) {
		return ret;
	}
	idx = *head;

	/* at most num steps: a longer chain loops */
	for (uint16_t steps = 0; steps < vq->num; steps++) {
		/* two 64-bit reads: addr, then len, flags and next */
		volatile uint64_t *d = (volatile uint64_t *)&vq->desc[idx];
		struct virtq_dev_seg s;
		uint64_t w;
		uint16_t flags, next;

		cache_invalidate(vq, (void *)d, sizeof(struct virtq_desc));
		s.addr = sys_le64_to_cpu(d[0]);
		w = sys_le64_to_cpu(d[1]);
		s.len = (uint32_t)w;
		flags = (uint16_t)(w >> 32);
		next = (uint16_t)(w >> 48);
		s.is_write = (flags & VIRTQ_DESC_F_WRITE) != 0U;

		if ((flags & VIRTQ_DESC_F_INDIRECT) != 0U ||
		    ((flags & VIRTQ_DESC_F_NEXT) != 0U && next >= vq->num)) {
			return -EBADMSG;
		}
		if (s.len != 0U) {
			/* device readable buffers come first, spec 2.7.4.2 */
			if (n == max_segs || (n != 0U && segs[n - 1U].is_write && !s.is_write)) {
				return -EBADMSG;
			}
			segs[n++] = s;
		}
		if ((flags & VIRTQ_DESC_F_NEXT) == 0U) {
			return n;
		}
		idx = next;
	}

	return -EBADMSG;
}

int virtq_dev_add_used(struct virtq_dev *vq, uint16_t head, uint32_t len)
{
	struct virtq_used_elem *e;

	if (head >= vq->num) {
		return -EINVAL;
	}

	e = &vq->used->ring[vq->used_idx & (vq->num - 1U)];
	e->id = sys_cpu_to_le32(head);
	e->len = sys_cpu_to_le32(len);
	cache_flush(vq, e, sizeof(*e));

	/* the driver must see the entry before the index that publishes it */
	barrier_dmem_fence_full();

	vq->used_idx++;
	write16(vq, &vq->used->idx, vq->used_idx);

	return 0;
}

bool virtq_dev_notification_needed(struct virtq_dev *vq)
{
	/* the used index update has to be visible before the flags are read */
	barrier_dmem_fence_full();

	return (read16(vq, &vq->avail->flags) & VIRTQ_AVAIL_F_NO_INTERRUPT) == 0U;
}

bool virtq_dev_set_notify(struct virtq_dev *vq, bool enable)
{
	write16(vq, &vq->used->flags, enable ? 0U : VIRTQ_USED_F_NO_NOTIFY);
	if (!enable) {
		return false;
	}

	/* the flag has to be visible before the available index is read again */
	barrier_dmem_fence_full();

	return read16(vq, &vq->avail->idx) != vq->last_avail_idx;
}

bool virtq_dev_used_idx_changed(struct virtq_dev *vq)
{
	return read16(vq, &vq->used->idx) != vq->used_idx;
}
