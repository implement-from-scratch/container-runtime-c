#include "netlink.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ALIGN4(n) (((n) + 3) & ~(size_t)3)

static struct nlmsghdr *header(nl_req_t *r)
{
    return (struct nlmsghdr *)(void *)r->buf;
}

void nl_init(nl_req_t *r, uint16_t type, uint16_t flags, const void *body, size_t body_len)
{
    memset(r, 0, sizeof(*r));
    r->len = NLMSG_HDRLEN;
    struct nlmsghdr *h = header(r);
    h->nlmsg_type = type;
    h->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags;
    h->nlmsg_seq = 1;
    nl_raw(r, body, body_len);
}

void nl_raw(nl_req_t *r, const void *data, size_t len)
{
    if (r->len + ALIGN4(len) > sizeof(r->buf)) {
        r->overflow = 1;
        return;
    }
    if (len > 0) {
        memcpy(r->buf + r->len, data, len);
    }
    r->len += ALIGN4(len);
    header(r)->nlmsg_len = (uint32_t)r->len;
}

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

void nl_nest_end(nl_req_t *r, size_t offset)
{
    struct rtattr a;
    memcpy(&a, r->buf + offset, sizeof(a));
    a.rta_len = (unsigned short)(r->len - offset);
    memcpy(r->buf + offset, &a, sizeof(a));
}

int nl_send(nl_req_t *r)
{
    if (r->overflow) {
        errno = EMSGSIZE;
        return -1;
    }
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (s < 0) {
        return -1;
    }
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK}; /* pid 0: the kernel */
    if (sendto(s, r->buf, r->len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) < 0) {
        int saved = errno;
        close(s);
        errno = saved;
        return -1;
    }
    /* The answer to a request with NLM_F_ACK is an NLMSG_ERROR message whose
     * error field is 0 for success or a negative errno. */
    unsigned char reply[4096];
    ssize_t n = recv(s, reply, sizeof(reply), 0);
    int saved = errno;
    close(s);
    if (n < 0) {
        errno = saved;
        return -1;
    }
    struct nlmsghdr *h = (struct nlmsghdr *)(void *)reply;
    if (!NLMSG_OK(h, (unsigned)n) || h->nlmsg_type != NLMSG_ERROR) {
        errno = EPROTO;
        return -1;
    }
    const struct nlmsgerr *e = NLMSG_DATA(h);
    if (e->error != 0) {
        errno = -e->error;
        return -1;
    }
    return 0;
}

static size_t attr_str(nl_req_t *r, uint16_t type, const char *s)
{
    return nl_attr(r, type, s, strlen(s) + 1);
}

static int index_of(const char *name)
{
    int index = (int)if_nametoindex(name);
    if (index == 0) {
        errno = ENODEV;
    }
    return index;
}

int net_create_bridge(const char *name)
{
    nl_req_t r;
    struct ifinfomsg ifi = {.ifi_family = AF_UNSPEC};
    nl_init(&r, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, &ifi, sizeof(ifi));
    attr_str(&r, IFLA_IFNAME, name);
    size_t info = nl_attr(&r, IFLA_LINKINFO, NULL, 0);
    attr_str(&r, IFLA_INFO_KIND, "bridge");
    nl_nest_end(&r, info);
    return nl_send(&r);
}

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

int net_set_master(const char *name, const char *master)
{
    int index = index_of(name);
    uint32_t master_index = (uint32_t)index_of(master);
    if (index == 0 || master_index == 0) {
        return -1;
    }
    nl_req_t r;
    struct ifinfomsg ifi = {.ifi_family = AF_UNSPEC, .ifi_index = index};
    nl_init(&r, RTM_NEWLINK, 0, &ifi, sizeof(ifi));
    nl_attr(&r, IFLA_MASTER, &master_index, sizeof(master_index));
    return nl_send(&r);
}

int net_link_up(const char *name)
{
    int index = index_of(name);
    if (index == 0) {
        return -1;
    }
    nl_req_t r;
    /* ifi_change says which flags to change; ifi_flags gives their values. */
    struct ifinfomsg ifi = {
        .ifi_family = AF_UNSPEC, .ifi_index = index, .ifi_flags = IFF_UP, .ifi_change = IFF_UP};
    nl_init(&r, RTM_NEWLINK, 0, &ifi, sizeof(ifi));
    return nl_send(&r);
}

int net_add_address(const char *name, uint32_t addr, int prefix)
{
    int index = index_of(name);
    if (index == 0) {
        return -1;
    }
    nl_req_t r;
    struct ifaddrmsg ifa = {.ifa_family = AF_INET,
                            .ifa_prefixlen = (unsigned char)prefix,
                            .ifa_scope = RT_SCOPE_UNIVERSE,
                            .ifa_index = (unsigned)index};
    nl_init(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, &ifa, sizeof(ifa));
    uint32_t be = htonl(addr);
    nl_attr(&r, IFA_LOCAL, &be, sizeof(be));
    nl_attr(&r, IFA_ADDRESS, &be, sizeof(be));
    return nl_send(&r);
}

int net_add_default_route(uint32_t gateway)
{
    nl_req_t r;
    /* dst_len 0: the route for 0.0.0.0/0, every address. */
    struct rtmsg rtm = {.rtm_family = AF_INET,
                        .rtm_table = RT_TABLE_MAIN,
                        .rtm_protocol = RTPROT_BOOT,
                        .rtm_scope = RT_SCOPE_UNIVERSE,
                        .rtm_type = RTN_UNICAST};
    nl_init(&r, RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, &rtm, sizeof(rtm));
    uint32_t be = htonl(gateway);
    nl_attr(&r, RTA_GATEWAY, &be, sizeof(be));
    return nl_send(&r);
}
