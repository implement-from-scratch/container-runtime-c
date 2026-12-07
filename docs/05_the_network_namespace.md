# The Network Namespace

A network namespace has its own network interfaces, IP addresses, routing table, firewall rules, and port numbers. Two containers can both listen on port 80 because their ports are in different namespaces.

A new network namespace is nearly empty. It has one interface, the loopback device `lo`, and it is down. A program in it cannot even reach `127.0.0.1`. So the child brings `lo` up:

```c
/* A new network namespace has one interface, lo, and it is down. */
static void bring_up_loopback(int err_fd)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        child_fail(err_fd, "socket for loopback");
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
    if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0) {
        child_fail(err_fd, "reading lo's flags");
    }
    ifr.ifr_flags |= IFF_UP;
    if (ioctl(s, SIOCSIFFLAGS, &ifr) != 0) {
        child_fail(err_fd, "bringing lo up");
    }
    close(s);
}
```

This is what `ip link set lo up` does, written with the older interface: an `ioctl` on any socket, naming the interface in a `struct ifreq`. The flags are read first and written back with `IFF_UP` added, so the other flags stay as they were. When the loopback device comes up, the kernel gives it `127.0.0.1/8` by itself.

The socket belongs to the namespace of the process that created it, so this changes the container's `lo`, not the host's. The probe lists the interfaces it can see from `/proc/net/dev`:

```text
$ mc run rootfs /bin/probe net
lo up
```

## Reaching the outside

With only loopback, a container can talk to itself and nothing else. Docker's default network connects each container to a bridge on the host with a virtual cable, a *veth pair*. `mc -i ADDR` does the same, and [the next chapter](./06_a_bridge_and_a_veth_pair.md) shows how:

```c
    if (!cfg->share_network) {
        bring_up_loopback(a->error_fd);
        if (cfg->address) {
            configure_eth0(cfg->address, a->error_fd);
        }
    }
```

## Sharing the host's network

`-n` leaves out `CLONE_NEWNET`:

```c
    if (!cfg->share_network) {
        flags |= CLONE_NEWNET;
    }
```

The container then uses the host's interfaces and ports, like `docker run --network host`. The integration test checks that with `-n` the probe sees more than one interface. Nothing else changes: the container still has its own PID, mount, UTS, and IPC namespaces and its own cgroup.

`bring_up_loopback` is skipped with `-n`. The host's `lo` is already up, and changing it would change the host's.
