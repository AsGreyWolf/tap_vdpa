// SPDX-License-Identifier: GPL-2.0-only
/* TAP file queues <-> vDPA virtqueues, with vdpa_sim as the vDPA core. */

#include <linux/capability.h>
#include <linux/etherdevice.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/if_arp.h>
#include <linux/if_tun.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/poll.h>
#include <linux/ptr_ring.h>
#include <linux/skbuff.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/vdpa.h>
#include <linux/virtio_net.h>
#include <linux/vringh.h>
#include <net/net_namespace.h>
#include <net/netlink.h>
#include <uapi/linux/vdpa.h>
#include <uapi/linux/virtio_ids.h>

#include "tap_vdpa_uapi.h"
#include "vdpasim_compat.h"

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0) || \
	LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
#error "tap_vdpa supports Linux 6.19 through 7.1"
#endif
#if !IS_REACHABLE(CONFIG_VDPA_SIM)
#error "tap_vdpa requires CONFIG_VDPA_SIM=m or y"
#endif
#if !IS_REACHABLE(CONFIG_TUN)
#error "tap_vdpa requires CONFIG_TUN=m or y"
#endif

#define TAP_VDPA_VERSION		"0.3.2"
#define TAP_VDPA_MAX_PAIRS		16U
#define TAP_VDPA_DEFAULT_PAIRS		4U
#define TAP_VDPA_BATCH			64U
#define TAP_VDPA_MAX_FRAME		65536U
#define TAP_VDPA_MAX_MTU		65500U
#define TAP_VDPA_MAX_VQS		(TAP_VDPA_MAX_PAIRS * 2U + 1U)
#define TAP_VDPA_FEATURES	(VDPASIM_FEATURES | \
	BIT_ULL(VIRTIO_NET_F_MAC) | BIT_ULL(VIRTIO_NET_F_STATUS) | \
	BIT_ULL(VIRTIO_NET_F_MTU) | BIT_ULL(VIRTIO_NET_F_MRG_RXBUF) | \
	BIT_ULL(VIRTIO_NET_F_CTRL_VQ) | \
	BIT_ULL(VIRTIO_NET_F_CTRL_MAC_ADDR) | BIT_ULL(VIRTIO_NET_F_MQ))

static unsigned int max_vq_pairs = TAP_VDPA_DEFAULT_PAIRS;
module_param(max_vq_pairs, uint, 0444);
MODULE_PARM_DESC(max_vq_pairs, "Default and maximum queue pairs per device");

struct tap_vdpa;

struct tap_vdpa_poll {
	poll_table table;
	wait_queue_entry_t wait;
	wait_queue_head_t *wqh;
	struct tap_vdpa *tvdpa;
	bool active;
};

struct tap_vdpa_pair {
	struct file *file;
	struct ptr_ring *ring;
	struct tap_vdpa_poll poll;
	void *pending;
};

struct tap_vdpa_vq_stats {
	atomic64_t packets;
	atomic64_t bytes;
	atomic64_t drops;
};

struct tap_vdpa {
	struct vdpasim sim;
	struct list_head list;
	struct net_device *tap;
	struct tap_vdpa_pair *pairs;
	struct tap_vdpa_vq_stats *stats;
	const struct vdpa_config_ops *base_config_ops;
	struct vdpa_config_ops *config_ops;
	void *buffer;
	u16 max_pairs;
	u16 active_pairs;
	bool listed;
};

static LIST_HEAD(tap_vdpa_devices);
static DEFINE_MUTEX(tap_vdpa_devices_lock);

static struct tap_vdpa *sim_to_tap(struct vdpasim *sim)
{
	return container_of(sim, struct tap_vdpa, sim);
}

static u16 tap_vdpa_ctrl_vq(const struct tap_vdpa *tvdpa)
{
	return tvdpa->max_pairs * 2U;
}

static u32 tap_vdpa_get_vq_group(struct vdpa_device *vdev, u16 index)
{
	return 0;
}

static size_t tap_vdpa_hdr_len(const struct vdpasim *sim)
{
	return sim->features & BIT_ULL(VIRTIO_NET_F_MRG_RXBUF) ?
		sizeof(struct virtio_net_hdr_v1) : sizeof(struct virtio_net_hdr);
}

static void tap_vdpa_complete(struct vdpasim_virtqueue *vq, size_t len)
{
	smp_wmb();
	vringh_complete_iotlb(&vq->vring, vq->head, len);
}

