/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include <uk/atomic.h>
#include <uk/crash.h>
#include <uk/errptr.h>
#include <uk/plat/time.h>
#include <uk/posix-fdio.h>
#include <uk/posix-fdtab.h>
#include <uk/sched.h>
#include <uk/semaphore.h>
#include <uk/socket.h>
#include <uk/syscall.h>
#include <uk/test.h>

#define AF_TEST_TIMEOUT 32767
#define RECV_TIMEOUT_US 20000
#define SEND_TIMEOUT_US 30000
#define RELEASE_NS 300000000ULL
#define RELEASE_WAIT_NS 2000000000ULL

struct io_probe {
	struct timeval receive;
	struct timeval send;
	__nsec progress_at;
	unsigned int reads;
	unsigned int writes;
	unsigned int options;
	bool ready;
	bool repeated_ready;
};

static struct io_probe io_probe;

static bool can_transfer(const struct io_probe *probe)
{
	return uk_load_n(&probe->ready) ||
	       (probe->progress_at &&
		ukplat_monotonic_clock() >= probe->progress_at);
}

static void *probe_create(struct posix_socket_driver *driver __unused,
			  int family __unused, int type __unused,
			  int protocol __unused)
{
	return &io_probe;
}

static int probe_close(posix_sock *sock)
{
	(void)sock;
	return 0;
}

static void probe_poll_setup(posix_sock *sock)
{
	(void)sock;
}

static uk_pollevent probe_poll(posix_sock *sock, uk_pollevent mask)
{
	const struct io_probe *probe = posix_sock_get_data(sock);

	if (probe->repeated_ready || can_transfer(probe))
		return mask & (UKFD_POLLIN | UKFD_POLLOUT);
	return 0;
}

static int probe_getsockopt(posix_sock *sock, int level, int option,
			    void *restrict value, socklen_t *restrict length)
{
	struct io_probe *probe = posix_sock_get_data(sock);
	struct timeval *timeout = value;

	if (level != SOL_SOCKET || *length < sizeof(*timeout))
		return -EINVAL;
	switch (option) {
	case SO_RCVTIMEO:
		*timeout = probe->receive;
		break;
	case SO_SNDTIMEO:
		*timeout = probe->send;
		break;
	default:
		return -ENOPROTOOPT;
	}
	probe->options++;
	*length = sizeof(*timeout);
	return 0;
}

static ssize_t probe_recvfrom(posix_sock *sock, void *restrict buffer,
			      size_t len, int flags __unused,
			      struct sockaddr *from __unused,
			      socklen_t *restrict fromlen __unused)
{
	struct io_probe *probe = posix_sock_get_data(sock);

	probe->reads++;
	if (!can_transfer(probe))
		return -EAGAIN;
	if (!len)
		return 0;
	*(char *)buffer = 'A';
	return 1;
}

static ssize_t probe_sendto(posix_sock *sock, const void *buffer __unused,
			    size_t len, int flags __unused,
			    const struct sockaddr *addr __unused,
			    socklen_t addrlen __unused)
{
	struct io_probe *probe = posix_sock_get_data(sock);

	probe->writes++;
	return can_transfer(probe) ? !!len : -EAGAIN;
}

static ssize_t probe_read(posix_sock *sock, const struct iovec *iov,
			  size_t iovcnt __unused)
{
	return probe_recvfrom(sock, iov->iov_base, iov->iov_len, 0, NULL, NULL);
}

static ssize_t probe_write(posix_sock *sock, const struct iovec *iov,
			   size_t iovcnt __unused)
{
	return probe_sendto(sock, iov->iov_base, iov->iov_len, 0, NULL, 0);
}

static void *probe_accept(posix_sock *sock, struct sockaddr *addr __unused,
			  socklen_t *addrlen __unused, int flags __unused)
{
	struct io_probe *probe = posix_sock_get_data(sock);

	return can_transfer(probe) ? probe : ERR2PTR(-EAGAIN);
}

