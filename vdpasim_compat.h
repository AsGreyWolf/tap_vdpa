/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Private vdpa_sim definitions shared by Linux 6.19 through 7.1.
 *
 * Copyright (c) 2020, Red Hat Inc. All rights reserved.
 * This layout is derived from drivers/vdpa/vdpa_sim/vdpa_sim.h.
 */

#ifndef TAP_VDPA_VDPASIM_COMPAT_H
#define TAP_VDPA_VDPASIM_COMPAT_H

#include <linux/kthread.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/vdpa.h>
#include <linux/vhost_iotlb.h>
#include <linux/virtio_byteorder.h>
#include <linux/vringh.h>
#include <uapi/linux/virtio_config.h>

#define VDPASIM_FEATURES	((1ULL << VIRTIO_F_ANY_LAYOUT) | \
				 (1ULL << VIRTIO_F_VERSION_1) | \
				 (1ULL << VIRTIO_F_ACCESS_PLATFORM))

struct vdpasim;

struct vdpasim_virtqueue {
	struct vringh vring;
	struct vringh_kiov in_iov;
	struct vringh_kiov out_iov;
	unsigned short head;
	bool ready;
	u64 desc_addr;
	u64 device_addr;
	u64 driver_addr;
	u32 num;
	void *private;
	irqreturn_t (*cb)(void *data);
};

struct vdpasim_dev_attr {
	struct vdpa_mgmt_dev *mgmt_dev;
	const char *name;
	u64 supported_features;
	size_t alloc_size;
	size_t config_size;
	int nvqs;
	u32 id;
	u32 ngroups;
	u32 nas;

	void (*work_fn)(struct vdpasim *vdpasim);
	void (*get_config)(struct vdpasim *vdpasim, void *config);
	void (*set_config)(struct vdpasim *vdpasim, const void *config);
	int (*get_stats)(struct vdpasim *vdpasim, u16 idx,
			 struct sk_buff *msg,
			 struct netlink_ext_ack *extack);
	void (*free)(struct vdpasim *vdpasim);
};

struct vdpasim {
	struct vdpa_device vdpa;
	struct vdpasim_virtqueue *vqs;
	struct kthread_worker *worker;
	struct kthread_work work;
	struct mm_struct *mm_bound;
	struct vdpasim_dev_attr dev_attr;
	struct mutex mutex;
	void *config;
	struct vhost_iotlb *iommu;
	bool *iommu_pt;
	u32 status;
	u32 generation;
	u64 features;
	u32 groups;
	bool running;
	bool pending_kick;
	spinlock_t iommu_lock;
};

struct vdpasim *vdpasim_create(struct vdpasim_dev_attr *attr,
			       const struct vdpa_dev_set_config *config);
void vdpasim_schedule_work(struct vdpasim *vdpasim);

static inline bool tap_vdpa_is_little_endian(struct vdpasim *vdpasim)
{
	return virtio_legacy_is_little_endian() ||
	       (vdpasim->features & BIT_ULL(VIRTIO_F_VERSION_1));
}

static inline __virtio16 tap_vdpa_cpu_to_virtio16(struct vdpasim *vdpasim,
						   u16 value)
{
	return __cpu_to_virtio16(tap_vdpa_is_little_endian(vdpasim), value);
}

#endif /* TAP_VDPA_VDPASIM_COMPAT_H */