static void tap_vdpa_notify(struct vdpasim_virtqueue *vq)
{
	smp_wmb();
	local_bh_disable();
	if (vringh_need_notify_iotlb(&vq->vring) > 0)
		vringh_notify(&vq->vring);
	local_bh_enable();
}

static void tap_vdpa_tap_rx_add(struct tap_vdpa *tvdpa, unsigned int len)
{
	if (unlikely(!tvdpa->tap->tstats))
		return;
	local_bh_disable();
	dev_sw_netstats_rx_add(tvdpa->tap, len);
	local_bh_enable();
}

static void tap_vdpa_tap_tx_add(struct tap_vdpa *tvdpa, unsigned int len)
{
	if (unlikely(!tvdpa->tap->tstats))
		return;
	local_bh_disable();
	dev_sw_netstats_tx_add(tvdpa->tap, 1, len);
	local_bh_enable();
}

static int tap_vdpa_poll_wake(wait_queue_entry_t *wait, unsigned int mode,
			      int sync, void *key)
{
	struct tap_vdpa_poll *poll =
		container_of(wait, struct tap_vdpa_poll, wait);
	__poll_t mask = key ? key_to_poll(key) : 0;

	if (key && !(mask & (EPOLLIN | EPOLLRDNORM | EPOLLERR | EPOLLHUP)))
		return 0;
	vdpasim_schedule_work(&poll->tvdpa->sim);
	return 1;
}

static void tap_vdpa_poll_queue_proc(struct file *file,
				     wait_queue_head_t *wqh, poll_table *table)
{
	struct tap_vdpa_poll *poll =
		container_of(table, struct tap_vdpa_poll, table);

	if (poll->wqh)
		return;
	poll->wqh = wqh;
	add_wait_queue(wqh, &poll->wait);
}

static void tap_vdpa_poll_start(struct tap_vdpa_pair *pair,
				struct tap_vdpa *tvdpa)
{
	__poll_t mask;

	pair->poll.tvdpa = tvdpa;
	pair->poll.wqh = NULL;
	init_waitqueue_func_entry(&pair->poll.wait, tap_vdpa_poll_wake);
	init_poll_funcptr(&pair->poll.table, tap_vdpa_poll_queue_proc);
	mask = vfs_poll(pair->file, &pair->poll.table);
	pair->poll.active = true;
	if (mask & (EPOLLIN | EPOLLRDNORM | EPOLLERR | EPOLLHUP))
		vdpasim_schedule_work(&tvdpa->sim);
}

static void tap_vdpa_poll_stop(struct tap_vdpa_pair *pair)
{
	if (!pair->poll.active)
		return;
	if (pair->poll.wqh)
		remove_wait_queue(pair->poll.wqh, &pair->poll.wait);
	pair->poll.wqh = NULL;
	pair->poll.active = false;
}

static int tap_vdpa_skb_layout(const struct sk_buff *skb,
			       const unsigned char **mac, size_t *mac_len)
{
	size_t frame_len;

	*mac = NULL;
	*mac_len = 0;
	if (skb_mac_header_was_set(skb) && skb_mac_header(skb) < skb->data) {
		*mac = skb_mac_header(skb);
		*mac_len = skb->data - *mac;
		if (*mac_len > VLAN_ETH_HLEN)
			return -EINVAL;
	}
	frame_len = *mac_len + skb->len;
	if (frame_len > TAP_VDPA_MAX_FRAME)
		return -EMSGSIZE;
	return frame_len;
}

static int tap_vdpa_tx_one(struct tap_vdpa *tvdpa, u16 pair_index,
			   struct list_head *rx_list, bool *completed)
{
	struct vdpasim *sim = &tvdpa->sim;
	u16 index = pair_index * 2U + 1U;
	struct vdpasim_virtqueue *vq = &sim->vqs[index];
	struct tap_vdpa_vq_stats *stats = &tvdpa->stats[index];
	struct virtio_net_hdr_v1 hdr;
	struct sk_buff *skb;
	size_t hdr_len = tap_vdpa_hdr_len(sim), desc_len, frame_len;
	ssize_t read;
	int ret;