static const struct posix_socket_ops timeout_ops = {
	.create = probe_create,
	.accept4 = probe_accept,
	.close = probe_close,
	.getsockopt = probe_getsockopt,
	.poll_setup = probe_poll_setup,
	.poll = probe_poll,
	.recvfrom = probe_recvfrom,
	.sendto = probe_sendto,
	.read = probe_read,
	.write = probe_write,
};

POSIX_SOCKET_FAMILY_REGISTER(AF_TEST_TIMEOUT, &timeout_ops);

static void reset_probe(void)
{
	io_probe = (struct io_probe){
		.receive.tv_usec = RECV_TIMEOUT_US,
		.send.tv_usec = SEND_TIMEOUT_US,
	};
}

static int new_socket(void)
{
	int fd;

	reset_probe();
	fd = uk_sys_socket(AF_TEST_TIMEOUT, SOCK_STREAM, 0);
	if (fd < 0)
		UK_CRASH("Cannot create timeout test socket: %d\n", fd);
	return fd;
}

struct release_wait {
	struct uk_ofile *of;
	struct uk_semaphore done;
};

static void release_reaped(struct uk_thread *thread __unused, void *arg)
{
	struct release_wait *wait = arg;

	uk_semaphore_up(&wait->done);
}

static __noreturn void release_waiter(void *arg)
{
	struct release_wait *wait = arg;

	uk_sched_thread_sleep(RELEASE_NS);
	uk_store_n(&io_probe.ready, true);
	uk_file_event_set(wait->of->file, UKFD_POLLIN | UKFD_POLLOUT);
	uk_sched_thread_exit2(release_reaped, wait);
}

static void start_release(struct release_wait *wait, struct uk_ofile *of)
{
	wait->of = of;
	uk_semaphore_init(&wait->done, 0);
	if (!uk_sched_thread_create(uk_sched_current(), release_waiter, wait,
				    "socket-timeout-release"))
		UK_CRASH("Cannot schedule socket test release\n");
}

static void finish_release(struct release_wait *wait)
{
	if (uk_semaphore_down_to(&wait->done, RELEASE_WAIT_NS) == __NSEC_MAX)
		UK_CRASH("Socket test release thread did not exit\n");
}

UK_TESTCASE(socket_timeout, receive_expires_before_data_is_ready)
{
	struct release_wait wait;
	int fd = new_socket();
	struct uk_ofile *of = uk_fdtab_get(fd);
	char bytes[4];
	__nsec start, received_after;
	ssize_t received, ret;

	if (!of)
		UK_CRASH("Cannot get timeout test socket\n");

	/*
	 * Printing a result can take tens of milliseconds on a serial
	 * console. Finish both waits first, or the release overtakes them.
	 */
	start_release(&wait, of);
	start = ukplat_monotonic_clock();
	received = uk_syscall_r_recvfrom(fd, (long)bytes, sizeof(bytes), 0, 0,
					 0);
	received_after = ukplat_monotonic_clock() - start;
	ret = uk_sys_read(of, bytes, sizeof(bytes));
	UK_TEST_EXPECT_SNUM_EQ(received, -EAGAIN);
	UK_TEST_EXPECT_SNUM_GE(received_after, RECV_TIMEOUT_US * 1000ULL);
	UK_TEST_EXPECT_SNUM_EQ(ret, -EAGAIN);
	UK_TEST_EXPECT_SNUM_EQ(io_probe.options, 2);
	finish_release(&wait);

	UK_TEST_EXPECT_SNUM_EQ(uk_sys_read(of, bytes, sizeof(bytes)), 1);
	UK_TEST_EXPECT_SNUM_EQ(bytes[0], 'A');
	UK_TEST_EXPECT_SNUM_EQ(io_probe.options, 2);
	uk_ofile_release(of);
	UK_TEST_EXPECT_ZERO(uk_sys_close(fd));
}

