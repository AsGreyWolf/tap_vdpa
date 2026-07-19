# TAP-backed multiqueue vDPA management device

`tap_vdpa` is an out-of-tree DKMS module that registers the `tap_vdpa`
management device. A same-named persistent TAP must already exist. The module
retains one `/dev/net/tun` file queue per virtqueue pair and runs the packet
dataplane in its kernel worker:

```text
host TAP netdevice
  <-> TUN ptr_ring queue(s)
  <-> tap_vdpa batched worker
  <-> vDPA RX/TX virtqueue pair(s)
  <-> vhost_vdpa
  <-> QEMU guest virtio-net
```

The worker follows the useful parts of `vhost_net`: TAP poll waitqueues,
bounded batches, deferred descriptor notification, one TAP queue per RX/TX
pair, and a virtio-net control queue for `VIRTIO_NET_F_MQ`. The kernel's
`vhost_net` object code cannot be called directly because its dataplane
functions are private and it is itself a virtqueue backend. `vdpa_sim` is used
for vDPA registration, IOTLB handling, and kick scheduling.

## Requirements

- Linux 6.19 through 7.1 with matching kernel headers
- `CONFIG_TUN`, `CONFIG_VDPA`, `CONFIG_VDPA_SIM`, and `CONFIG_VHOST_VDPA`
- `iproute2` with `ip` and `vdpa`
- QEMU with the `vhost-vdpa` netdev backend

The version range is deliberate. `vdpasim_create()` is exported, but its
companion structures are private kernel ABI. `vdpasim_compat.h` matches Linux
6.19 through 7.1 and the module refuses other versions.

## Build and install

```sh
make
make helper
```

For DKMS:

```sh
sudo dkms add .
sudo dkms build tap-vdpa/0.3.2
sudo dkms install tap-vdpa/0.3.2
```

The helper is a normal userspace binary and is not installed by DKMS. Run it
from this source directory.

## End-to-end setup

This example creates four queue pairs. The TAP name and vDPA name must match.

```sh
sudo modprobe -a tun vdpa_sim vhost_vdpa
sudo modprobe tap_vdpa max_vq_pairs=4

sudo ip tuntap add dev tap0 mode tap multi_queue
sudo ip link set dev tap0 up
sudo ip addr add 192.0.2.1/24 dev tap0

sudo vdpa dev add name tap0 mgmtdev tap_vdpa max_vqp 4 \
    mac 02:00:00:00:00:02 mtu 1500
sudo ./tap-vdpa-attach tap0 4
```

Confirm that the device is bound to `vhost_vdpa` and find its character node:

```sh
readlink -f /sys/bus/vdpa/devices/tap0/driver
ls -l /dev/vhost-vdpa-*
sudo vdpa dev show tap0
```

Pass that node to QEMU. For four pairs, `vectors` is `2 * queues + 2`:

```sh
qemu-system-x86_64 \
  ... \
  -netdev vhost-vdpa,id=net0,vhostdev=/dev/vhost-vdpa-0,queues=4 \
  -device virtio-net-pci,netdev=net0,mq=on,vectors=10
```

Configure the guest interface as `192.0.2.2/24`, then test it from the host:

```sh
ping -c 3 192.0.2.2
```

Queue statistics are available after QEMU negotiates features:

```sh
sudo vdpa dev vstats show tap0 qidx 0
sudo vdpa dev vstats show tap0 qidx 1
```

Stop QEMU before cleanup:

```sh
sudo vdpa dev del tap0
sudo ip tuntap del dev tap0 mode tap
```

Deleting the vDPA device stops polling, releases all retained TUN files, and
therefore detaches the module's TAP queues. They can also be detached manually:

```sh
sudo ./tap-vdpa-attach --detach tap0 4
```

## Queue and copy behavior

Virtqueues are laid out as `RX0, TX0, RX1, TX1, ...`, followed by one control
virtqueue. `max_vqp` chooses how many pairs the device exposes; the guest's MQ
control command chooses how many are active. Each pair needs a separate TAP fd,
which the helper opens with `IFF_MULTI_QUEUE` and passes through
`/dev/tap-vdpa-ctl`. The helper may exit because the module retains references.

This implementation is batched but not zero-copy. Guest-to-TAP descriptor
payloads are copied directly into their destination SKBs, then injected into
the host stack as a list after the virtqueue lock is released. Linear TAP SKBs
are copied directly into guest-posted RX descriptors. Nonlinear TAP SKBs retain
the staging-buffer fallback and therefore require an additional copy. True TX
zero-copy would require pinning guest pages into SKB fragments and tying their
lifetime to used-ring completion; stacking `vhost_net` does not provide that.
Successful direct-ring transfers are also added to the TAP software statistics,
so `ip -s link show` and vDPA per-queue statistics can both be used.

## Current limitations

- All queue pairs share one `vdpa_sim` worker, so multiqueue is functional but
  queue processing is serialized inside one device.
- Checksum and segmentation offloads are not advertised.
- XDP-tagged entries found in the TUN transmit ring are dropped.
- The existing netdevice is selected by name and checked as Ethernet; the
  attached queue fds are validated through `tun_get_socket()`.
- Multiqueue TAP attachment is cooperative rather than exclusive. Another
  process with permission to attach to the TAP can receive or inject traffic;
  keep the persistent TAP root-owned and do not share its queue fds.
- The TAP lives in the initial network namespace.

Version 0.3.2 builds against `7.1.3-arch2-2`. The unprivileged build is tested;
runtime loading and QEMU validation require root and are described above.