	*completed = false;
	ret = vringh_getdesc_iotlb(&vq->vring, &vq->out_iov, NULL,
				  &vq->head, GFP_ATOMIC);
	if (ret <= 0)
		return ret;
	desc_len = vringh_kiov_length(&vq->out_iov);
	if (unlikely(!netif_running(tvdpa->tap) ||
		     !netif_device_present(tvdpa->tap) ||
		     desc_len <= hdr_len || desc_len > TAP_VDPA_MAX_FRAME))
		goto drop;
	frame_len = desc_len - hdr_len;
	if (unlikely(frame_len < ETH_HLEN ||
		     frame_len > tvdpa->tap->mtu + ETH_HLEN + VLAN_HLEN))
		goto drop;
	read = vringh_iov_pull_iotlb(&vq->vring, &vq->out_iov,
				     &hdr, hdr_len);
	if (unlikely(read != hdr_len))
		goto drop;
	skb = alloc_skb(frame_len + NET_IP_ALIGN, GFP_ATOMIC);
	if (unlikely(!skb))
		goto drop;
	skb_reserve(skb, NET_IP_ALIGN);
	read = vringh_iov_pull_iotlb(&vq->vring, &vq->out_iov,
				     skb_put(skb, frame_len), frame_len);
	if (unlikely(read != frame_len)) {
		kfree_skb(skb);
		goto drop;
	}
	skb->dev = tvdpa->tap;
	skb->queue_mapping = pair_index;
	skb->ip_summed = CHECKSUM_NONE;
	skb->protocol = eth_type_trans(skb, tvdpa->tap);
	atomic64_inc(&stats->packets);
	atomic64_add(frame_len, &stats->bytes);
	tap_vdpa_tap_rx_add(tvdpa, frame_len);
	list_add_tail(&skb->list, rx_list);
	tap_vdpa_complete(vq, 0);
	*completed = true;
	return 1;
drop:
	atomic64_inc(&stats->drops);
	tap_vdpa_complete(vq, 0);
	*completed = true;
	return 1;
}

static int tap_vdpa_rx_one(struct tap_vdpa *tvdpa, u16 pair_index,
			   bool *completed)
{
	struct vdpasim *sim = &tvdpa->sim;
	struct tap_vdpa_pair *pair = &tvdpa->pairs[pair_index];
	u16 index = pair_index * 2U;
	struct vdpasim_virtqueue *vq = &sim->vqs[index];
	struct tap_vdpa_vq_stats *stats = &tvdpa->stats[index];
	struct virtio_net_hdr_v1 hdr = {};
	const unsigned char *mac;
	struct sk_buff *skb;
	size_t hdr_len = tap_vdpa_hdr_len(sim), writable, mac_len, used = 0;
	ssize_t write, n;
	int ret, frame_len;

	*completed = false;
	if (!pair->ring)
		return 0;
	if (!pair->pending)
		pair->pending = ptr_ring_consume_bh(pair->ring);
	if (!pair->pending)
		return 0;
	if (unlikely(tun_is_xdp_frame(pair->pending))) {
		tun_ptr_free(pair->pending);
		pair->pending = NULL;
		atomic64_inc(&stats->drops);
		return 1;
	}
	ret = vringh_getdesc_iotlb(&vq->vring, NULL, &vq->in_iov,
				  &vq->head, GFP_ATOMIC);
	if (ret <= 0)
		return ret;
	skb = pair->pending;
	pair->pending = NULL;
	if (sim->features & BIT_ULL(VIRTIO_NET_F_MRG_RXBUF))
		hdr.num_buffers = tap_vdpa_cpu_to_virtio16(sim, 1);
	frame_len = tap_vdpa_skb_layout(skb, &mac, &mac_len);
	writable = vringh_kiov_length(&vq->in_iov);
	if (unlikely(frame_len < ETH_HLEN ||
		     frame_len > TAP_VDPA_MAX_FRAME - hdr_len ||
		     frame_len > tvdpa->tap->mtu + ETH_HLEN + VLAN_HLEN ||
		     writable < hdr_len + frame_len)) {
		atomic64_inc(&stats->drops);
		tap_vdpa_complete(vq, 0);
		*completed = true;
		kfree_skb(skb);
		return 1;
	}

	if (likely(!skb_is_nonlinear(skb))) {
		n = vringh_iov_push_iotlb(&vq->vring, &vq->in_iov,
					  &hdr, hdr_len);
		if (unlikely(n != hdr_len))
			goto write_error;
		used += n;
		if (mac_len) {
			n = vringh_iov_push_iotlb(&vq->vring, &vq->in_iov,
						  mac, mac_len);
			if (unlikely(n != mac_len))
				goto write_error;
			used += n;
		}
		n = vringh_iov_push_iotlb(&vq->vring, &vq->in_iov,
					  skb->data, skb->len);
		if (unlikely(n != skb->len))
			goto write_error;
		used += n;
		write = used;
	} else {
		memcpy(tvdpa->buffer, &hdr, hdr_len);
		if (mac_len)
			memcpy(tvdpa->buffer + hdr_len, mac, mac_len);
		if (skb_copy_bits(skb, 0,
				  tvdpa->buffer + hdr_len + mac_len,
				  skb->len))
			goto write_error;
		write = vringh_iov_push_iotlb(&vq->vring, &vq->in_iov,
					      tvdpa->buffer,
					      hdr_len + frame_len);
		if (unlikely(write != hdr_len + frame_len))
			goto write_error;
	}
	if (unlikely(write != hdr_len + frame_len))
		goto write_error;
	atomic64_inc(&stats->packets);
	atomic64_add(frame_len, &stats->bytes);
	tap_vdpa_tap_tx_add(tvdpa, frame_len);
	tap_vdpa_complete(vq, write);
	*completed = true;
	kfree_skb(skb);
	return 1;

write_error:
	atomic64_inc(&stats->drops);
	tap_vdpa_complete(vq, 0);
	*completed = true;
	kfree_skb(skb);
	return 1;
}

