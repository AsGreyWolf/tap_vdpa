/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef TAP_VDPA_UAPI_H
#define TAP_VDPA_UAPI_H

#include <linux/if.h>
#include <linux/ioctl.h>
#include <linux/types.h>

#define TAP_VDPA_CTL_DEVICE "/dev/tap-vdpa-ctl"

struct tap_vdpa_queue_req {
	char vdpa_name[IFNAMSIZ];
	__u16 queue_pair;
	__u16 reserved;
	__s32 tap_fd;
};

#define TAP_VDPA_IOC_MAGIC	'T'
#define TAP_VDPA_IOC_ATTACH_QUEUE \
	_IOW(TAP_VDPA_IOC_MAGIC, 0x01, struct tap_vdpa_queue_req)
#define TAP_VDPA_IOC_DETACH_QUEUE \
	_IOW(TAP_VDPA_IOC_MAGIC, 0x02, struct tap_vdpa_queue_req)

#endif /* TAP_VDPA_UAPI_H */
