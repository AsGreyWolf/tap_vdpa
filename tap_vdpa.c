// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host-netdev-backed vDPA management device.
 *
 * Each vDPA device owns a same-named Ethernet netdevice. Host netdevice TX
 * becomes vDPA RX, and vDPA TX is injected into the host netdevice RX path.
 */

#include <linux/etherdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/version.h>
#include <linux/vdpa.h>
#include <linux/virtio_net.h>
#include <linux/vringh.h>
#include <net/netlink.h>
#include <uapi/linux/vdpa.h>
#include <uapi/linux/virtio_ids.h>

#include "vdpasim_compat.h"

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0) || \
	LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
#error "tap_vdpa supports Linux 6.19 through 7.1"
#endif

#if !IS_REACHABLE(CONFIG_VDPA_SIM)
#error "tap_vdpa requires CONFIG_VDPA_SIM=m or y"
#endif

#define TAP_VDPA_VERSION	"0.2.0"
#define TAP_VDPA_VQ_COUNT	2
#define TAP_VDPA_MAX_FRAME	65536U
#define TAP_VDPA_MAX_MTU	65500U
#define TAP_VDPA_DEFAULT_RX_LIMIT 1024U

#define TAP_VDPA_FEATURES	(VDPASIM_FEATURES | \
				 BIT_ULL(VIRTIO_NET_F_MAC) | \
				 BIT_ULL(VIRTIO_NET_F_STATUS) | \
				 BIT_ULL(VIRTIO_NET_F_MTU))

static unsigned int rx_queue_limit = TAP_VDPA_DEFAULT_RX_LIMIT;
module_param(rx_queue_limit, uint, 0644);
MODULE_PARM_DESC(rx_queue_limit,
		 "Maximum host packets queued while vDPA RX has no buffers");

struct tap_vdpa {
	struct vdpasim sim;
	struct net_device *netdev;
	struct sk_buff_head rx_queue;
	void *buffer;
	bool netdev_registered;
	atomic64_t rx_packets;
	atomic64_t rx_bytes;
	atomic64_t rx_drops;
	atomic64_t tx_packets;
	atomic64_t tx_bytes;
	atomic64_t tx_drops;
};

struct tap_vdpa_netdev_priv {
	struct tap_vdpa *tvdpa;
};

static struct tap_vdpa *sim_to_tap(struct vdpasim *sim)
{
	return container_of(sim, struct tap_vdpa, sim);
}

static size_t tap_vdpa_hdr_len(const struct vdpasim *sim)
{
	if (sim->features & BIT_ULL(VIRTIO_F_VERSION_1))
		return sizeof(struct virtio_net_hdr_v1);

	return sizeof(struct virtio_net_hdr);
}

static void tap_vdpa_complete(struct vdpasim_virtqueue *vq, size_t len)
{
	/* Publish packet data before advancing the used index. */
	smp_wmb();
	vringh_complete_iotlb(&vq->vring, vq->head, len);
	/* Publish the used index before raising the interrupt. */
	smp_wmb();

	local_bh_disable();
	if (vringh_need_notify_iotlb(&vq->vring) > 0)
		vringh_notify(&vq->vring);
	local_bh_enable();
}

static netdev_tx_t tap_vdpa_netdev_xmit(struct sk_buff *skb,
					struct net_device *dev)
{
	struct tap_vdpa_netdev_priv *priv = netdev_priv(dev);
	struct tap_vdpa *tvdpa = priv->tvdpa;

	if (unlikely(skb_queue_len(&tvdpa->rx_queue) >= rx_queue_limit)) {
		atomic64_inc(&tvdpa->rx_drops);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	skb_orphan(skb);
	skb_queue_tail(&tvdpa->rx_queue, skb);
	vdpasim_schedule_work(&tvdpa->sim);

	return NETDEV_TX_OK;
}

static int tap_vdpa_netdev_open(struct net_device *dev)
{
	netif_carrier_on(dev);
	netif_start_queue(dev);
	return 0;
}

static int tap_vdpa_netdev_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	netif_carrier_off(dev);
	return 0;
}