static int tap_vdpa_ctrl_one(struct tap_vdpa *tvdpa, bool *completed)
{
	struct vdpasim *sim = &tvdpa->sim;
	u16 index = tap_vdpa_ctrl_vq(tvdpa);
	struct vdpasim_virtqueue *vq = &sim->vqs[index];
	struct tap_vdpa_vq_stats *stats = &tvdpa->stats[index];
	struct virtio_net_config *config = sim->config;
	struct virtio_net_ctrl_hdr ctrl;
	virtio_net_ctrl_ack ack = VIRTIO_NET_ERR;
	ssize_t n;
	int ret;

	*completed = false;
	ret = vringh_getdesc_iotlb(&vq->vring, &vq->out_iov, &vq->in_iov,
				  &vq->head, GFP_ATOMIC);
	if (ret <= 0)
		return ret;
	n = vringh_iov_pull_iotlb(&vq->vring, &vq->out_iov, &ctrl,
				  sizeof(ctrl));
	if (n != sizeof(ctrl))
		goto reply;
	if (ctrl.class == VIRTIO_NET_CTRL_MQ &&
	    ctrl.cmd == VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET) {
		struct virtio_net_ctrl_mq mq;
		u16 pairs;

		n = vringh_iov_pull_iotlb(&vq->vring, &vq->out_iov, &mq,
					  sizeof(mq));
		if (n != sizeof(mq))
			goto reply;
		pairs = __virtio16_to_cpu(tap_vdpa_is_little_endian(sim),
					  mq.virtqueue_pairs);
		if (!pairs || pairs > tvdpa->max_pairs)
			goto reply;
		tvdpa->active_pairs = pairs;
		ack = VIRTIO_NET_OK;
	} else if (ctrl.class == VIRTIO_NET_CTRL_MAC &&
		   ctrl.cmd == VIRTIO_NET_CTRL_MAC_ADDR_SET) {
		u8 mac[ETH_ALEN];

		n = vringh_iov_pull_iotlb(&vq->vring, &vq->out_iov, mac,
					  sizeof(mac));
		if (n != sizeof(mac) || !is_valid_ether_addr(mac))
			goto reply;
		ether_addr_copy(config->mac, mac);
		sim->generation++;
		ack = VIRTIO_NET_OK;
	}
reply:
	n = vringh_iov_push_iotlb(&vq->vring, &vq->in_iov, &ack,
				  sizeof(ack));
	if (n != sizeof(ack)) {
		atomic64_inc(&stats->drops);
		n = 0;
	} else {
		atomic64_inc(&stats->packets);
		atomic64_add(sizeof(ack), &stats->bytes);
	}
	tap_vdpa_complete(vq, n);
	*completed = true;
	return 1;
}

static unsigned int tap_vdpa_run_data(struct tap_vdpa *tvdpa, u16 pair,
				      bool receive,
				      struct list_head *rx_list)
{
	u16 index = pair * 2U + (receive ? 0U : 1U);
	struct vdpasim_virtqueue *vq = &tvdpa->sim.vqs[index];
	unsigned int done = 0, completions = 0;
	bool completed;
	int ret;

