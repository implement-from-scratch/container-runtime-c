/* Unit tests for the message builder in src/netlink.c. Sending needs root,
 * so the integration tests cover that; here the bytes are checked. */
#include "check.h"
#include "netlink.h"

#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <string.h>
#include <sys/socket.h>

static const struct rtattr *attr_at(const nl_req_t *r, size_t offset)
{
    return (const struct rtattr *)(const void *)(r->buf + offset);
}

int main(void)
{
    nl_req_t r;
    struct ifinfomsg ifi = {.ifi_family = AF_UNSPEC};
    nl_init(&r, RTM_NEWLINK, NLM_F_CREATE, &ifi, sizeof(ifi));
    const struct nlmsghdr *h = (const struct nlmsghdr *)(const void *)r.buf;
    CHECK(h->nlmsg_type == RTM_NEWLINK);
    CHECK(h->nlmsg_flags == (NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE));
    CHECK(r.len == NLMSG_HDRLEN + sizeof(ifi) && h->nlmsg_len == r.len);

    /* "mcv42" and its NUL are 6 bytes: the attribute is 10 bytes long but
     * takes 12. */
    size_t name = nl_attr(&r, IFLA_IFNAME, "mcv42", 6);
    CHECK(attr_at(&r, name)->rta_len == 4 + 6);
    CHECK(r.len == name + 12 && r.len % 4 == 0);
    CHECK(strcmp((const char *)RTA_DATA(attr_at(&r, name)), "mcv42") == 0);

    /* Nesting: the outer length covers everything inside. */
    size_t info = nl_attr(&r, IFLA_LINKINFO, NULL, 0);
    size_t kind = nl_attr(&r, IFLA_INFO_KIND, "veth", 5);
    size_t data = nl_attr(&r, IFLA_INFO_DATA, NULL, 0);
    size_t peer = nl_attr(&r, VETH_INFO_PEER, NULL, 0);
    nl_raw(&r, &ifi, sizeof(ifi));
    nl_attr(&r, IFLA_IFNAME, "eth0", 5);
    nl_nest_end(&r, peer);
    nl_nest_end(&r, data);
    nl_nest_end(&r, info);
    CHECK(attr_at(&r, info)->rta_len == r.len - info);
    CHECK(attr_at(&r, data)->rta_len == r.len - data);
    CHECK(attr_at(&r, peer)->rta_len == 4 + sizeof(ifi) + 12);
    CHECK(kind == info + 4 && attr_at(&r, kind)->rta_len == 4 + 5);
    CHECK(h->nlmsg_len == r.len);

    /* Walking the attributes with the kernel's macros finds them all. */
    unsigned len = (unsigned)(r.len - NLMSG_HDRLEN - sizeof(ifi));
    const struct rtattr *a = attr_at(&r, NLMSG_HDRLEN + sizeof(ifi));
    int count = 0;
    for (; RTA_OK(a, len); a = RTA_NEXT(a, len)) {
        count++;
    }
    CHECK(count == 2 && len == 0); /* IFLA_IFNAME, IFLA_LINKINFO */

    /* A request that does not fit is refused, not truncated. */
    char big[NL_REQ_SIZE];
    memset(big, 'x', sizeof(big));
    nl_attr(&r, IFLA_IFALIAS, big, sizeof(big));
    CHECK(r.overflow);

    printf("netlink tests passed\n");
    return 0;
}