static int tap_vdpa_netdev_change_mtu(struct net_device *dev, int new_mtu)
{
	struct tap_vdpa_netdev_priv *priv = netdev_priv(dev);
	struct vdpasim *sim = &priv->tvdpa->sim;
	struct virtio_net_config *net_config = sim->config;

	if (new_mtu < dev->min_mtu || new_mtu > dev->max_mtu)
		return -EINVAL;

	mutex_lock(&sim->mutex);
	WRITE_ONCE(dev->mtu, new_mtu);
	net_config->mtu = tap_vdpa_cpu_to_virtio16(sim, new_mtu);
	sim->generation++;
	mutex_unlock(&sim->mutex);
	return 0;
}

static void tap_vdpa_netdev_get_stats64(struct net_device *dev,
					struct rtnl_link_stats64 *stats)
{
	struct tap_vdpa_netdev_priv *priv = netdev_priv(dev);
	struct tap_vdpa *tvdpa = priv->tvdpa;

	stats->rx_packets = atomic64_read(&tvdpa->tx_packets);
	stats->rx_bytes = atomic64_read(&tvdpa->tx_bytes);
	stats->rx_dropped = atomic64_read(&tvdpa->tx_drops);
	stats->tx_packets = atomic64_read(&tvdpa->rx_packets);
	stats->tx_bytes = atomic64_read(&tvdpa->rx_bytes);
	stats->tx_dropped = atomic64_read(&tvdpa->rx_drops);
}

static const struct net_device_ops tap_vdpa_netdev_ops = {
	.ndo_open = tap_vdpa_netdev_open,
	.ndo_stop = tap_vdpa_netdev_stop,
	.ndo_start_xmit = tap_vdpa_netdev_xmit,
	.ndo_change_mtu = tap_vdpa_netdev_change_mtu,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_get_stats64 = tap_vdpa_netdev_get_stats64,
};

static void tap_vdpa_unregister_netdev(struct tap_vdpa *tvdpa)
{
	if (!tvdpa->netdev_registered)
		return;

	unregister_netdev(tvdpa->netdev);
	tvdpa->netdev_registered = false;
}

static int tap_vdpa_tx_one(struct tap_vdpa *tvdpa,
			   struct vdpasim_virtqueue *txq)
{
	struct vdpasim *sim = &tvdpa->sim;
	struct sk_buff *skb;
	size_t hdr_len = tap_vdpa_hdr_len(sim);
	size_t desc_len, frame_len;
	ssize_t read;
	int err;

	err = vringh_getdesc_iotlb(&txq->vring, &txq->out_iov, NULL,
				   &txq->head, GFP_ATOMIC);
	if (err <= 0)
		return err;

	desc_len = vringh_kiov_length(&txq->out_iov);
	if (unlikely(!netif_device_present(tvdpa->netdev) ||
		     desc_len <= hdr_len || desc_len > TAP_VDPA_MAX_FRAME))
		goto drop;

	read = vringh_iov_pull_iotlb(&txq->vring, &txq->out_iov,
				     tvdpa->buffer, desc_len);
	if (unlikely(read != desc_len))
		goto drop;

	frame_len = desc_len - hdr_len;
	if (unlikely(frame_len < ETH_HLEN ||
		     frame_len > tvdpa->netdev->mtu + ETH_HLEN + VLAN_HLEN))
		goto drop;

	skb = alloc_skb(frame_len + NET_IP_ALIGN, GFP_ATOMIC);
	if (unlikely(!skb))
		goto drop;

	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, tvdpa->buffer + hdr_len, frame_len);
	skb->dev = tvdpa->netdev;
	skb->ip_summed = CHECKSUM_NONE;
	skb->protocol = eth_type_trans(skb, tvdpa->netdev);

	atomic64_inc(&tvdpa->tx_packets);
	atomic64_add(frame_len, &tvdpa->tx_bytes);
	netif_rx(skb);
	tap_vdpa_complete(txq, 0);
	return 1;

drop:
	atomic64_inc(&tvdpa->tx_drops);
	tap_vdpa_complete(txq, 0);
	return 1;
}