	if (!vq->ready)
		return 0;
	while (done < TAP_VDPA_BATCH) {
		ret = receive ? tap_vdpa_rx_one(tvdpa, pair, &completed) :
			tap_vdpa_tx_one(tvdpa, pair, rx_list, &completed);
		if (ret <= 0)
			break;
		done++;
		completions += completed;
	}
	if (completions)
		tap_vdpa_notify(vq);
	return done;
}

static unsigned int tap_vdpa_run_ctrl(struct tap_vdpa *tvdpa)
{
	struct vdpasim_virtqueue *vq =
		&tvdpa->sim.vqs[tap_vdpa_ctrl_vq(tvdpa)];
	unsigned int done = 0, completions = 0;
	bool completed;
	int ret;

	if (!vq->ready)
		return 0;
	while (done < TAP_VDPA_BATCH) {
		ret = tap_vdpa_ctrl_one(tvdpa, &completed);
		if (ret <= 0)
			break;
		done++;
		completions += completed;
	}
	if (completions)
		tap_vdpa_notify(vq);
	return done;
}

static void tap_vdpa_work(struct vdpasim *sim)
{
	struct tap_vdpa *tvdpa = sim_to_tap(sim);
	LIST_HEAD(rx_list);
	bool reschedule = false;
	u16 pair;

	mutex_lock(&sim->mutex);
	if (!sim->running || !(sim->status & VIRTIO_CONFIG_S_DRIVER_OK))
		goto unlock;
	for (pair = 0; pair < tvdpa->active_pairs; pair++) {
		if (tap_vdpa_run_data(tvdpa, pair, false, &rx_list) ==
		    TAP_VDPA_BATCH)
			reschedule = true;
		if (tap_vdpa_run_data(tvdpa, pair, true, &rx_list) ==
		    TAP_VDPA_BATCH)
			reschedule = true;
	}
	if (tap_vdpa_run_ctrl(tvdpa) == TAP_VDPA_BATCH)
		reschedule = true;
unlock:
	mutex_unlock(&sim->mutex);
	if (!list_empty(&rx_list)) {
		local_bh_disable();
		netif_receive_skb_list(&rx_list);
		local_bh_enable();
	}
	if (reschedule)
		vdpasim_schedule_work(sim);
}

static void tap_vdpa_get_config(struct vdpasim *sim, void *config)
{
	struct virtio_net_config *net_config = config;

	net_config->status = tap_vdpa_cpu_to_virtio16(sim,
						     VIRTIO_NET_S_LINK_UP);
}

static int tap_vdpa_put_stat(struct sk_buff *msg, const char *name, u64 value)
{
	if (nla_put_string(msg, VDPA_ATTR_DEV_VENDOR_ATTR_NAME, name) ||
	    nla_put_u64_64bit(msg, VDPA_ATTR_DEV_VENDOR_ATTR_VALUE, value,
			     VDPA_ATTR_PAD))
		return -EMSGSIZE;
	return 0;
}

static int tap_vdpa_get_stats(struct vdpasim *sim, u16 index,
			      struct sk_buff *msg,
			      struct netlink_ext_ack *extack)
{
	struct tap_vdpa *tvdpa = sim_to_tap(sim);
	struct tap_vdpa_vq_stats *stats;

	if (index > tap_vdpa_ctrl_vq(tvdpa)) {
		NL_SET_ERR_MSG_MOD(extack, "virtqueue index is out of range");
		return -EINVAL;
	}
	stats = &tvdpa->stats[index];
	if (tap_vdpa_put_stat(msg, "packets",
			       atomic64_read(&stats->packets)) ||
	    tap_vdpa_put_stat(msg, "bytes", atomic64_read(&stats->bytes)) ||
	    tap_vdpa_put_stat(msg, "drops", atomic64_read(&stats->drops)))
		return -EMSGSIZE;
	return 0;
}

static void tap_vdpa_detach_pair(struct tap_vdpa *tvdpa, u16 index)
{
	struct tap_vdpa_pair *pair = &tvdpa->pairs[index];
	struct file *file;
	void *pending;

	tap_vdpa_poll_stop(pair);
	mutex_lock(&tvdpa->sim.mutex);
	file = pair->file;
	pending = pair->pending;
	pair->file = NULL;
	pair->ring = NULL;
	pair->pending = NULL;
	mutex_unlock(&tvdpa->sim.mutex);
	if (pending)
		tun_ptr_free(pending);
	if (file)
		fput(file);
}

