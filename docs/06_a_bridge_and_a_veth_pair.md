# A Bridge and a veth Pair

`mc -i 10.88.0.2` gives the container a network interface, `eth0`, with that address, connected to the host:

```text
 host network namespace                          container's namespace
+------------------------------------------+    +----------------------+
|  mc0 (bridge)          mcv4012           |    |  eth0  10.88.0.2/16  |
|  10.88.0.1/16  <-----> (veth, host end) <=======>       (veth peer)  |
|                        mcv4031  <==== to another container's eth0    |
+------------------------------------------+    |  default route via   |
                                                |  10.88.0.1           |
                                                +----------------------+
```

- A **veth pair** is two virtual Ethernet interfaces joined back to back: a packet sent into one comes out of the other. One end is put in the container's network namespace, the other stays on the host. It is the only way out of the namespace.
- A **bridge** is a virtual Ethernet switch. The host ends of all containers' veth pairs are attached to it, so containers can reach each other, and the bridge itself has an address, `10.88.0.1`, so they can reach the host.
- The container's **default route** points at the bridge's address.

From CI, the container's view:

```text
$ mc run -i 10.88.0.2 rootfs /bin/probe net
lo up
eth0 up
```

The integration test runs a TCP server on the host, has the probe connect to `10.88.0.1` and send a line, and checks that the server got the line from `10.88.0.2`.