static int tap_vdpa_skb_frame(const struct sk_buff *skb, void *dst,
			      size_t capacity)
{
	const unsigned char *mac = NULL;
	size_t mac_len = 0;
	size_t frame_len;

	if (skb_mac_header_was_set(skb) && skb_mac_header(skb) < skb->data) {
		mac = skb_mac_header(skb);
		mac_len = skb->data - mac;
		if (mac_len > VLAN_ETH_HLEN)
			return -EINVAL;
	}

	frame_len = mac_len + skb->len;
	if (frame_len > capacity)
		return -EMSGSIZE;

	if (mac_len)
		memcpy(dst, mac, mac_len);
	if (skb_copy_bits(skb, 0, dst + mac_len, skb->len))
		return -EFAULT;

	return frame_len;
}

static int tap_vdpa_rx_one(struct tap_vdpa *tvdpa,
			   struct vdpasim_virtqueue *rxq)
{
	struct vdpasim *sim = &tvdpa->sim;
	struct virtio_net_hdr_v1 *hdr = tvdpa->buffer;
	struct sk_buff *skb;
	size_t hdr_len = tap_vdpa_hdr_len(sim);
	size_t writable;
	ssize_t write;
	int err, frame_len;

	if (skb_queue_empty(&tvdpa->rx_queue))
		return 0;

	err = vringh_getdesc_iotlb(&rxq->vring, NULL, &rxq->in_iov,
				   &rxq->head, GFP_ATOMIC);
	if (err <= 0)
		return err;

	skb = skb_dequeue(&tvdpa->rx_queue);
	if (unlikely(!skb)) {
		tap_vdpa_complete(rxq, 0);
		return 1;
	}

	memset(hdr, 0, sizeof(*hdr));
	hdr->num_buffers = tap_vdpa_cpu_to_virtio16(sim, 1);
	frame_len = tap_vdpa_skb_frame(skb, tvdpa->buffer + hdr_len,
				       TAP_VDPA_MAX_FRAME - hdr_len);
	writable = vringh_kiov_length(&rxq->in_iov);
	if (unlikely(frame_len < ETH_HLEN ||
		     frame_len > tvdpa->netdev->mtu + ETH_HLEN + VLAN_HLEN ||
		     writable < hdr_len + frame_len)) {
		atomic64_inc(&tvdpa->rx_drops);
		tap_vdpa_complete(rxq, 0);
		kfree_skb(skb);
		return 1;
	}

	write = vringh_iov_push_iotlb(&rxq->vring, &rxq->in_iov,
				      tvdpa->buffer, hdr_len + frame_len);
	if (unlikely(write != hdr_len + frame_len)) {
		atomic64_inc(&tvdpa->rx_drops);
		tap_vdpa_complete(rxq, 0);
		kfree_skb(skb);
		return 1;
	}

	atomic64_inc(&tvdpa->rx_packets);
	atomic64_add(frame_len, &tvdpa->rx_bytes);
	tap_vdpa_complete(rxq, write);
	kfree_skb(skb);
	return 1;
}

static void tap_vdpa_work(struct vdpasim *sim)
{
	struct tap_vdpa *tvdpa = sim_to_tap(sim);
	struct vdpasim_virtqueue *rxq = &sim->vqs[0];
	struct vdpasim_virtqueue *txq = &sim->vqs[1];
	unsigned int tx_done = 0, rx_done = 0;
	int ret;

	mutex_lock(&sim->mutex);
	if (!sim->running || !(sim->status & VIRTIO_CONFIG_S_DRIVER_OK))
		goto out;

	if (txq->ready) {
		while (tx_done < 64) {
			ret = tap_vdpa_tx_one(tvdpa, txq);
			if (ret <= 0)
				break;
			tx_done++;
		}
	}

	if (rxq->ready) {
		while (rx_done < 64) {
			ret = tap_vdpa_rx_one(tvdpa, rxq);
			if (ret <= 0)
				break;
			rx_done++;
		}
	}

	if (tx_done == 64 || rx_done == 64)
		vdpasim_schedule_work(sim);
out:
	mutex_unlock(&sim->mutex);
}