static int tap_vdpa_attach_pair(struct tap_vdpa *tvdpa, u16 index,
				int tap_fd)
{
	struct tap_vdpa_pair *pair = &tvdpa->pairs[index];
	struct ptr_ring *ring;
	struct socket *socket;
	struct file *tap_file;
	struct fd fd;
	int ret = 0;

	fd = fdget(tap_fd);
	if (fd_empty(fd))
		return -EBADF;
	tap_file = fd_file(fd);
	socket = tun_get_socket(tap_file);
	if (IS_ERR(socket)) {
		ret = PTR_ERR(socket);
		goto put_fd;
	}
	ring = tun_get_tx_ring(tap_file);
	if (IS_ERR(ring)) {
		ret = PTR_ERR(ring);
		goto put_fd;
	}
	get_file(tap_file);
	mutex_lock(&tvdpa->sim.mutex);
	if (pair->file) {
		ret = -EBUSY;
	} else {
		pair->file = tap_file;
		pair->ring = ring;
	}
	mutex_unlock(&tvdpa->sim.mutex);
	if (ret) {
		fput(tap_file);
		goto put_fd;
	}
	tap_vdpa_poll_start(pair, tvdpa);
	pr_info("%s: attached TAP queue pair %u\n",
		dev_name(&tvdpa->sim.vdpa.dev), index);
put_fd:
	fdput(fd);
	return ret;
}

static struct tap_vdpa *tap_vdpa_find_locked(const char *name)
{
	struct tap_vdpa *tvdpa;

	list_for_each_entry(tvdpa, &tap_vdpa_devices, list)
		if (!strcmp(dev_name(&tvdpa->sim.vdpa.dev), name))
			return tvdpa;
	return NULL;
}

static long tap_vdpa_ctl_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	struct tap_vdpa_queue_req req;
	struct tap_vdpa *tvdpa;
	long ret;

	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	if (cmd != TAP_VDPA_IOC_ATTACH_QUEUE &&
	    cmd != TAP_VDPA_IOC_DETACH_QUEUE)
		return -ENOTTY;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (!memchr(req.vdpa_name, '\0', sizeof(req.vdpa_name)))
		return -EINVAL;

	mutex_lock(&tap_vdpa_devices_lock);
	tvdpa = tap_vdpa_find_locked(req.vdpa_name);
	if (!tvdpa) {
		ret = -ENODEV;
		goto unlock;
	}
	if (req.queue_pair >= tvdpa->max_pairs) {
		ret = -ERANGE;
		goto unlock;
	}
	if (cmd == TAP_VDPA_IOC_ATTACH_QUEUE) {
		ret = tap_vdpa_attach_pair(tvdpa, req.queue_pair, req.tap_fd);
	} else if (!tvdpa->pairs[req.queue_pair].file) {
		ret = -ENOENT;
	} else {
		tap_vdpa_detach_pair(tvdpa, req.queue_pair);
		ret = 0;
	}
unlock:
	mutex_unlock(&tap_vdpa_devices_lock);
	return ret;
}

static const struct file_operations tap_vdpa_ctl_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = tap_vdpa_ctl_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = tap_vdpa_ctl_ioctl,
#endif
	.llseek = noop_llseek,
};

static struct miscdevice tap_vdpa_ctl_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "tap-vdpa-ctl",
	.fops = &tap_vdpa_ctl_fops,
	.mode = 0600,
};

static void tap_vdpa_free(struct vdpasim *sim)
{
	struct tap_vdpa *tvdpa = sim_to_tap(sim);
	u16 pair;

	if (tvdpa->pairs)
		for (pair = 0; pair < tvdpa->max_pairs; pair++)
			tap_vdpa_detach_pair(tvdpa, pair);
	if (tvdpa->tap)
		dev_put(tvdpa->tap);
	if (tvdpa->config_ops) {
		sim->vdpa.config = tvdpa->base_config_ops;
		kfree(tvdpa->config_ops);
	}
	kfree(tvdpa->stats);
	kfree(tvdpa->pairs);
	kvfree(tvdpa->buffer);
}

