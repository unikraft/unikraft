/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <string.h>
#include <uk/essentials.h>
#include <uk/posix-fdio.h>
#include <uk/posix-fdtab.h>
#include <uk/sched.h>
#include <uk/socket.h>
#include <uk/syscall.h>
#include <uk/test.h>

#define AF_TEST_CONNECT 32766

/* A driver that finishes a connection in the background */
static struct {
	posix_sock *sock;
	bool background;	/* connect() has to wait */
	int connect_ret;	/* Result of a connection attempt */
	int so_error;		/* Error of the connection */
	int getsockopt_ret;
	unsigned int connects;	/* Calls of the driver */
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
	test_conn.sock = sock;
	test_conn.connects++;
	/* The connection is already finished when the caller waits for it */
	if (!test_conn.background)
		posix_sock_event_set(sock, EPOLLOUT);
	return test_conn.connect_ret;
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

static int test_socket(void)
{
	memset(&test_conn, 0, sizeof(test_conn));
	test_conn.connect_ret = -EINPROGRESS;
	return uk_sys_socket(AF_TEST_CONNECT, SOCK_STREAM, 0);
}

static int test_do_connect(int fd)
{
	struct sockaddr addr = { .sa_family = AF_TEST_CONNECT };

	return uk_syscall_r_connect(fd, (long)&addr, sizeof(addr));
}

UK_TESTCASE(posix_socket_connect, blocking_connect_returns_result)
{
	int fd = test_socket();

	UK_TEST_ASSERT(fd >= 0);

	UK_TEST_EXPECT_ZERO(test_do_connect(fd));

	test_conn.so_error = ECONNREFUSED;
	UK_TEST_EXPECT_SNUM_EQ(test_do_connect(fd), -ECONNREFUSED);

	test_conn.getsockopt_ret = -ENOTSUP;
	UK_TEST_EXPECT_SNUM_EQ(test_do_connect(fd), -ENOTSUP);
	test_conn.getsockopt_ret = 0;

	uk_sys_close(fd);
}

/* Interrupt a connection attempt and finish it afterwards */
static int test_interrupted_connect(int fd, int result, int so_error)
{
	int ret;

	test_conn.background = true;
	uk_thread_interrupt(uk_thread_current());
	ret = test_do_connect(fd);

	test_conn.connect_ret = result;
	test_conn.so_error = so_error;
	posix_sock_event_set(test_conn.sock, EPOLLOUT);
	return ret;
}

UK_TESTCASE(posix_socket_connect, interrupted_connect_succeeds)
{
	int fd = test_socket();

	UK_TEST_ASSERT(fd >= 0);
	UK_TEST_EXPECT_SNUM_EQ(test_interrupted_connect(fd, -EISCONN, 0),
			       -EINTR);
	UK_TEST_EXPECT_ZERO(test_do_connect(fd));
	/* Only the first call after the interruption takes the result */
	UK_TEST_EXPECT_SNUM_EQ(test_do_connect(fd), -EISCONN);
	uk_sys_close(fd);
}

UK_TESTCASE(posix_socket_connect, interrupted_connect_fails)
{
	int fd = test_socket();

	UK_TEST_ASSERT(fd >= 0);
	UK_TEST_EXPECT_SNUM_EQ(test_interrupted_connect(fd, -ENOTCONN,
							ECONNREFUSED),
			       -EINTR);
	UK_TEST_EXPECT_SNUM_EQ(test_do_connect(fd), -ECONNREFUSED);
	UK_TEST_EXPECT_SNUM_EQ(test_conn.connects, 1);
	uk_sys_close(fd);
}

UK_TESTCASE(posix_socket_connect, interrupted_connect_error_was_read)
{
	int fd = test_socket();

	UK_TEST_ASSERT(fd >= 0);
	UK_TEST_EXPECT_SNUM_EQ(test_interrupted_connect(fd, -ENOTCONN, 0),
			       -EINTR);
	/* The application has read SO_ERROR before it calls connect() again */
	UK_TEST_EXPECT_SNUM_EQ(test_do_connect(fd), -ENOTCONN);
	uk_sys_close(fd);
}

uk_testsuite_register(posix_socket_connect, NULL);