static void tap_vdpa_get_config(struct vdpasim *sim, void *config)
{
	struct virtio_net_config *net_config = config;

	/* vdpa_sim does not propagate asynchronous config interrupts. */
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

static int tap_vdpa_get_stats(struct vdpasim *sim, u16 idx,
			      struct sk_buff *msg,
			      struct netlink_ext_ack *extack)
{
	struct tap_vdpa *tvdpa = sim_to_tap(sim);

	if (idx == 0) {
		if (tap_vdpa_put_stat(msg, "rx packets",
				       atomic64_read(&tvdpa->rx_packets)) ||
		    tap_vdpa_put_stat(msg, "rx bytes",
				       atomic64_read(&tvdpa->rx_bytes)) ||
		    tap_vdpa_put_stat(msg, "rx drops",
				       atomic64_read(&tvdpa->rx_drops)))
			return -EMSGSIZE;
		return 0;
	}

	if (idx == 1) {
		if (tap_vdpa_put_stat(msg, "tx packets",
				       atomic64_read(&tvdpa->tx_packets)) ||
		    tap_vdpa_put_stat(msg, "tx bytes",
				       atomic64_read(&tvdpa->tx_bytes)) ||
		    tap_vdpa_put_stat(msg, "tx drops",
				       atomic64_read(&tvdpa->tx_drops)))
			return -EMSGSIZE;
		return 0;
	}

	NL_SET_ERR_MSG_MOD(extack, "queue index must be 0 (RX) or 1 (TX)");
	return -EINVAL;
}

static void tap_vdpa_free(struct vdpasim *sim)
{
	struct tap_vdpa *tvdpa = sim_to_tap(sim);

	/* Normal deletion unregisters before the simulator worker is destroyed. */
	tap_vdpa_unregister_netdev(tvdpa);

	skb_queue_purge(&tvdpa->rx_queue);
	kvfree(tvdpa->buffer);
	if (tvdpa->netdev)
		free_netdev(tvdpa->netdev);
}

static void tap_vdpa_setup_config(struct tap_vdpa *tvdpa,
				  const struct vdpa_dev_set_config *config)
{
	struct vdpasim *sim = &tvdpa->sim;
	struct virtio_net_config *net_config = sim->config;
	u16 mtu = tvdpa->netdev->mtu;

	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) {
		ether_addr_copy(net_config->mac, config->net.mac);
	} else {
		do {
			eth_random_addr(net_config->mac);
		} while (ether_addr_equal(net_config->mac,
					  tvdpa->netdev->dev_addr));
	}

	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU))
		mtu = config->net.mtu;
	net_config->mtu = tap_vdpa_cpu_to_virtio16(sim, mtu);
}

static int tap_vdpa_dev_add(struct vdpa_mgmt_dev *mdev, const char *name,
			    const struct vdpa_dev_set_config *config)
{
	struct vdpasim_dev_attr attr = {};
	struct tap_vdpa_netdev_priv *priv;
	struct net_device *netdev;
	struct tap_vdpa *tvdpa;
	struct vdpasim *sim;
	int ret;

	if (strlen(name) >= IFNAMSIZ)
		return -ENAMETOOLONG;
	if ((config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) &&
	    !is_valid_ether_addr(config->net.mac))
		return -EADDRNOTAVAIL;
	if ((config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU)) &&
	    (config->net.mtu < ETH_MIN_MTU ||
	     config->net.mtu > TAP_VDPA_MAX_MTU))
		return -EINVAL;

	attr.mgmt_dev = mdev;
	attr.name = name;
	attr.supported_features = TAP_VDPA_FEATURES;
	attr.alloc_size = sizeof(struct tap_vdpa);
	attr.config_size = sizeof(struct virtio_net_config);
	attr.nvqs = TAP_VDPA_VQ_COUNT;
	attr.id = VIRTIO_ID_NET;
	attr.ngroups = 1;
	attr.nas = 1;
	attr.work_fn = tap_vdpa_work;
	attr.get_config = tap_vdpa_get_config;
	attr.get_stats = tap_vdpa_get_stats;
	attr.free = tap_vdpa_free;

	sim = vdpasim_create(&attr, config);
	if (IS_ERR(sim))
		return PTR_ERR(sim);

	tvdpa = sim_to_tap(sim);
	skb_queue_head_init(&tvdpa->rx_queue);
	tvdpa->buffer = kvmalloc(TAP_VDPA_MAX_FRAME, GFP_KERNEL);
	if (!tvdpa->buffer) {
		ret = -ENOMEM;
		goto put_sim;
	}

	netdev = alloc_etherdev(sizeof(*priv));
	if (!netdev) {
		ret = -ENOMEM;
		goto put_sim;
	}
	tvdpa->netdev = netdev;
	priv = netdev_priv(netdev);
	priv->tvdpa = tvdpa;
	strscpy(netdev->name, name, IFNAMSIZ);
	netdev->netdev_ops = &tap_vdpa_netdev_ops;
	netdev->priv_flags |= IFF_LIVE_ADDR_CHANGE;
	netdev->min_mtu = ETH_MIN_MTU;
	netdev->max_mtu = TAP_VDPA_MAX_MTU;
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU))
		netdev->mtu = config->net.mtu;
	eth_hw_addr_random(netdev);
	tap_vdpa_setup_config(tvdpa, config);

	ret = register_netdev(netdev);
	if (ret)
		goto put_sim;
	tvdpa->netdev_registered = true;

	ret = _vdpa_register_device(&sim->vdpa, TAP_VDPA_VQ_COUNT);
	if (ret)
		goto unregister_netdev;

	return 0;