To reach the Internet, Docker also adds NAT rules on the host (so packets from `10.88.0.0/16` leave with the host's address) and turns on IP forwarding. `mc` stops at the host. Those rules are a matter of iptables or nftables, not of containers.

## Netlink

`ip link add`, `ip addr add`, and `ip route add` talk to the kernel through *rtnetlink*: a socket of family `AF_NETLINK`, protocol `NETLINK_ROUTE`. A request is a message sent to the kernel; the reply is an acknowledgment with an error code. `src/netlink.c` builds the six requests `mc` needs. Its header shows the format:

```c
/*
 * Network configuration through rtnetlink, the socket interface that
 * ip(8) uses. A request is one message: a header, a fixed struct for the
 * kind of request, then attributes. An attribute is a 4-byte header
 * (length, type) and a value padded to 4 bytes; a value can itself be a
 * list of attributes (a nested attribute).
 *
 *   +----------+-------------+---------------+---------------+---
 *   | nlmsghdr | ifinfomsg   | len|type|value| len|type|nested attrs...
 *   +----------+-------------+---------------+---------------+---
 */
```

The request is built in a fixed buffer. `nl_attr` appends an attribute and returns its offset, so that a nested attribute can be opened with no value and closed later, when its length is known:

```c
size_t nl_attr(nl_req_t *r, uint16_t type, const void *data, size_t len)
{
    size_t offset = r->len;
    struct rtattr a = {.rta_len = (unsigned short)(RTA_LENGTH(len)), .rta_type = type};
    if (r->len + RTA_SPACE(len) > sizeof(r->buf)) {
        r->overflow = 1;
        return offset;
    }
    memcpy(r->buf + r->len, &a, sizeof(a));
    r->len += RTA_LENGTH(0);
    nl_raw(r, data, len);
    return offset;
}
```

```c
void nl_nest_end(nl_req_t *r, size_t offset)
{
    struct rtattr a;
    memcpy(&a, r->buf + offset, sizeof(a));
    a.rta_len = (unsigned short)(r->len - offset);
    memcpy(r->buf + offset, &a, sizeof(a));
}
```

`rta_len` counts the header and the value but not the padding; `RTA_SPACE` includes the padding, and `nl_raw` advances by it, so every attribute starts on a 4-byte boundary. A request that does not fit sets `overflow`, and `nl_send` refuses it, rather than send a truncated message. The unit test in `tests/test_netlink.c` checks the lengths and padding byte by byte and walks the result with the kernel's own `RTA_OK` and `RTA_NEXT` macros.

Sending and checking the answer:

```c
    /* The answer to a request with NLM_F_ACK is an NLMSG_ERROR message whose
     * error field is 0 for success or a negative errno. */
    unsigned char reply[4096];
    ssize_t n = recv(s, reply, sizeof(reply), 0);
```

```c
    const struct nlmsgerr *e = NLMSG_DATA(h);
    if (e->error != 0) {
        errno = -e->error;
        return -1;
    }
```

So a netlink call fails like a system call, with `errno` set, and `mc` can report "creating the veth pair: Operation not permitted".

## The veth pair in one request

```c
/*
 * A veth pair is created by one request: the first end's name, then link
 * info of kind "veth" whose data holds the peer, described like a link of
 * its own (an ifinfomsg and attributes). IFLA_NET_NS_PID on the peer
 * creates it directly in that process's network namespace.
 */
int net_create_veth(const char *name, const char *peer, pid_t peer_pid)
{
    nl_req_t r;
    struct ifinfomsg ifi = {.ifi_family = AF_UNSPEC};
    nl_init(&r, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, &ifi, sizeof(ifi));
    attr_str(&r, IFLA_IFNAME, name);
    size_t info = nl_attr(&r, IFLA_LINKINFO, NULL, 0);
    attr_str(&r, IFLA_INFO_KIND, "veth");
    size_t data = nl_attr(&r, IFLA_INFO_DATA, NULL, 0);
    size_t peer_info = nl_attr(&r, VETH_INFO_PEER, NULL, 0);
    nl_raw(&r, &ifi, sizeof(ifi));
    attr_str(&r, IFLA_IFNAME, peer);
    uint32_t pid = (uint32_t)peer_pid;
    nl_attr(&r, IFLA_NET_NS_PID, &pid, sizeof(pid));
    nl_nest_end(&r, peer_info);
    nl_nest_end(&r, data);
    nl_nest_end(&r, info);
    return nl_send(&r);
}
```

The nesting, as it is sent:

```text
nlmsghdr  RTM_NEWLINK, CREATE|EXCL|ACK
ifinfomsg
IFLA_IFNAME      "mcv4012"
IFLA_LINKINFO
  IFLA_INFO_KIND   "veth"
  IFLA_INFO_DATA
    VETH_INFO_PEER
      ifinfomsg
      IFLA_IFNAME      "eth0"
      IFLA_NET_NS_PID  4012
```

`ip link add` followed by `ip link set ... netns` would create the peer on the host and then move it. Creating it directly in the container's namespace has an advantage: it can be called `eth0` from the start, though the host has an `eth0` of its own, because interface names only have to be unique within a namespace.

## Who does what

The host's side must be done by `mc`, in the host's network namespace, while the child waits on the go pipe:

```c
    const char *step = "creating the bridge";
    if (net_create_bridge(BRIDGE_NAME) != 0 && errno != EEXIST) {
        goto fail;
    }
    step = "adding the bridge's address";
    if (net_add_address(BRIDGE_NAME, BRIDGE_ADDRESS, BRIDGE_PREFIX) != 0 && errno != EEXIST) {
        goto fail;
    }
    step = "bringing the bridge up";
    if (net_link_up(BRIDGE_NAME) != 0) {
        goto fail;
    }
    step = "creating the veth pair";
    if (net_create_veth(host_end, "eth0", pid) != 0) {
        goto fail;
    }
```

The first container creates the bridge and gives it its address; later ones get `EEXIST` and go on, as when two start at once. The bridge stays after the containers exit, as `docker0` does.

The container's side must be done in the container's namespace, so the child does it, with the same functions. A netlink socket talks to the network namespace it was created in:

```c
static void configure_eth0(const char *address, int err_fd)
{
    struct in_addr in;
    inet_pton(AF_INET, address, &in); /* checked by config_parse */
    if (net_add_address("eth0", ntohl(in.s_addr), BRIDGE_PREFIX) != 0) {
        child_fail(err_fd, "adding eth0's address");
    }
    if (net_link_up("eth0") != 0) {
        child_fail(err_fd, "bringing eth0 up");
    }
    if (net_add_default_route(BRIDGE_ADDRESS) != 0) {
        child_fail(err_fd, "adding the default route");
    }
}
```

Nothing needs to be removed afterwards. When the container's last process exits, its network namespace is destroyed, the kernel deletes `eth0`, and deleting one end of a veth pair deletes the other. That happens in the background, a moment after the exit, so the integration test waits up to five seconds for `mcvPID` to disappear before it checks.

`mc` does not keep track of which addresses are in use. Two containers given the same `-i` address will both get it, and their traffic will be confused, as on a real network with a duplicate address. A real runtime keeps a list (Docker's IPAM, or a CNI plugin's state on disk).
