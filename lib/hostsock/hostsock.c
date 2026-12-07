/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors. */

/*
 * hostsock — Unikraft socket driver backed by Hyperlight host functions.
 *
 * Ordinary operations park on batched host futures via hl_hcall_*.
 * The host manages the real sockets; the guest holds the host-side id
 * plus what it takes to re-create the socket after a snapshot restore
 * (struct hostsock, hostsock_resume).
 *
 * Registers for AF_INET (2) and AF_INET6 (10).
 */

#include <uk/essentials.h>
#include <uk/alloc.h>
#include <uk/errptr.h>
#include <uk/print.h>
#include <uk/list.h>
#include <uk/sched.h>

#include <uk/socket_driver.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include <hyperlight/hcall.h>

/*
 * Transfer buffers, sized from the host's G2H pool (hl_hcall_max_payload)
 * when the first socket is created: the host decides how much one call
 * carries, the guest never guesses.  Heap, not stack -- a payload does not
 * fit a thread stack -- and shared between non-yielding sections. Submissions
 * copy their input before parking. Socket waiters own completion storage and
 * copy it here only when the caller resumes, before any further scheduling.
 */
static __u8 *g_recv_buf;	/* a net_recvfrom result */
static __u8 *g_send_buf;	/* gathered iovecs for net_send */
static __sz g_payload_max;	/* size of each; the most one call carries */

/* A net_recvfrom result is an i32 count, an optional address (7-byte
 * prefix plus up to 16 address bytes, see unpack_addr), then the data.
 */
#define HOSTSOCK_RECV_HDR (4 + 7 + 16)

static int hostsock_bufs_init(void)
{
	__u64 max = hl_hcall_max_payload();
	__u8 *blk;

	if (g_recv_buf)
		return 0;
	if (unlikely(max <= HOSTSOCK_RECV_HDR))
		return -EIO;
	blk = uk_malloc(uk_alloc_get_default(), 2 * max);
	if (unlikely(!blk))
		return -ENOMEM;
	g_recv_buf = blk;
	g_send_buf = blk + max;
	g_payload_max = max;
	return 0;
}

/* ── Per-socket state ─────────────────────────────────────────────── */

/*
 * What the guest knows about one of its host sockets.  The host holds the
 * real socket; this is what it takes to put an equivalent one back after
 * the guest is restored from a snapshot in a host that no longer has it
 * (see hostsock_resume()).
 */
enum hostsock_state {
	HS_FRESH,	/* created, not bound */
	HS_BOUND,	/* bind() done */
	HS_LISTENING,	/* listen() done */
	HS_CONNECTED,	/* connect() done, or returned by accept() */
	HS_DEAD,	/* a connection whose host end is gone: EOF / EPIPE */
};

struct hostsock {
	int host_fd;			/* host-side id; -1 once HS_DEAD */
	int family, type, protocol;	/* socket() arguments */
	enum hostsock_state state;
	struct sockaddr_storage local;	/* bind() address */
	socklen_t local_len;
	struct sockaddr_storage peer;	/* connect() / accept() peer */
	socklen_t peer_len;
	int backlog;			/* listen() argument */
	int reuseaddr, reuseport;	/* SOL_SOCKET options to replay */
	posix_sock *psock;		/* its file, once poll_setup() saw it */
	int revents;
	struct uk_list_head list;	/* on hostsock_all */
};

/* Every live socket, in creation order, for hostsock_resume(). */
static UK_LIST_HEAD(hostsock_all);

#if CONFIG_LIBDEVFS
static struct uk_thread *hostsock_waiter;
static int hostsock_waiting;
static __u64 hostsock_generation;
static void hostsock_wait_loop(void *arg);
#endif

static void hostsock_wake_waiter(void)
{
#if CONFIG_LIBDEVFS
	hostsock_generation++;
	if (hostsock_waiter && uk_thread_current() != hostsock_waiter) {
		if (hostsock_waiting == 2)
			hl_hcall_interrupt_thread(hostsock_waiter);
		if (!hostsock_waiting)
			uk_thread_wake(hostsock_waiter);
	}
#endif
}

static inline struct hostsock *hs_of(posix_sock *sock)
{
	return (struct hostsock *)posix_sock_get_data(sock);
}

static inline int sock_fd(posix_sock *sock)
{
	return hs_of(sock)->host_fd;
}

static inline int sock_dead(posix_sock *sock)
{
	return hs_of(sock)->state == HS_DEAD;
}

static struct hostsock *hs_new(int host_fd, int family, int type,
			       int protocol)
{
	struct hostsock *hs;

	hs = uk_calloc(uk_alloc_get_default(), 1, sizeof(*hs));
	if (unlikely(!hs))
		return NULL;
#if CONFIG_LIBDEVFS
	if (!hostsock_waiter) {
		/* No TLS: this kernel worker must not inherit a process fd table. */
		struct uk_thread *thread = uk_sched_thread_create_fn1(
			uk_sched_current(), hostsock_wait_loop, NULL,
			0, 0, true, false, "hostsock_wait", NULL, NULL);

		if (!thread || PTRISERR(thread)) {
			uk_pr_err("hostsock: cannot create readiness waiter\n");
			uk_free(uk_alloc_get_default(), hs);
			return NULL;
		}
		hostsock_waiter = thread;
	}
#endif
	hs->host_fd = host_fd;
	hs->family = family;
	hs->type = type;
	hs->protocol = protocol;
	hs->state = HS_FRESH;
	uk_list_add_tail(&hs->list, &hostsock_all);
	return hs;
}

static void hs_free(struct hostsock *hs)
{
	uk_list_del(&hs->list);
	hostsock_wake_waiter();
	uk_free(uk_alloc_get_default(), hs);
}

static void hs_remember(struct sockaddr_storage *dst, socklen_t *dst_len,
			const struct sockaddr *addr, socklen_t addrlen)
{
	if (!addr || addrlen == 0) {
		*dst_len = 0;
		return;
	}
	if (addrlen > sizeof(*dst))
		addrlen = sizeof(*dst);
	memcpy(dst, addr, addrlen);
	*dst_len = addrlen;
}