static void tap_vdpa_setup_config(struct tap_vdpa *tvdpa,
				  const struct vdpa_dev_set_config *config)
{
	struct vdpasim *sim = &tvdpa->sim;
	struct virtio_net_config *net_config = sim->config;
	u16 mtu = tvdpa->tap->mtu;

	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) {
		ether_addr_copy(net_config->mac, config->net.mac);
	} else {
		do {
			eth_random_addr(net_config->mac);
		} while (ether_addr_equal(net_config->mac,
					  tvdpa->tap->dev_addr));
	}
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU))
		mtu = config->net.mtu;
	net_config->mtu = tap_vdpa_cpu_to_virtio16(sim, mtu);
	net_config->max_virtqueue_pairs =
		tap_vdpa_cpu_to_virtio16(sim, tvdpa->max_pairs);
}

static int tap_vdpa_dev_add(struct vdpa_mgmt_dev *mdev, const char *name,
			    const struct vdpa_dev_set_config *config)
{
	struct vdpasim_dev_attr attr = {};
	struct net_device *tap;
	struct tap_vdpa *tvdpa;
	struct vdpasim *sim;
	u16 pairs;
	int nvqs, ret;

	if (strlen(name) >= IFNAMSIZ)
		return -ENAMETOOLONG;
	if ((config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) &&
	    !is_valid_ether_addr(config->net.mac))
		return -EADDRNOTAVAIL;
	if ((config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU)) &&
	    (config->net.mtu < ETH_MIN_MTU ||
	     config->net.mtu > TAP_VDPA_MAX_MTU))
		return -EINVAL;
	pairs = max_vq_pairs;
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MAX_VQP))
		pairs = config->net.max_vq_pairs;
	if (!pairs || pairs > max_vq_pairs || pairs > TAP_VDPA_MAX_PAIRS)
		return -ERANGE;
	nvqs = pairs * 2U + 1U;

	rtnl_lock();
	tap = dev_get_by_name(&init_net, name);
	rtnl_unlock();
	if (!tap)
		return -ENODEV;
	if (tap->type != ARPHRD_ETHER) {
		ret = -EINVAL;
		goto put_tap;
	}

	attr.mgmt_dev = mdev;
	attr.name = name;
	attr.supported_features = TAP_VDPA_FEATURES;
	attr.alloc_size = sizeof(struct tap_vdpa);
	attr.config_size = sizeof(struct virtio_net_config);
	attr.nvqs = nvqs;
	attr.id = VIRTIO_ID_NET;
	attr.ngroups = 1;
	attr.nas = 1;
	attr.work_fn = tap_vdpa_work;
	attr.get_config = tap_vdpa_get_config;
	attr.get_stats = tap_vdpa_get_stats;
	attr.free = tap_vdpa_free;
	sim = vdpasim_create(&attr, config);
	if (IS_ERR(sim)) {
		ret = PTR_ERR(sim);
		goto put_tap;
	}

	tvdpa = sim_to_tap(sim);
	INIT_LIST_HEAD(&tvdpa->list);
	tvdpa->tap = tap;
	tvdpa->max_pairs = pairs;
	tvdpa->active_pairs = 1;
	tvdpa->base_config_ops = sim->vdpa.config;
	tvdpa->config_ops = kmemdup(sim->vdpa.config,
				    sizeof(*tvdpa->config_ops), GFP_KERNEL);
	tvdpa->pairs = kcalloc(pairs, sizeof(*tvdpa->pairs), GFP_KERNEL);
	tvdpa->stats = kcalloc(nvqs, sizeof(*tvdpa->stats), GFP_KERNEL);
	tvdpa->buffer = kvmalloc(TAP_VDPA_MAX_FRAME, GFP_KERNEL);
	if (!tvdpa->config_ops || !tvdpa->pairs || !tvdpa->stats ||
	    !tvdpa->buffer) {
		ret = -ENOMEM;
		goto put_sim;
	}
	tvdpa->config_ops->get_vq_group = tap_vdpa_get_vq_group;
	tvdpa->config_ops->get_vq_desc_group = tap_vdpa_get_vq_group;
	sim->vdpa.config = tvdpa->config_ops;
	tap_vdpa_setup_config(tvdpa, config);
	ret = _vdpa_register_device(&sim->vdpa, nvqs);
	if (ret)
		goto put_sim;
	mutex_lock(&tap_vdpa_devices_lock);
	list_add_tail(&tvdpa->list, &tap_vdpa_devices);
	tvdpa->listed = true;
	mutex_unlock(&tap_vdpa_devices_lock);
	return 0;

put_sim:
	put_device(&sim->vdpa.dev);
	return ret;
put_tap:
	dev_put(tap);
	return ret;
}