UK_TESTCASE(socket_timeout, send_retries_share_one_deadline)
{
	static const char bytes[] = "ABC";
	int fd = new_socket();
	__nsec start;
	ssize_t ret;

	io_probe.repeated_ready = true;
	start = ukplat_monotonic_clock();
	io_probe.progress_at = start + RELEASE_NS;
	ret = uk_syscall_r_sendto(fd, (long)bytes, sizeof(bytes), 0, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, -EAGAIN);
	UK_TEST_EXPECT_SNUM_GE(ukplat_monotonic_clock() - start,
			       SEND_TIMEOUT_US * 1000ULL);
	UK_TEST_EXPECT_SNUM_GE(io_probe.writes, 2);
	UK_TEST_EXPECT_SNUM_EQ(io_probe.options, 1);

	io_probe.progress_at = 0;
	ret = uk_syscall_r_sendto(fd, (long)bytes, sizeof(bytes), MSG_DONTWAIT,
				  0, 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, -EAGAIN);
	UK_TEST_EXPECT_SNUM_EQ(io_probe.options, 1);
	UK_TEST_EXPECT_ZERO(uk_sys_close(fd));
}

UK_TESTCASE(socket_timeout, zero_timeout_waits_and_nonblocking_bypasses)
{
	struct release_wait wait;
	int fd = new_socket();
	struct uk_ofile *of = uk_fdtab_get(fd);
	char value = 'A';
	ssize_t ret;

	if (!of)
		UK_CRASH("Cannot get timeout test socket\n");
	of->mode |= O_NONBLOCK;
	ret = uk_sys_write(of, &value, sizeof(value));
	UK_TEST_EXPECT_SNUM_EQ(ret, -EAGAIN);
	UK_TEST_EXPECT_ZERO(io_probe.options);
	of->mode &= ~O_NONBLOCK;

	io_probe.send.tv_usec = 0;
	start_release(&wait, of);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_write(of, &value, sizeof(value)), 1);
	UK_TEST_EXPECT_SNUM_EQ(io_probe.options, 1);
	finish_release(&wait);
	uk_ofile_release(of);
	UK_TEST_EXPECT_ZERO(uk_sys_close(fd));
}

UK_TESTCASE(socket_timeout, accept_uses_the_listener_receive_timeout)
{
	struct release_wait wait;
	int fd = new_socket();
	struct uk_ofile *of = uk_fdtab_get(fd);
	__nsec start;
	int accepted;

	if (!of)
		UK_CRASH("Cannot get test listener\n");

	accepted = uk_sys_accept(of->file, 0, NULL, NULL, 0);
	UK_TEST_EXPECT_SNUM_EQ(accepted, -EAGAIN);
	if (accepted >= 0)
		uk_sys_close(accepted);
	UK_TEST_EXPECT_ZERO(io_probe.options);

	start_release(&wait, of);
	start = ukplat_monotonic_clock();
	accepted = uk_sys_accept(of->file, 1, NULL, NULL, SOCK_NONBLOCK);
	UK_TEST_EXPECT_SNUM_EQ(accepted, -EAGAIN);
	UK_TEST_EXPECT_SNUM_GE(ukplat_monotonic_clock() - start,
			       RECV_TIMEOUT_US * 1000ULL);
	if (accepted >= 0)
		uk_sys_close(accepted);
	UK_TEST_EXPECT_SNUM_EQ(io_probe.options, 1);

	finish_release(&wait);
	accepted = uk_sys_accept(of->file, 1, NULL, NULL, 0);
	UK_TEST_EXPECT_SNUM_GE(accepted, 0);
	if (accepted >= 0)
		UK_TEST_EXPECT_ZERO(uk_sys_close(accepted));
	UK_TEST_EXPECT_SNUM_EQ(io_probe.options, 1);
	uk_ofile_release(of);
	UK_TEST_EXPECT_ZERO(uk_sys_close(fd));
}

uk_testsuite_register(socket_timeout, NULL);