static int hs_recall(const struct sockaddr_storage *src, socklen_t src_len,
		     struct sockaddr *addr, socklen_t *addrlen)
{
	if (!src_len)
		return -ENOTCONN;
	if (addr && addrlen) {
		socklen_t n = *addrlen < src_len ? *addrlen : src_len;

		memcpy(addr, src, n);
		*addrlen = src_len;
	}
	return 0;
}

/* ── Helpers ──────────────────────────────────────────────────────── */

/* Format an IPv4 address as "d.d.d.d". */
static void fmt_ipv4(char *buf, size_t sz, const struct in_addr *addr)
{
	const unsigned char *b = (const unsigned char *)addr;

	snprintf(buf, sz, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

/* Format an IPv6 address in abbreviated hex notation. */
static void fmt_ipv6(char *buf, size_t sz, const struct in6_addr *addr)
{
	const unsigned char *b = (const unsigned char *)addr;

	snprintf(buf, sz,
		 "%x:%x:%x:%x:%x:%x:%x:%x",
		 (b[0] << 8) | b[1], (b[2] << 8) | b[3],
		 (b[4] << 8) | b[5], (b[6] << 8) | b[7],
		 (b[8] << 8) | b[9], (b[10] << 8) | b[11],
		 (b[12] << 8) | b[13], (b[14] << 8) | b[15]);
}

/*
 * Format a sockaddr into (family, addr_string, port) for the host.
 * Returns 0 on success, -errno on failure.
 */
static int format_addr(const struct sockaddr *addr, socklen_t addrlen,
		       int *family, char *addrbuf, size_t addrbuf_sz,
		       int *port)
{
	if (addr->sa_family == AF_INET) {
		const struct sockaddr_in *sin =
			(const struct sockaddr_in *)addr;

		if (addrlen < sizeof(*sin))
			return -EINVAL;

		*family = AF_INET;
		*port = ntohs(sin->sin_port);
		fmt_ipv4(addrbuf, addrbuf_sz, &sin->sin_addr);
		return 0;
	} else if (addr->sa_family == AF_INET6) {
		const struct sockaddr_in6 *sin6 =
			(const struct sockaddr_in6 *)addr;

		if (addrlen < sizeof(*sin6))
			return -EINVAL;

		*family = AF_INET6;
		*port = ntohs(sin6->sin6_port);
		fmt_ipv6(addrbuf, addrbuf_sz, &sin6->sin6_addr);
		return 0;
	}

	return -EAFNOSUPPORT;
}

/*
 * Decode a packed address from a host result buffer into a sockaddr.
 *
 * Packed format at buf[off..]:
 *   i32 family, u16 port, u8 addr_len, [addr_len] addr bytes
 *
 * Returns number of bytes consumed, or 0 on error.
 */
static size_t unpack_addr(const __u8 *buf, size_t len, size_t off,
			  struct sockaddr *addr, socklen_t *addrlen)
{
	if (off + 7 > len)
		return 0;

	int32_t family = buf[off] | (buf[off+1] << 8) |
			 (buf[off+2] << 16) | (buf[off+3] << 24);
	uint16_t port = buf[off+4] | (buf[off+5] << 8);
	uint8_t alen = buf[off+6];

	if (off + 7 + alen > len)
		return 0;

	if (family == AF_INET && alen == 4) {
		struct sockaddr_in *sin = (struct sockaddr_in *)addr;

		if (addrlen && *addrlen < sizeof(*sin))
			return 0;

		memset(sin, 0, sizeof(*sin));
		sin->sin_family = AF_INET;
		sin->sin_port = htons(port);
		memcpy(&sin->sin_addr, buf + off + 7, 4);
		if (addrlen)
			*addrlen = sizeof(*sin);
		return 7 + alen;
	} else if (family == AF_INET6 && alen == 16) {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)addr;

		if (addrlen && *addrlen < sizeof(*sin6))
			return 0;

		memset(sin6, 0, sizeof(*sin6));
		sin6->sin6_family = AF_INET6;
		sin6->sin6_port = htons(port);
		memcpy(&sin6->sin6_addr, buf + off + 7, 16);
		if (addrlen)
			*addrlen = sizeof(*sin6);
		return 7 + alen;
	}

	return 0;
}

static inline __s32 rd_i32(const __u8 *b, size_t off)
{
	return (__s32)(b[off] | (b[off+1] << 8) |
		      (b[off+2] << 16) | (b[off+3] << 24));
}

/*
 * Check if a host socket has pending events using net_poll(timeout=0).
 *
 * This is critical for intra-guest networking: a blocking host call
 * (accept, recv) freezes the single vCPU, preventing other guest
 * threads from running.  By polling with timeout=0 first and returning
 * -EAGAIN when not ready, we let Unikraft's scheduler yield to other
 * threads that can make progress (e.g. a client connecting).
 */
#if !CONFIG_LIBDEVFS
static int hostsock_check_ready(int host_fd, int events)
{
	/* Pack one pollfd: i32 fd + i16 events + i16 pad = 8 bytes */
	__u8 req[8];
	__u8 resp[6]; /* i32 retval + i16 revents */
	__sz resp_len;

	req[0] = host_fd & 0xFF;
	req[1] = (host_fd >> 8) & 0xFF;
	req[2] = (host_fd >> 16) & 0xFF;
	req[3] = (host_fd >> 24) & 0xFF;
	req[4] = events & 0xFF;
	req[5] = (events >> 8) & 0xFF;
	req[6] = 0;
	req[7] = 0;

	struct hl_param p[2];

	p[0].type = HL_PV_HLVECBYTES;
	p[0].vec.ptr = req;
	p[0].vec.len = sizeof(req);
	p[1].type = HL_PV_HLINT;
	p[1].i32_val = 0; /* timeout_ms = 0 (non-blocking) */

	if (hl_hcall_vecbytes("net_poll", p, 2,
			      resp, sizeof(resp), &resp_len) < 0)
		return 0;

	if (resp_len < 6)
		return 0;

	/* retval at [0..4], revents at [4..6] */
	__s32 retval = rd_i32(resp, 0);

	if (retval <= 0)
		return 0;

	return (int)(__s16)(resp[4] | (resp[5] << 8));
}
#endif

static unsigned hostsock_publish_events(posix_sock *sock, int revents,
				       int mask);

/* An error condition on a socket makes it "ready" in every direction:
 * poll(2) semantics, and what lets a blocked recv/send return the real
 * error (or EOF) instead of waiting for data that can never arrive.  The
 * host reports POLLNVAL for a socket it no longer has -- every connection
 * that was open when a guest was snapshotted and restored elsewhere -- so
 * without this a server parked in recv() on such a connection hangs
 * forever and never gets back to accept().
 */
#define HOSTSOCK_ERR	(POLLERR | POLLHUP | POLLNVAL)
#define HOSTSOCK_READY_IN	(POLLIN | HOSTSOCK_ERR)
#define HOSTSOCK_READY_OUT	(POLLOUT | HOSTSOCK_ERR)

/*
 * Read the worker's cached readiness, or probe inline without devfs.
 *
 * Every readiness check must go through here, not just the idle-loop
 * rescan: the poll layer waits on the published bits, and they are
 * level-triggered state that only the host can refresh.  A bit left set
 * after the host said "not ready" is a livelock -- a listener whose only
 * pending connection was just accepted keeps POLLIN, so select() returns
 * at once, accept() asks the host, gets EAGAIN, and round it goes, one
 * host call per iteration, without the scheduler ever going idle.
 */
static int hostsock_ready(posix_sock *sock, int events)
{
#if CONFIG_LIBDEVFS
	return hs_of(sock)->revents & (events | HOSTSOCK_ERR);
#else
	int revents;

	/* A dead connection is ready for everything: the read returns EOF
	 * and the write EPIPE, exactly what a parked thread must see.
	 */
	if (sock_dead(sock))
		revents = POLLIN | POLLOUT | POLLHUP;
	else
		revents = hostsock_check_ready(sock_fd(sock), events);
	hostsock_publish_events(sock, revents, events);
	hostsock_wake_waiter();
	return revents;
#endif
}

static void hostsock_refresh(posix_sock *sock, int events)
{
#if CONFIG_LIBDEVFS
	if (sock_dead(sock))
		hostsock_publish_events(sock, POLLIN | POLLOUT | POLLHUP, events);
	else {
		hs_of(sock)->revents &= ~(events | HOSTSOCK_ERR);
		hostsock_publish_events(sock, hs_of(sock)->revents, events);
	}
	hostsock_wake_waiter();
#else
	hostsock_ready(sock, events);
#endif
}

/* After a send of @len bytes returned @ret.
 *
 * A stream that took everything it was given was writable a moment ago,
 * and nothing says it no longer is: keep the published POLLOUT, so that
 * the next send goes straight to the host instead of first waiting for the
 * readiness worker to probe again (one more VM halt and entry per send).
 * The host send is nonblocking: when the buffer does fill it reports a
 * short count or EAGAIN, and that is what drops the bit and asks the
 * worker, so a writer never spins on a stale "writable".
 */
static void hostsock_sent(posix_sock *sock, __s32 ret, size_t len)
{
#if CONFIG_LIBDEVFS
	struct hostsock *hs = hs_of(sock);

	if (ret >= 0 && (size_t)ret == len && !sock_dead(sock) &&
	    (hs->type & 0xff) != SOCK_DGRAM &&
	    (hs->revents & (POLLOUT | HOSTSOCK_ERR)) == POLLOUT) {
		/* Still let the worker look.  A reply to what was just sent
		 * is what the caller is likely to wait for next, and the
		 * worker's fresh look is what bounds how long a kept POLLOUT
		 * can be stale: without this wake a full buffer would go
		 * unnoticed until the next send.
		 */
		hostsock_wake_waiter();
		return;
	}
#else
	(void)ret; (void)len;
#endif
	hostsock_refresh(sock, POLLOUT);
}

/* ── Host calls shared by the socket ops and hostsock_resume() ───── */

/* net_socket: a new host socket, or -errno. */
static int hc_socket(int family, int type, int protocol)
{
	struct hl_param p[3];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = family;
	p[1].type = HL_PV_HLINT; p[1].i32_val = type;
	p[2].type = HL_PV_HLINT; p[2].i32_val = protocol;
	int rc = hl_hcall_net_int("net_socket", p, 3, &ret);
	if (rc < 0)
		return rc;
	return ret;
}

static int hc_close(int host_fd)
{
	struct hl_param p[1];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	int rc = hl_hcall_net_int("net_close", p, 1, &ret);

	/* Cancellation transfers release to the host's close cleanup. */
	if (rc == -EINTR)
		return 0;
	return rc < 0 ? rc : ret;
}

static int hc_setsockopt(int host_fd, int level, int optname, int value)
{
	struct hl_param p[4];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	p[1].type = HL_PV_HLINT; p[1].i32_val = level;
	p[2].type = HL_PV_HLINT; p[2].i32_val = optname;
	p[3].type = HL_PV_HLINT; p[3].i32_val = value;
	int rc = hl_hcall_net_int("net_setsockopt", p, 4, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

/* net_bind / net_connect: both take (fd, family, addr, port). */
static int hc_addr_op(const char *op, int host_fd,
		      const struct sockaddr *addr, socklen_t addrlen)
{
	int family, port;
	char addrbuf[64];
	struct hl_param p[4];
	__s32 ret;
	int err;

	err = format_addr(addr, addrlen, &family, addrbuf, sizeof(addrbuf),
			  &port);
	if (err)
		return err;
	p[0].type = HL_PV_HLINT;    p[0].i32_val = host_fd;
	p[1].type = HL_PV_HLINT;    p[1].i32_val = family;
	p[2].type = HL_PV_HLSTRING; p[2].str.ptr = addrbuf;
				     p[2].str.len = strlen(addrbuf);
	p[3].type = HL_PV_HLINT;    p[3].i32_val = port;
#if CONFIG_LIBDEVFS
	if (!strcmp(op, "net_connect")) {
		int rc = hl_hcall_async_int("net_connect_async", p, 4, &ret);

		if (rc < 0)
			return rc;
		return ret < 0 ? ret : 0;
	}
#endif
	int rc = hl_hcall_net_int(op, p, 4, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

/* net_disconnect: connect(2) with AF_UNSPEC on a datagram socket. */
static int hc_disconnect(int host_fd)
{
	struct hl_param p[1];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	int rc = hl_hcall_net_int("net_disconnect", p, 1, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

static int hc_listen(int host_fd, int backlog)
{
	struct hl_param p[2];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	p[1].type = HL_PV_HLINT; p[1].i32_val = backlog;
	int rc = hl_hcall_net_int("net_listen", p, 2, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

/* ── Socket operations ───────────────────────────────────────────── */

static void *
hostsock_create(struct posix_socket_driver *d __unused,
		int family, int type, int protocol)
{
	struct hostsock *hs;
	int host_fd, err;

	err = hostsock_bufs_init();
	if (unlikely(err))
		return ERR2PTR(err);
	host_fd = hc_socket(family, type, protocol);
	if (host_fd < 0)
		return ERR2PTR(host_fd);
	hs = hs_new(host_fd, family, type, protocol);
	if (unlikely(!hs)) {
		hc_close(host_fd);
		return ERR2PTR(-ENOMEM);
	}
	return hs;
}

static int
hostsock_bind(posix_sock *sock,
	      const struct sockaddr *addr, socklen_t addrlen)
{
	struct hostsock *hs = hs_of(sock);
	int err;

	if (hs->state == HS_DEAD)
		return -EPIPE;
	err = hc_addr_op("net_bind", hs->host_fd, addr, addrlen);
	if (err)
		return err;
	hs_remember(&hs->local, &hs->local_len, addr, addrlen);
	if (hs->state == HS_FRESH)
		hs->state = HS_BOUND;
	return 0;
}

static int
hostsock_listen(posix_sock *sock, int backlog)
{
	struct hostsock *hs = hs_of(sock);
	int err;

	if (hs->state == HS_DEAD)
		return -EPIPE;
	err = hc_listen(hs->host_fd, backlog);
	if (err)
		return err;
	hs->backlog = backlog;
	hs->state = HS_LISTENING;
	/* The state published when the socket was made is that of an
	 * unconnected socket, which the host reports hung up -- ready both
	 * ways. A listener is ready only with a connection pending: left
	 * stale, select() calls it readable and accept() blocks.
	 */
	hostsock_refresh(sock, POLLIN | POLLOUT);
	return 0;
}

static void *
hostsock_accept4(posix_sock *sock,
		 struct sockaddr *restrict addr,
		 socklen_t *restrict addrlen,
		 int flags __unused)
{
	struct hostsock *parent = hs_of(sock), *hs;
	struct sockaddr_storage peer;
	socklen_t peer_len = sizeof(peer);

	/* A listener that could not be re-created after a restore. */
	if (parent->state == HS_DEAD)
		return ERR2PTR(-EIO);

	/*
	 * Check readiness before calling the host's accept.  A blocking
	 * host call freezes the entire VM (single vCPU), so we must never
	 * let accept block on the host side.  Return EAGAIN and let
	 * Unikraft's poll/scheduler layer handle the wait.
	 */
	{
		int ready = hostsock_ready(sock, POLLIN);

		if (!(ready & HOSTSOCK_READY_IN))
			return ERR2PTR(-EAGAIN);
	}

	struct hl_param p[1];
	__u8 buf[64];
	__sz len;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = parent->host_fd;

	int rc = hl_hcall_net_vecbytes("net_accept", p, 1, buf, sizeof(buf), &len);
	if (rc < 0)
		return ERR2PTR(rc);

	if (len < 4)
		return ERR2PTR(-EIO);

	__s32 new_fd = rd_i32(buf, 0);

	/* Taking a connection can leave none pending: ask again, or the
	 * listener stays readable and the next accept() blocks for good.
	 */
	hostsock_refresh(sock, POLLIN);
	if (new_fd < 0)
		return ERR2PTR(new_fd);

	/* Keep the peer: it is all getpeername() can answer once the host
	 * end is gone after a restore.
	 */
	if (len > 4)
		unpack_addr(buf, len, 4, (struct sockaddr *)&peer, &peer_len);
	else
		peer_len = 0;
	if (addr && addrlen && peer_len) {
		socklen_t n = *addrlen < peer_len ? *addrlen : peer_len;

		memcpy(addr, &peer, n);
		*addrlen = peer_len;
	}

	hs = hs_new(new_fd, parent->family, parent->type, parent->protocol);
	if (unlikely(!hs)) {
		hc_close(new_fd);
		return ERR2PTR(-ENOMEM);
	}
	hs->state = HS_CONNECTED;
	hs_remember(&hs->peer, &hs->peer_len, (struct sockaddr *)&peer,
		    peer_len);
	return hs;
}

static int
hostsock_connect(posix_sock *sock,
		 const struct sockaddr *addr, socklen_t addrlen)
{
	struct hostsock *hs = hs_of(sock);
	int err;

	if (hs->state == HS_DEAD)
		return -EPIPE;
	/* connect(2) with AF_UNSPEC dissolves a datagram socket's association
	 * (POSIX, and Linux, where glibc's getaddrinfo() relies on it to probe
	 * every candidate through one socket: it disconnects between an IPv6
	 * and an IPv4 candidate so the next connect picks a source address of
	 * the new family).  The host forgets the peer; the socket keeps the
	 * address the guest bound, and a restore re-creates it as such.
	 */
	if (addr && addrlen >= sizeof(addr->sa_family) &&
	    addr->sa_family == AF_UNSPEC) {
		/* The low byte is the type; the upper bits are SOCK_NONBLOCK
		 * and SOCK_CLOEXEC.
		 */
		if ((hs->type & 0xff) != SOCK_DGRAM)
			return -EOPNOTSUPP;
		err = hc_disconnect(hs->host_fd);
		if (err)
			return err;
		hs->peer_len = 0;
		hs->state = hs->local_len ? HS_BOUND : HS_FRESH;
		return 0;
	}
	/* The host starts the handshake and answers -EINPROGRESS while it is
	 * under way, as a non-blocking connect(2) does; posix-socket then
	 * polls for writability and reads SO_ERROR, so the thread parks and
	 * the vCPU is not held for the peer.  The peer is recorded at once:
	 * it is what getpeername() and a restore need, and a handshake still
	 * pending at a snapshot could not complete on the new host anyway.
	 */
	err = hc_addr_op("net_connect", hs->host_fd, addr, addrlen);
	if (err && err != -EINPROGRESS)
		return err;
	hs_remember(&hs->peer, &hs->peer_len, addr, addrlen);
	hs->state = HS_CONNECTED;
	/* The readiness published at creation is an unconnected socket's:
	 * writable and hung up, as the host reports a closed TCP socket.
	 * The handshake makes it stale, and the poll layer trusts the
	 * published bits, so a poll for POLLOUT would return at once with
	 * SO_ERROR still 0 and the caller would believe it connected.
	 * Refresh from the host now: nothing is ready until it says so.
	 */
	if (err == -EINPROGRESS)
		hostsock_refresh(sock, POLLIN | POLLOUT);
	return err;
}

static int
hostsock_shutdown(posix_sock *sock, int how)
{
	struct hl_param p[2];
	__s32 ret;

	if (sock_dead(sock))
		return 0;

	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT; p[1].i32_val = how;

	int rc = hl_hcall_net_int("net_shutdown", p, 2, &ret);
	if (rc < 0)
		return rc;

	return ret < 0 ? ret : 0;
}

static ssize_t
hostsock_sendto(posix_sock *sock, const void *buf, size_t len,
		int flags __unused,
		const struct sockaddr *dest_addr, socklen_t addrlen)
{
	if (sock_dead(sock))
		return -EPIPE;

	/* A resolver must be able to send its first UDP query before the
	 * worker publishes writability. Keep stream backpressure on the
	 * existing poll/retry path.
	 */
	if ((hs_of(sock)->type & 0xff) != SOCK_DGRAM &&
	    !(hostsock_ready(sock, POLLOUT) & HOSTSOCK_READY_OUT))
		return -EAGAIN;

	/* Cap to what one call carries: a short send is legitimate, and
	 * sendall() loops retry.
	 */
	if (len > g_payload_max)
		len = g_payload_max;

	if (dest_addr) {
		/* sendto with destination */
		int family, port;
		char addrbuf[64];
		int err = format_addr(dest_addr, addrlen, &family, addrbuf,
				      sizeof(addrbuf), &port);
		if (err)
			return err;

		struct hl_param p[5];
		__s32 ret;

		p[0].type = HL_PV_HLINT;     p[0].i32_val = sock_fd(sock);
		p[1].type = HL_PV_HLVECBYTES; p[1].vec.ptr = (const __u8 *)buf;
					       p[1].vec.len = len;
		p[2].type = HL_PV_HLINT;      p[2].i32_val = family;
		p[3].type = HL_PV_HLSTRING;   p[3].str.ptr = addrbuf;
					       p[3].str.len = strlen(addrbuf);
		p[4].type = HL_PV_HLINT;      p[4].i32_val = port;

#if CONFIG_LIBDEVFS
		{
			int rc = hl_hcall_async_int("net_sendto_async", p, 5, &ret);

			if (rc < 0)
				return rc;
		}
#else
		if (hl_hcall_int("net_sendto", p, 5, &ret) < 0)
			return -EIO;
#endif

		hostsock_sent(sock, ret, len);
		return ret;
	} else {
		/* send (no destination) */
		struct hl_param p[2];
		__s32 ret;

		p[0].type = HL_PV_HLINT;     p[0].i32_val = sock_fd(sock);
		p[1].type = HL_PV_HLVECBYTES; p[1].vec.ptr = (const __u8 *)buf;
					       p[1].vec.len = len;

#if CONFIG_LIBDEVFS
		{
			int rc = hl_hcall_async_int("net_send_async", p, 2, &ret);

			if (rc < 0)
				return rc;
		}
#else
		if (hl_hcall_int("net_send", p, 2, &ret) < 0)
			return -EIO;
#endif

		hostsock_sent(sock, ret, len);
		return ret;
	}
}

static ssize_t
hostsock_recvfrom(posix_sock *sock, void *restrict buf, size_t len,
		  int flags __unused,
		  struct sockaddr *from, socklen_t *restrict fromlen)
{
	/* The host end went away with the process that was checkpointed:
	 * end of file, the same as a peer that closed.
	 */
	if (sock_dead(sock))
		return 0;

	/*
	 * Check readiness — a blocking recv host call would freeze the
	 * entire VM.  See the comment in hostsock_accept4.
	 */
	{
		int ready = hostsock_ready(sock, POLLIN);

		if (!(ready & HOSTSOCK_READY_IN))
			return -EAGAIN;
	}

	struct hl_param p[2];
	__sz rlen;

	/* Ask for what a result carries beside its header. */
	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT;
	p[1].i32_val = MIN(len, g_payload_max - HOSTSOCK_RECV_HDR - 1);

	int rc = hl_hcall_net_vecbytes("net_recvfrom", p, 2,
				      g_recv_buf, g_payload_max, &rlen);
	if (rc < 0)
		return rc;

	if (rlen < 4)
		return -EIO;

	__s32 nbytes = rd_i32(g_recv_buf, 0);

	/* Clear stale readiness and request a worker probe to rearm host
	 * interests. Refresh never parks or touches g_recv_buf; copy the
	 * received bytes below before another guest thread can use it.
	 */
	hostsock_refresh(sock, POLLIN);
	if (nbytes < 0)
		return nbytes;

	/* Decode the source address. */
	size_t addr_consumed = 0;

	if (rlen > 4 && from && fromlen)
		addr_consumed = unpack_addr(g_recv_buf, rlen, 4, from, fromlen);
	else if (rlen > 4)
		/* Skip the addr even if caller doesn't want it. */
		addr_consumed = 7 + (rlen > 10 ? g_recv_buf[10] : 0);

	/* Copy received data. */
	size_t data_off = 4 + addr_consumed;
	size_t data_avail = rlen > data_off ? rlen - data_off : 0;
	size_t copy = data_avail < len ? data_avail : len;

	if (copy > 0)
		memcpy(buf, g_recv_buf + data_off, copy);

	return (ssize_t)copy;
}

static ssize_t
hostsock_write(posix_sock *sock, const struct iovec *iov, size_t iovcnt)
{
	if (sock_dead(sock))
		return -EPIPE;

	if ((hs_of(sock)->type & 0xff) != SOCK_DGRAM &&
	    !(hostsock_ready(sock, POLLOUT) & HOSTSOCK_READY_OUT))
		return -EAGAIN;

	/* Gather all iovecs into a single buffer and call net_send. */
	size_t total = 0;

	for (size_t i = 0; i < iovcnt; i++)
		total += iov[i].iov_len;

	if (total > g_payload_max) {
		uk_pr_warn("hostsock: write truncated from %zu to %zu bytes\n",
			   total, g_payload_max);
		total = g_payload_max;
	}

	size_t off = 0;

	for (size_t i = 0; i < iovcnt && off < total; i++) {
		size_t chunk = iov[i].iov_len;

		if (off + chunk > total)
			chunk = total - off;
		memcpy(g_send_buf + off, iov[i].iov_base, chunk);
		off += chunk;
	}

	struct hl_param p[2];
	__s32 ret;

	p[0].type = HL_PV_HLINT;      p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLVECBYTES; p[1].vec.ptr = g_send_buf;
				       p[1].vec.len = off;

#if CONFIG_LIBDEVFS
	{
		int rc = hl_hcall_async_int("net_send_async", p, 2, &ret);

		if (rc < 0)
			return rc;
	}
#else
	if (hl_hcall_int("net_send", p, 2, &ret) < 0)
		return -EIO;
#endif

	hostsock_sent(sock, ret, off);
	return ret;
}

static ssize_t
hostsock_read(posix_sock *sock, const struct iovec *iov, size_t iovcnt)
{
	if (iovcnt == 0)
		return 0;

	/* Read into the first iovec only, clamped to its actual size.
	 * POSIX allows short reads, so the caller retries as needed. */
	return hostsock_recvfrom(sock, iov[0].iov_base, iov[0].iov_len,
				 0, NULL, NULL);
}

static int
hostsock_close(posix_sock *sock)
{
	struct hostsock *hs = hs_of(sock);
	int fd = hs->state == HS_DEAD ? -1 : hs->host_fd;

	/* No guest resource or list entry may outlive a cancelled close. */
	hs_free(hs);
	return fd < 0 ? 0 : hc_close(fd);
}

static int
hostsock_getpeername(posix_sock *sock,
		    struct sockaddr *restrict addr,
		    socklen_t *restrict addrlen)
{
	struct hl_param p[1];
	__u8 buf[32];
	__sz len;

	if (sock_dead(sock)) {
		struct hostsock *hs = hs_of(sock);

		return hs_recall(&hs->peer, hs->peer_len, addr, addrlen);
	}

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = sock_fd(sock);

	int rc = hl_hcall_net_vecbytes("net_getpeername", p, 1,
				      buf, sizeof(buf), &len);
	if (rc < 0)
		return rc;

	if (len < 4)
		return -EIO;

	__s32 status = rd_i32(buf, 0);

	if (status < 0)
		return status;

	if (addr && addrlen)
		unpack_addr(buf, len, 4, addr, addrlen);

	return 0;
}

static int
hostsock_getsockname(posix_sock *sock,
		     struct sockaddr *restrict addr,
		     socklen_t *restrict addrlen)
{
	struct hl_param p[1];
	__u8 buf[32];
	__sz len;

	if (sock_dead(sock)) {
		struct hostsock *hs = hs_of(sock);

		return hs_recall(&hs->local, hs->local_len, addr, addrlen);
	}

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = sock_fd(sock);

	int rc = hl_hcall_net_vecbytes("net_getsockname", p, 1,
				      buf, sizeof(buf), &len);
	if (rc < 0)
		return rc;

	if (len < 4)
		return -EIO;

	__s32 status = rd_i32(buf, 0);

	if (status < 0)
		return status;

	if (addr && addrlen)
		unpack_addr(buf, len, 4, addr, addrlen);

	return 0;
}

static int
hostsock_getsockopt(posix_sock *sock, int level, int optname,
		    void *restrict optval, socklen_t *restrict optlen)
{
	struct hl_param p[3];
	__s32 ret;

	/* Nothing left to ask about; report no pending error. */
	if (sock_dead(sock)) {
		if (optval && optlen && *optlen >= sizeof(int)) {
			*(int *)optval = 0;
			*optlen = sizeof(int);
		}
		return 0;
	}

	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT; p[1].i32_val = level;
	p[2].type = HL_PV_HLINT; p[2].i32_val = optname;

	int rc = hl_hcall_net_int("net_getsockopt", p, 3, &ret);
	if (rc < 0)
		return rc;

	if (ret < 0)
		return ret;

	/* Write the option value back. */
	if (optval && optlen && *optlen >= sizeof(int)) {
		*(int *)optval = ret;
		*optlen = sizeof(int);
	}

	return 0;
}

static int
hostsock_setsockopt(posix_sock *sock, int level, int optname,
		    const void *optval, socklen_t optlen)
{
	struct hostsock *hs = hs_of(sock);
	int value = 0;

	if (optval && optlen >= sizeof(int))
		value = *(const int *)optval;
	if (hs->state == HS_DEAD)
		return 0;
	struct hl_param p[4];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT; p[1].i32_val = level;
	p[2].type = HL_PV_HLINT; p[2].i32_val = optname;
	p[3].type = HL_PV_HLINT; p[3].i32_val = value;

	int rc = hl_hcall_net_int("net_setsockopt", p, 4, &ret);
	if (rc < 0)
		return rc;

	if (ret < 0)
		return ret;
	/* Only completed options belong in a restored listener's state. */
	if (level == SOL_SOCKET && optname == SO_REUSEADDR)
		hs->reuseaddr = value;
	else if (level == SOL_SOCKET && optname == SO_REUSEPORT)
		hs->reuseport = value;
	return 0;
}

static ssize_t
hostsock_sendmsg(posix_sock *sock, const struct msghdr *msg, int flags)
{
	/* Flatten msg_iov and delegate to sendto. */
	if (msg->msg_iovlen == 0)
		return 0;

	size_t total = 0;

	for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++)
		total += msg->msg_iov[i].iov_len;

	if (total > g_payload_max) {
		uk_pr_warn("hostsock: sendmsg truncated from %zu to %zu bytes\n",
			   total, g_payload_max);
		total = g_payload_max;
	}

	size_t off = 0;

	for (size_t i = 0; i < (size_t)msg->msg_iovlen && off < total; i++) {
		size_t chunk = msg->msg_iov[i].iov_len;

		if (off + chunk > total)
			chunk = total - off;
		memcpy(g_send_buf + off, msg->msg_iov[i].iov_base, chunk);
		off += chunk;
	}

	return hostsock_sendto(sock, g_send_buf, off, flags,
			       msg->msg_name, msg->msg_namelen);
}

static ssize_t
hostsock_recvmsg(posix_sock *sock, struct msghdr *msg, int flags)
{
	/* Receive into first iovec. */
	if (msg->msg_iovlen == 0)
		return 0;

	socklen_t addrlen = msg->msg_namelen;

	return hostsock_recvfrom(sock,
				msg->msg_iov[0].iov_base,
				msg->msg_iov[0].iov_len,
				flags,
				msg->msg_name, &addrlen);
}

static int
hostsock_ioctl(posix_sock *sock __unused, int request __unused,
	       void *argp __unused)
{
	return -ENOTSUP;
}

/*
 * Publish the host's answer as the socket's readiness state.
 *
 * The host poll result is authoritative and level-triggered, so a bit
 * that came back clear must be *cleared*, not merely left alone.  Only
 * ever setting bits latches a socket readable forever: POLLIN goes up
 * on the first connection or byte and never comes down, so poll() and
 * select() keep reporting the fd ready, the caller retries accept/recv,
 * hostsock re-checks with the host, gets "not ready" and returns EAGAIN
 * -- a livelock that never reaches the idle loop.  A listener that has
 * just accepted its only pending connection hits this every time.
 *
 * Clear first: a set is what wakes waiters, so raising the new edge
 * last avoids a spurious wake on a bit about to be dropped.
 *
 * Only the bits in @mask -- the ones the host was actually asked about --
 * are touched, so a POLLIN-only check leaves POLLOUT as it was.
 *
 * Returns the events now set, so callers can tell whether this socket
 * has anything to wake on.
 */
static unsigned hostsock_publish_events(posix_sock *sock, int revents,
				       int mask)
{
	struct hostsock *hs = hs_of(sock);
	unsigned want = ((mask & POLLIN) ? UKFD_POLLIN : 0)
		      | ((mask & POLLOUT) ? UKFD_POLLOUT : 0);
	unsigned set = (((revents & POLLIN) ? UKFD_POLLIN : 0)
		      | ((revents & POLLOUT) ? UKFD_POLLOUT : 0)) & want;
	unsigned clr;

	hs->revents = (hs->revents & ~mask & ~HOSTSOCK_ERR) | revents;
	/* Error, hang-up or a vanished socket: wake every waiter so the
	 * operation it retries reports the condition (see HOSTSOCK_ERR).
	 */
	if (revents & HOSTSOCK_ERR)
		set = want;
	clr = want & ~set;

	if (clr)
		posix_sock_event_clear(sock, clr);
	if (set)
		posix_sock_event_set(sock, set);

	return set;
}

static void
hostsock_poll_setup(posix_sock *sock)
{
	/* From here on the rescans below keep its events current. */
	hs_of(sock)->psock = sock;
	hostsock_refresh(sock, POLLIN | POLLOUT);
}

/*
 * Rescan every socket somebody has polled for readiness.  Called from
 * the platform's idle loop (and by the cooperative step pump on every
 * re-entry) so Unikraft's scheduler can wake threads that are blocked
 * on socket I/O.
 *
 * Returns 1 if any socket has pending events, 0 otherwise.
 */
int hostsock_rescan_events(void)
{
#if CONFIG_LIBDEVFS
	return 0;
#else
	struct hostsock *hs;
	int woke = 0;

	uk_list_for_each_entry(hs, &hostsock_all, list) {
		int revents;

		/* Never polled, or dead: published once then, nothing more
		 * can happen to it.
		 */
		if (!hs->psock || hs->state == HS_DEAD)
			continue;
		revents = hostsock_check_ready(hs->host_fd, POLLIN | POLLOUT);
		if (hostsock_publish_events(hs->psock, revents,
					    POLLIN | POLLOUT))
			woke = 1;
	}

	hostsock_wake_waiter();
	return woke;
#endif
}

#if CONFIG_LIBDEVFS
/* Snapshot IDs, not socket pointers: close and restore may run while parked.
 * Only the worker publishes probe results, and a mutation invalidates its scan.
 */
static int hostsock_scan(void)
{
	struct hostsock *hs;
	__u64 generation = hostsock_generation;
	/* Leave room for the batch and typed poll control headers. */
	__sz count = 0, pos = 0, max = (hl_hcall_max_payload() - 64) / 8;
	__u8 *requests, *reply;
	int rc = 0;

	uk_list_for_each_entry(hs, &hostsock_all, list)
		if (hs->psock && hs->state != HS_DEAD)
			count++;
	if (!count)
		return 0;
	requests = uk_malloc(uk_alloc_get_default(), count * 8);
	reply = uk_malloc(uk_alloc_get_default(), 4 + MIN(count, max) * 2);
	if (!requests || !reply)
		UK_CRASH("hostsock: cannot allocate readiness scan\n");
	uk_list_for_each_entry(hs, &hostsock_all, list) {
		if (!hs->psock || hs->state == HS_DEAD)
			continue;
		__u32 fd = hs->host_fd;
		__u8 entry[8] = { fd, fd >> 8, fd >> 16, fd >> 24,
				  POLLIN | POLLOUT, 0, 0, 0 };

		memcpy(requests + pos++ * 8, entry, sizeof(entry));
	}
	for (pos = 0; pos < count; ) {
		__sz n = MIN(count - pos, max), len;
		struct hl_param p[2] = {
			{ .type = HL_PV_HLVECBYTES,
			  .vec = { requests + pos * 8, n * 8 } },
			{ .type = HL_PV_HLINT, .i32_val = 0 },
		};

		rc = hl_hcall_net_vecbytes("net_poll", p, 2, reply,
					   4 + n * 2, &len);
		if (rc < 0)
			break;
		if (generation != hostsock_generation) {
			rc = -EINTR;
			break;
		}
		if (len != 4 + n * 2 || rd_i32(reply, 0) < 0) {
			rc = -EIO;
			break;
		}
		for (__sz i = 0; i < n; i++) {
			int fd = rd_i32(requests, (pos + i) * 8);
			int events = reply[4 + i * 2] | reply[5 + i * 2] << 8;

			uk_list_for_each_entry(hs, &hostsock_all, list)
				if (hs->host_fd == fd && hs->psock) {
					hostsock_publish_events(hs->psock, events,
								POLLIN | POLLOUT);
					break;
				}
		}
		pos += n;
	}
	uk_free(uk_alloc_get_default(), requests);
	uk_free(uk_alloc_get_default(), reply);
	return rc;
}

/* A readiness wait is idempotent: EINTR simply rechecks the restored sockets.
 * The socket operations remain nonblocking, including poll/select callers.
 * The completion pump rescans sockets before scheduling this thread again.
 */
static void hostsock_wait_loop(void *arg __unused)
{
	for (;;) {
		__s32 result;
		int rc;
		__u64 generation;

		hostsock_waiting = 1;
		rc = hostsock_scan();
		if (rc == -EINTR)
			continue;
		if (rc < 0)
			UK_CRASH("hostsock: readiness scan failed (%d)\n", rc);
		generation = hostsock_generation;
		hostsock_waiting = 2;
		rc = hl_hcall_async_int("net_wait_async", NULL, 0, &result);
		hostsock_waiting = 0;
		if (rc < 0)
			result = rc;
		if (result == -EINTR)
			continue;
		if (!result || result == -EOPNOTSUPP) {
			if (generation != hostsock_generation)
				continue;
			uk_thread_block(uk_thread_current());
			uk_sched_yield();
			continue;
		}
		if (result < 0)
			UK_CRASH("hostsock: readiness wait failed (%d)\n", result);
	}
}
#endif

/* ── Snapshot restore ────────────────────────────────────────────── */

/* Open, bind and listen a socket equal to @hs on the fresh host, with
 * the reuse options the guest had set plus SO_REUSEADDR, since the old
 * incarnation's connections may linger in TIME_WAIT on the same port.
 */
static void hs_recreate(struct hostsock *hs)
{
	int id = hc_socket(hs->family, hs->type, hs->protocol);

	if (id < 0)
		goto dead;
	if (hs->reuseaddr || hs->state != HS_FRESH)
		hc_setsockopt(id, SOL_SOCKET, SO_REUSEADDR, 1);
	if (hs->reuseport)
		hc_setsockopt(id, SOL_SOCKET, SO_REUSEPORT, 1);
	if (hs->state != HS_FRESH &&
	    hc_addr_op("net_bind", id, (struct sockaddr *)&hs->local,
		       hs->local_len) < 0)
		goto close_dead;
	if (hs->state == HS_LISTENING && hc_listen(id, hs->backlog) < 0)
		goto close_dead;
	hs->host_fd = id;
	return;

close_dead:
	hc_close(id);
dead:
	uk_pr_err("hostsock: cannot re-create a %s socket after restore\n",
		  hs->state == HS_LISTENING ? "listening" :
		  hs->state == HS_BOUND ? "bound" : "fresh");
	hs->host_fd = -1;
	hs->state = HS_DEAD;
}

/*
 * The host has restored this guest from a snapshot.  Every host socket
 * the guest held belonged to the process that took the snapshot, so:
 *
 *   listeners and bound sockets are opened, bound and listened again
 *   under the same address -- a server keeps accepting without knowing
 *   anything happened;
 *
 *   unbound sockets are opened again;
 *
 *   connections cannot come back, their peers are gone with the old host,
 *   so they become HS_DEAD: reads return EOF, writes EPIPE, getpeername()
 *   still answers, and any thread parked on one is woken so a server gets
 *   back to accept().
 */
void hostsock_resume(void)
{
	struct hostsock *hs;

	hostsock_wake_waiter();
	uk_list_for_each_entry(hs, &hostsock_all, list) {
		switch (hs->state) {
		case HS_CONNECTED:
			hs->host_fd = -1;
			hs->state = HS_DEAD;
			break;
		case HS_FRESH:
		case HS_BOUND:
		case HS_LISTENING:
			hs_recreate(hs);
			break;
		case HS_DEAD:
			break;
		}
	}
	/* Wake whoever is parked on a connection that just died. */
	uk_list_for_each_entry(hs, &hostsock_all, list)
		if (hs->psock && hs->state == HS_DEAD)
			hostsock_publish_events(hs->psock,
						POLLIN | POLLOUT | POLLHUP,
						POLLIN | POLLOUT);
}

/* ── Driver registration ─────────────────────────────────────────── */

static const struct posix_socket_ops hostsock_ops = {
	.init          = NULL,
	.create        = hostsock_create,
	.accept4       = hostsock_accept4,
	.bind          = hostsock_bind,
	.shutdown      = hostsock_shutdown,
	.getpeername   = hostsock_getpeername,
	.getsockname   = hostsock_getsockname,
	.getsockopt    = hostsock_getsockopt,
	.setsockopt    = hostsock_setsockopt,
	.connect       = hostsock_connect,
	.listen        = hostsock_listen,
	.recvfrom      = hostsock_recvfrom,
	.recvmsg       = hostsock_recvmsg,
	.sendmsg       = hostsock_sendmsg,
	.sendto        = hostsock_sendto,
	.socketpair    = NULL,
	.socketpair_post = NULL,
	.write         = hostsock_write,
	.read          = hostsock_read,
	.close         = hostsock_close,
	.ioctl         = hostsock_ioctl,
#if CONFIG_LIBPOSIX_SOCKET_POLLED
	.poll          = NULL,
#endif
	.poll_setup    = hostsock_poll_setup,
};

/* Register for AF_INET */
POSIX_SOCKET_FAMILY_REGISTER(AF_INET, &hostsock_ops);

/* Register for AF_INET6 */
POSIX_SOCKET_FAMILY_REGISTER(AF_INET6, &hostsock_ops);
