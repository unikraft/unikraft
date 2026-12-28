/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>

#include <uk/file/iovutil.h>
#include <uk/netlink/driver.h>
#include <uk/socket_driver.h>
#include <uk/print.h>

#if CONFIG_LIBPOSIX_PROCESS
#include <uk/process.h>
#endif /* CONFIG_LIBPOSIX_PROCESS */

#define NL_CONNECTED	1
#define NL_BOUND	2

#define sock2nlctx(s) ((struct nl_ctx *)posix_sock_get_data(s))

extern struct posix_netlink_protocol posix_netlink_protocol_list_start[];
extern struct posix_netlink_protocol posix_netlink_protocol_list_end[];

static const struct posix_netlink_protocol *nl_driver_find(int protocol)
{
	const struct posix_netlink_protocol *drv;

	drv = posix_netlink_protocol_list_start;
	while (drv != posix_netlink_protocol_list_end) {
		if (drv->protocol == protocol)
			return drv;
		drv++;
	}
	return NULL;
}

static void *nl_create(struct posix_socket_driver *drv,
		       int family __maybe_unused, int type, int protocol)
{
	const struct posix_netlink_protocol *nl_drv;
	struct nl_ctx *nl_ctx;
	int err;

	UK_ASSERT(drv);
	UK_ASSERT(family == AF_NETLINK);

	/* AF_NETLINK sockets must be created with SOCK_RAW or SOCK_DGRAM */
	if (unlikely(((type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != SOCK_RAW) &&
		     ((type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != SOCK_DGRAM)))
		return ERR2PTR(-EINVAL);

	/* Lookup a driver for the requested protocol */
	nl_drv = nl_driver_find(protocol);
	if (unlikely(!nl_drv)) {
		uk_pr_debug("did not find protocol handler for %d\n", protocol);
		return ERR2PTR(-EAFNOSUPPORT);
	}

	nl_ctx = uk_zalloc(drv->allocator, sizeof(*nl_ctx));
	if (unlikely(!nl_ctx))
		return ERR2PTR(-ENOMEM);

	nl_ctx->allocator = drv->allocator;
	nl_ctx->drv = nl_drv;
#if CONFIG_LIBPOSIX_PROCESS
	/* FIXME: PID is here like port number and must be unique. It just
	 *        starts with PID if free.
	 */
	nl_ctx->nl_pid = uk_sys_getpid();
#endif /* CONFIG_LIBPOSIX_PROCESS */

	nl_ctx->nl_recvqueue = uk_mbox_create(nl_ctx->allocator, 512);
	if (unlikely(!nl_ctx->nl_recvqueue)) {
		err = -ENOMEM;
		goto err_free_ctx;
	}

	/* Optional driver initialization */
	if (nl_ctx->drv->ops->create) {
		err = nl_ctx->drv->ops->create(nl_ctx);
		if (unlikely(err))
			goto err_free_recvqueue;
	}

	uk_pr_debug("Created netlink socket: %p, protocol: %d, drv: %s\n",
		    nl_ctx, nl_ctx->drv->protocol, nl_ctx->drv->libname);
	return nl_ctx;

err_free_recvqueue:
	uk_mbox_free(nl_ctx->allocator, nl_ctx->nl_recvqueue);
err_free_ctx:
	uk_free(nl_ctx->allocator, nl_ctx);
	return ERR2PTR(err);
}

static int nl_close(posix_sock *s)
{
	struct nl_ctx *nl_ctx = sock2nlctx(s);
	struct uk_streambuf *nlbuf;

	if (nl_ctx->drv->ops->close)
		nl_ctx->drv->ops->close(nl_ctx);

	if (nl_ctx->nl_peekbuf) {
		uk_pr_debug("Releasing peeked netlink message %p\n",
			    nl_ctx->nl_peekbuf);
		nlbuf_free(nl_ctx->nl_peekbuf);
	}

	/* Release queued and unsent messages */
	while (uk_mbox_recv_try(nl_ctx->nl_recvqueue, (void **)&nlbuf) == 0) {
		uk_pr_debug("Releasing unconsumed netlink message %p\n", nlbuf);
		nlbuf_free(nlbuf);
	}

	uk_mbox_free(nl_ctx->allocator, nl_ctx->nl_recvqueue);
	uk_free(nl_ctx->allocator, nl_ctx);
	return 0;
}

static int nl_bind(posix_sock *s,
		   const struct sockaddr *addr,
		   socklen_t addr_len)
{
	const struct sockaddr_nl *nl_addr;
	struct nl_ctx *nl_ctx = sock2nlctx(s);

	/* Bound netlink sockets exist for subscribing to multicast messages.
	 * We only support unicast user -> kernel comms + repies, thus bind is
	 * merely a stub that stores the bound address and returns success.
	 *
	 * TODO: Add true multicast subscription when needed.
	 */

	if (unlikely(nl_ctx->flags & NL_BOUND))
		return -EINVAL;
	if (unlikely(!addr || addr_len < sizeof(*nl_addr)))
		return -EINVAL;
	nl_addr = (const struct sockaddr_nl *)addr;

	if (unlikely((nl_addr->nl_family != AF_NETLINK) ||
		     (nl_addr->nl_pad != 0)))
		return -EINVAL;

	/* We only support automatic PID/port allocation */
	if (nl_addr->nl_pid != 0)
		return -EADDRNOTAVAIL;

	nl_ctx->nl_groups = nl_addr->nl_groups;
	nl_ctx->flags |= NL_BOUND;
	return 0;
}

static int nl_sockname(posix_sock *s,
		       struct sockaddr *restrict addr,
		       socklen_t *restrict addr_len)
{
	struct nl_ctx *nl_ctx = sock2nlctx(s);
	const struct sockaddr_nl nl_addr = {
		.nl_family = AF_NETLINK,
		.nl_pad = 0,
		.nl_pid = nl_ctx_pid(nl_ctx),
		.nl_groups = nl_ctx->nl_groups
	};

	if (unlikely(!addr || !addr_len))
		return -EFAULT;

	memcpy(addr, &nl_addr, MIN(*addr_len, sizeof(nl_addr)));
	*addr_len = sizeof(nl_addr);
	return 0;
}

static int nl_connect(posix_sock *s,
		      const struct sockaddr *addr, socklen_t addr_len)
{
	struct nl_ctx *nl_ctx = sock2nlctx(s);
	const struct sockaddr_nl *nl_addr;

	/* We can only ever send messages to the kernel, thus connect only
	 * validates its args and returns success.
	 */

	if (unlikely(!addr || addr_len < sizeof(*nl_addr)))
		return -EINVAL;

	nl_addr = (const struct sockaddr_nl *)addr;
	if (unlikely(nl_addr->nl_family != AF_NETLINK))
		return -EAFNOSUPPORT;
	if (unlikely(nl_addr->nl_pid != 0))
		return -EHOSTUNREACH;
	nl_ctx->flags |= NL_CONNECTED;
	return 0;
}

static int nl_getpeername(posix_sock *s,
			  struct sockaddr *restrict addr,
			  socklen_t *restrict addr_len)
{
	struct nl_ctx *nl_ctx = sock2nlctx(s);
	const struct sockaddr_nl nl_addr = {
		.nl_family = AF_NETLINK,
		.nl_pad = 0,
		.nl_pid = 0, /* Only kernel can be peer */
		.nl_groups = 0 /* All messages are unicast */
	};

	if (unlikely(!addr || !addr_len))
		return -EFAULT;
	if (unlikely(!(nl_ctx->flags & NL_CONNECTED)))
		return -ENOTCONN;
	/* Write out peer (truncating if needed) */
	memcpy(addr, &nl_addr, MIN(*addr_len, sizeof(nl_addr)));
	*addr_len = sizeof(nl_addr);
	return 0;
}

static inline int nl_handle(struct nl_ctx *nl_ctx, const void *buf, size_t len)
{
	const struct nlmsghdr *nlh;
	size_t tmp_len;
	int ret;

	UK_ASSERT(nl_ctx);
	UK_ASSERT(nl_ctx->drv);
	UK_ASSERT(nl_ctx->drv->ops);
	UK_ASSERT(nl_ctx->drv->ops->handle);

	uk_pr_debug("Handle incoming netlink msg\n");
	if (!buf || len < sizeof(struct nlmsghdr))
		return -EINVAL;

	/* sanity check multi-messages */
	tmp_len = len;
	for (nlh = (const struct nlmsghdr *)buf;
	     NLMSG_OK(nlh, tmp_len);
	     nlh = NLMSG_NEXT(nlh, tmp_len)) {
		if (tmp_len < nlh->nlmsg_len) {
			uk_pr_debug("Sanity check failed\n");
			return -EINVAL;
		}
	}

	/* forward message by message */
	for (nlh = (const struct nlmsghdr *)buf;
	     NLMSG_OK(nlh, len);
	     nlh = NLMSG_NEXT(nlh, len)) {
		uk_pr_debug("Call handler for msg %p (driver %s)\n",
			    nlh, nl_ctx->drv->libname);
		ret = nl_ctx->drv->ops->handle(nl_ctx, nlh);
		UK_ASSERT(ret <= 0);
		if (unlikely(ret < 0))
			return ret;
	}
	return 0;
}

static ssize_t nl_sendto(posix_sock *s,
			 const void *buf, size_t len, int flags __unused,
			 const struct sockaddr *dest_addr, socklen_t addrlen)
{
	struct nl_ctx *nl_ctx = sock2nlctx(s);
	const struct sockaddr_nl *nl_addr;
	int ret;

	if (dest_addr) {
		if (unlikely(addrlen < sizeof(*nl_addr)))
			return -EINVAL;

		nl_addr = (const struct sockaddr_nl *)dest_addr;
		if (unlikely(nl_addr->nl_family != AF_NETLINK))
			return -EAFNOSUPPORT;
		if (unlikely(nl_addr->nl_pid != 0))
			return -EHOSTUNREACH;
	} else if (unlikely(!(nl_ctx->flags & NL_CONNECTED))) {
		return -EDESTADDRREQ;
	}

	ret = nl_handle(nl_ctx, buf, len);
	if (unlikely(ret))
		return ret;
	return len;
}

static int nl_dequeue(struct nl_ctx *nl_ctx, struct uk_streambuf **nlbuf,
		      int peek)
{
	struct uk_streambuf *buf;

	if (nl_ctx->nl_peekbuf) {
		buf = nl_ctx->nl_peekbuf;
		if (!peek)
			nl_ctx->nl_peekbuf = NULL;
	} else {
		uk_pr_debug("Picking up packet from netlink mbox\n");
		if (unlikely(uk_mbox_recv_try(nl_ctx->nl_recvqueue,
					      (void **)&buf)))
			/* No pending messages */
			return -EAGAIN;
		if (unlikely(!buf))
			return -EIO;
		if (peek)
			nl_ctx->nl_peekbuf = buf;
	}

	*nlbuf = buf;
	return 0;
}

static ssize_t nl_recvmsg(posix_sock *s, struct msghdr *msg, int flags)
{
	struct uk_streambuf *nlbuf;
	struct nl_ctx *nl_ctx = sock2nlctx(s);
	const struct sockaddr_nl nl_addr = {
		.nl_family = AF_NETLINK,
		.nl_pad = 0,
		.nl_pid = 0, /* All messages originate from the kernel */
		.nl_groups = 0 /* All messages are unicast */
	};
	size_t iovi = 0;
	size_t cur = 0;
	size_t msglen;
	size_t cpylen;
	int ret;

	ret = nl_dequeue(nl_ctx, &nlbuf, flags & MSG_PEEK);
	if (unlikely(ret))
		return ret;

	msglen = nlbuf_len(nlbuf);
	cpylen = uk_iov_scatter(msg->msg_iov, msg->msg_iovlen,
				nlbuf_data(nlbuf), msglen,
				&iovi, &cur);
	if (!(flags & MSG_PEEK))
		nlbuf_free(nlbuf);
	uk_pr_debug("Message received\n");

	/* Fill in msg struct & return */
	msg->msg_flags = (cpylen < msglen) ? MSG_TRUNC : 0;
	if (msg->msg_name) {
		memcpy(msg->msg_name, &nl_addr,
		       MIN(msg->msg_namelen, sizeof(nl_addr)));
		msg->msg_namelen = sizeof(nl_addr);
	}
	return (ssize_t)((flags & MSG_TRUNC) ? msglen : cpylen);
}

static ssize_t nl_recvfrom(posix_sock *s,
			   void *buf, size_t len, int flags,
			   struct sockaddr *from, socklen_t *fromlen)
{
	struct uk_streambuf *nlbuf;
	struct nl_ctx *nl_ctx = sock2nlctx(s);
	const struct sockaddr_nl nl_addr = {
		.nl_family = AF_NETLINK,
		.nl_pad = 0,
		.nl_pid = 0, /* All messages originate from the kernel */
		.nl_groups = 0 /* All messages are unicast */
	};
	size_t msglen;
	size_t cpylen;
	int ret;

	if (unlikely(!buf))
		return -EFAULT;
	if (unlikely(from && !fromlen))
		return -EINVAL;

	ret = nl_dequeue(nl_ctx, &nlbuf, flags & MSG_PEEK);
	if (unlikely(ret))
		return ret;

	msglen = nlbuf_len(nlbuf);
	cpylen = MIN(msglen, len);
	memcpy(buf, nlbuf_data(nlbuf), cpylen);
	if (!(flags & MSG_PEEK))
		nlbuf_free(nlbuf);
	uk_pr_debug("Message received\n");

	if (from) {
		memcpy(from, &nl_addr, MIN(*fromlen, sizeof(nl_addr)));
		*fromlen = sizeof(nl_addr);
	}

	return (ssize_t)((flags & MSG_TRUNC) ? msglen : cpylen);
}

static void *nl_accept4(posix_sock *s __unused,
			struct sockaddr *addr __unused,
			socklen_t *addr_len __unused, int flags __unused)
{
	return ERR2PTR(-EOPNOTSUPP);
}

static int nl_shutdown(posix_sock *s __unused, int how __unused)
{
	return -ENOTCONN;
}

static int nl_getsockopt(posix_sock *s __unused,
			 int lvl __unused, int opt __unused,
			 void *optval __unused, socklen_t *optlen __unused)
{
	UK_WARN_STUBBED();
	return -ENOPROTOOPT;
}

static int nl_setsockopt(posix_sock *s __unused,
			 int lvl __unused, int opt __unused,
			 const void *val __unused, socklen_t optlen __unused)
{
	UK_WARN_STUBBED();
	return 0;
}

static int nl_listen(posix_sock *s __unused, int backlog __unused)
{
	UK_WARN_STUBBED();
	return 0;
}

static ssize_t nl_sendmsg(posix_sock *s,
			  const struct msghdr *msg, int flags)
{
	if (msg->msg_iovlen > 1) {
		/* Fragmented netlink messages not currently supported */
		UK_WARN_STUBBED();
		return -EINVAL;
	}
	return nl_sendto(s,
			 msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len,
			 flags,
			 msg->msg_name, msg->msg_namelen);
}

static int nl_sockpair(struct posix_socket_driver *d __unused,
		       int family __unused, int type __unused,
		       int prot __unused, void *usockvec[2] __unused)
{
	return -EOPNOTSUPP;
}

static int nl_ioctl(posix_sock *s __unused,
		    int request __unused, void *argp __unused)
{
	return -EINVAL;
}

static void nl_poll_setup(posix_sock *s __unused)
{
	UK_WARN_STUBBED();
}

static const struct posix_socket_ops netlink_vops = {
	.create		= nl_create,
	.accept4	= nl_accept4,
	.bind		= nl_bind,
	.shutdown	= nl_shutdown,
	.getpeername	= nl_getpeername,
	.getsockname	= nl_sockname,
	.getsockopt	= nl_getsockopt,
	.setsockopt	= nl_setsockopt,
	.connect	= nl_connect,
	.listen		= nl_listen,
	.recvfrom	= nl_recvfrom,
	.recvmsg	= nl_recvmsg,
	.sendmsg	= nl_sendmsg,
	.sendto		= nl_sendto,
	.socketpair	= nl_sockpair,
	.close		= nl_close,
	.ioctl		= nl_ioctl,
	.poll_setup	= nl_poll_setup,
};

POSIX_SOCKET_FAMILY_REGISTER(AF_NETLINK, &netlink_vops);
