# Host-netdev-backed vDPA management device

`tap_vdpa` is an out-of-tree DKMS module that registers a vDPA management
device named `tap_vdpa`. Creating a vDPA device also creates a same-named host
Ethernet interface.

The data path is entirely in the kernel:

```text
host tvtest0 TX -> vDPA RX -> virtio_vdpa -> virtio_net eth0
host tvtest0 RX <- vDPA TX <- virtio_vdpa <- virtio_net eth0
```

The module does not open `/dev/net/tun`. TUN/TAP attachment requires a
userspace file descriptor and `TUNSETIFF`, neither of which is a stable kernel
module transport API. The driver instead implements the host endpoint as a
normal Ethernet netdevice with `ndo_start_xmit` and RX injection.

## Requirements

- Linux 6.19 through 7.1 with matching kernel headers
- `CONFIG_VDPA`, `CONFIG_VDPA_SIM`, `CONFIG_VIRTIO_VDPA`, and
  `CONFIG_VIRTIO_NET`
- `iproute2` with the `vdpa` command

The version range is deliberate. The module uses the kernel-exported
`vdpasim_create()` helper, whose companion structure is not a stable external
module ABI. The private structure layout was verified against upstream Linux
6.19 and 7.1.

## Build

For the currently running kernel:

```sh
make
```

Install with DKMS from this directory:

```sh
sudo dkms add .
sudo dkms build tap-vdpa/0.2.0
sudo dkms install tap-vdpa/0.2.0
```

## Usage

Load the simulator core and kernel virtio-vDPA frontend before the mgmtdev so
new devices bind to `virtio_vdpa` instead of `vhost_vdpa`:

```sh
sudo modprobe vdpa_sim
sudo modprobe virtio_vdpa
sudo modprobe tap_vdpa
```

Create a vDPA device and its host interface. The optional MAC belongs to the
virtio endpoint; the host interface receives a different random MAC.

```sh
sudo vdpa dev add name tvtest0 mgmtdev tap_vdpa \
    mac 02:00:00:00:00:02 mtu 1500
sudo ip link set dev tvtest0 up
```

Verify both sides:

```sh
sudo vdpa dev show tvtest0
readlink -f /sys/bus/vdpa/devices/tvtest0/driver
ip -brief link show dev tvtest0
find /sys/devices/tvtest0 -path '*/net/*' -type d
```

The virtio-net interface can be moved to a namespace and configured normally:

```sh
VNET=$(basename "$(find /sys/devices/tvtest0 -path '*/net/*' \
    -mindepth 3 -maxdepth 3 -type d | head -n1)")
sudo ip netns add test
sudo ip link set dev "$VNET" netns test
sudo ip netns exec test ip link set dev lo up
sudo ip netns exec test ip link set dev "$VNET" up

sudo ip addr add 192.0.2.1/24 dev tvtest0
sudo ip netns exec test ip addr add 192.0.2.2/24 dev "$VNET"
ping -c 3 192.0.2.2
```

Delete the vDPA device to remove both the virtio and host interfaces:

```sh
sudo vdpa dev del tvtest0
```

## MAC addresses

The host and virtio endpoints need different MAC addresses. Change the host
MAC with `ip link set`, and change the vDPA/virtio MAC with `vdpa dev set` while
the frontend is unbound:

```sh
sudo ip link set dev tvtest0 address 02:00:00:00:00:01

echo tvtest0 | sudo tee /sys/bus/vdpa/drivers/virtio_vdpa/unbind
sudo vdpa dev set name tvtest0 mac 02:00:00:00:00:02
echo tvtest0 | sudo tee /sys/bus/vdpa/drivers/virtio_vdpa/bind
```

## Limitations

Only baseline virtio-net packets are advertised. Checksum, TSO, UFO, mergeable
RX buffers, multiqueue, and control virtqueues are not negotiated. Packets
beyond the configured MTU are dropped. `rx_queue_limit` controls how many host
packets can wait while virtio-net has no RX descriptors (default 1024).

Queue statistics become available after a frontend negotiates device features.
Before negotiation, `vdpa dev vstats show` returns `EAGAIN` with
`feature negotiation not complete`.

## Validation

Version 0.2.0 was built and loaded on `7.1.3-arch2-2`. Management-device
creation, automatic `virtio_vdpa`/`virtio_net` binding, namespace attachment,
distinct host/virtio MAC addresses, and bidirectional ICMP over the direct
host-netdevice data path were exercised successfully.
