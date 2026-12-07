#ifndef NETLINK_H
#define NETLINK_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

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

#define NL_REQ_SIZE 1024

typedef struct {
    unsigned char buf[NL_REQ_SIZE];
    size_t len;   /* bytes used, always a multiple of 4 */
    int overflow; /* set if an attribute did not fit */
} nl_req_t;

/* Starts a request of the given type (RTM_NEWLINK, ...) with a fixed body. */
void nl_init(nl_req_t *r, uint16_t type, uint16_t flags, const void *body, size_t body_len);

/* Appends an attribute; returns its offset in buf, for nl_nest_end. */
size_t nl_attr(nl_req_t *r, uint16_t type, const void *data, size_t len);

/* Appends raw bytes (a fixed struct inside a nested attribute). */
void nl_raw(nl_req_t *r, const void *data, size_t len);

/* Closes a nested attribute opened with nl_attr(r, type, NULL, 0): its
 * length becomes everything appended since. */
void nl_nest_end(nl_req_t *r, size_t offset);

/* Sends the request to the kernel and waits for its acknowledgment.
 * Returns 0, or -1 with errno set to the kernel's error. */
int nl_send(nl_req_t *r);

/* Each of these is one request, as `ip` would send it. Addresses are in
 * host byte order. They return 0 or -1 (errno set). */
int net_create_bridge(const char *name);
int net_create_veth(const char *name, const char *peer, pid_t peer_pid);
int net_set_master(const char *name, const char *master);
int net_link_up(const char *name);
int net_add_address(const char *name, uint32_t addr, int prefix);
int net_add_default_route(uint32_t gateway);

#endif /* NETLINK_H */
