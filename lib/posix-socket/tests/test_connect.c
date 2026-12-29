/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/essentials.h>
#include <uk/posix-fdio.h>
#include <uk/posix-fdtab.h>
#include <uk/socket.h>
#include <uk/syscall.h>
#include <uk/test.h>

#define AF_TEST_CONNECT 32766

/* A driver that finishes a connection in the background */
static struct {
	int so_error;		/* Error of the connection */
	int getsockopt_ret;
} test_conn;

static void *test_create(struct posix_socket_driver *driver __unused,
			 int family __unused, int type __unused,
			 int protocol __unused)
{
	return &test_conn;
}

static int test_close(posix_sock *sock __unused)
{
	return 0;
}

static void test_poll_setup(posix_sock *sock __unused)
{ }

static int test_connect(posix_sock *sock,
			const struct sockaddr *addr __unused,
			socklen_t addr_len __unused)
{
	/* The connection is already finished when the caller waits for it */
	posix_sock_event_set(sock, EPOLLOUT);
	return -EINPROGRESS;
}

static int test_getsockopt(posix_sock *sock __unused, int level, int optname,
			   void *restrict optval,
			   socklen_t *restrict optlen __unused)
{
	if (test_conn.getsockopt_ret)
		return test_conn.getsockopt_ret;
	if (level != SOL_SOCKET || optname != SO_ERROR)
		return -ENOPROTOOPT;

	*(int *)optval = test_conn.so_error;
	test_conn.so_error = 0;
	return 0;
}

static const struct posix_socket_ops test_ops = {
	.create = test_create,
	.close = test_close,
	.poll_setup = test_poll_setup,
	.connect = test_connect,
	.getsockopt = test_getsockopt,
};

POSIX_SOCKET_FAMILY_REGISTER(AF_TEST_CONNECT, &test_ops);

static int test_do_connect(int fd)
{
	struct sockaddr addr = { .sa_family = AF_TEST_CONNECT };

	return uk_syscall_r_connect(fd, (long)&addr, sizeof(addr));
}

UK_TESTCASE(posix_socket_connect, blocking_connect_returns_result)
{
	int fd = uk_sys_socket(AF_TEST_CONNECT, SOCK_STREAM, 0);

	UK_TEST_ASSERT(fd >= 0);

	UK_TEST_EXPECT_ZERO(test_do_connect(fd));

	test_conn.so_error = ECONNREFUSED;
	UK_TEST_EXPECT_SNUM_EQ(test_do_connect(fd), -ECONNREFUSED);

	test_conn.getsockopt_ret = -ENOTSUP;
	UK_TEST_EXPECT_SNUM_EQ(test_do_connect(fd), -ENOTSUP);
	test_conn.getsockopt_ret = 0;

	uk_sys_close(fd);
}

uk_testsuite_register(posix_socket_connect, NULL);