static void tap_vdpa_dev_del(struct vdpa_mgmt_dev *mdev,
			     struct vdpa_device *vdev)
{
	struct vdpasim *sim = container_of(vdev, struct vdpasim, vdpa);
	struct tap_vdpa *tvdpa = sim_to_tap(sim);
	u16 pair;

	mutex_lock(&tap_vdpa_devices_lock);
	if (tvdpa->listed) {
		list_del_init(&tvdpa->list);
		tvdpa->listed = false;
	}
	for (pair = 0; pair < tvdpa->max_pairs; pair++)
		tap_vdpa_detach_pair(tvdpa, pair);
	mutex_unlock(&tap_vdpa_devices_lock);
	_vdpa_unregister_device(vdev);
}

static int tap_vdpa_dev_set_attr(struct vdpa_mgmt_dev *mdev,
				 struct vdpa_device *vdev,
				 const struct vdpa_dev_set_config *config)
{
	struct vdpasim *sim = container_of(vdev, struct vdpasim, vdpa);
	struct virtio_net_config *net_config = sim->config;
	bool changed = false;

	if ((config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) &&
	    !is_valid_ether_addr(config->net.mac))
		return -EADDRNOTAVAIL;
	if ((config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU)) &&
	    (config->net.mtu < ETH_MIN_MTU ||
	     config->net.mtu > TAP_VDPA_MAX_MTU))
		return -EINVAL;
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MAX_VQP))
		return -EOPNOTSUPP;
	mutex_lock(&sim->mutex);
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) {
		ether_addr_copy(net_config->mac, config->net.mac);
		changed = true;
	}
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU)) {
		net_config->mtu = tap_vdpa_cpu_to_virtio16(sim, config->net.mtu);
		changed = true;
	}
	if (changed)
		sim->generation++;
	mutex_unlock(&sim->mutex);
	return changed ? 0 : -EOPNOTSUPP;
}

static const struct vdpa_mgmtdev_ops tap_vdpa_mgmt_ops = {
	.dev_add = tap_vdpa_dev_add,
	.dev_del = tap_vdpa_dev_del,
	.dev_set_attr = tap_vdpa_dev_set_attr,
};

static struct virtio_device_id tap_vdpa_id_table[] = {
	{ VIRTIO_ID_NET, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static void tap_vdpa_parent_release(struct device *dev)
{
}

static struct device tap_vdpa_parent = {
	.init_name = "tap_vdpa",
	.release = tap_vdpa_parent_release,
};

static struct vdpa_mgmt_dev tap_vdpa_mgmtdev = {
	.device = &tap_vdpa_parent,
	.ops = &tap_vdpa_mgmt_ops,
	.id_table = tap_vdpa_id_table,
	.config_attr_mask = BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR) |
			    BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU) |
			    BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MAX_VQP) |
			    BIT_ULL(VDPA_ATTR_DEV_FEATURES),
	.supported_features = TAP_VDPA_FEATURES,
	.max_supported_vqs = TAP_VDPA_MAX_VQS,
};

static int __init tap_vdpa_init(void)
{
	int ret;

	if (!max_vq_pairs || max_vq_pairs > TAP_VDPA_MAX_PAIRS)
		return -EINVAL;
	ret = misc_register(&tap_vdpa_ctl_device);
	if (ret)
		return ret;
	ret = device_register(&tap_vdpa_parent);
	if (ret) {
		put_device(&tap_vdpa_parent);
		goto deregister_misc;
	}
	ret = vdpa_mgmtdev_register(&tap_vdpa_mgmtdev);
	if (ret)
		goto unregister_parent;
	pr_info("registered TAP-backed multiqueue vDPA management device\n");
	return 0;

unregister_parent:
	device_unregister(&tap_vdpa_parent);
deregister_misc:
	misc_deregister(&tap_vdpa_ctl_device);
	return ret;
}

static void __exit tap_vdpa_exit(void)
{
	vdpa_mgmtdev_unregister(&tap_vdpa_mgmtdev);
	device_unregister(&tap_vdpa_parent);
	misc_deregister(&tap_vdpa_ctl_device);
}

module_init(tap_vdpa_init);
module_exit(tap_vdpa_exit);

MODULE_VERSION(TAP_VDPA_VERSION);
MODULE_AUTHOR("OpenAI");
MODULE_DESCRIPTION("TAP-backed multiqueue vDPA network management device");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: tun vdpa_sim vhost_vdpa");