unregister_netdev:
	tap_vdpa_unregister_netdev(tvdpa);
put_sim:
	put_device(&sim->vdpa.dev);
	return ret;
}

static void tap_vdpa_dev_del(struct vdpa_mgmt_dev *mdev,
			     struct vdpa_device *vdev)
{
	struct vdpasim *sim = container_of(vdev, struct vdpasim, vdpa);

	tap_vdpa_unregister_netdev(sim_to_tap(sim));
	_vdpa_unregister_device(vdev);
}

static int tap_vdpa_dev_set_attr(struct vdpa_mgmt_dev *mdev,
				 struct vdpa_device *vdev,
				 const struct vdpa_dev_set_config *config)
{
	struct vdpasim *sim = container_of(vdev, struct vdpasim, vdpa);
	struct tap_vdpa *tvdpa = sim_to_tap(sim);
	struct virtio_net_config *net_config = sim->config;
	bool changed = false;
	int ret;

	if ((config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) &&
	    !is_valid_ether_addr(config->net.mac))
		return -EADDRNOTAVAIL;

	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU)) {
		if (config->net.mtu < tvdpa->netdev->min_mtu ||
		    config->net.mtu > tvdpa->netdev->max_mtu)
			return -EINVAL;
		rtnl_lock();
		ret = dev_set_mtu(tvdpa->netdev, config->net.mtu);
		rtnl_unlock();
		if (ret)
			return ret;
	}

	mutex_lock(&sim->mutex);
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MACADDR)) {
		ether_addr_copy(net_config->mac, config->net.mac);
		changed = true;
	}
	if (config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU)) {
		changed = true;
	}
	if (changed && !(config->mask & BIT_ULL(VDPA_ATTR_DEV_NET_CFG_MTU)))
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
			    BIT_ULL(VDPA_ATTR_DEV_FEATURES),
	.supported_features = TAP_VDPA_FEATURES,
	.max_supported_vqs = TAP_VDPA_VQ_COUNT,
};

static int __init tap_vdpa_init(void)
{
	int ret;

	if (!rx_queue_limit)
		return -EINVAL;

	ret = device_register(&tap_vdpa_parent);
	if (ret) {
		put_device(&tap_vdpa_parent);
		return ret;
	}

	ret = vdpa_mgmtdev_register(&tap_vdpa_mgmtdev);
	if (ret) {
		device_unregister(&tap_vdpa_parent);
		return ret;
	}

	pr_info("registered host-netdev-backed vDPA management device\n");
	return 0;
}

static void __exit tap_vdpa_exit(void)
{
	vdpa_mgmtdev_unregister(&tap_vdpa_mgmtdev);
	device_unregister(&tap_vdpa_parent);
}

module_init(tap_vdpa_init);
module_exit(tap_vdpa_exit);

MODULE_VERSION(TAP_VDPA_VERSION);
MODULE_AUTHOR("OpenAI");
MODULE_DESCRIPTION("Host-netdev-backed vDPA network management device");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: vdpa_sim virtio_vdpa");
