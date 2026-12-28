/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <fcntl.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/crash.h>
#include <uk/file/nops.h>
#include <uk/posix-fdtab.h>
#include <uk/socket_driver.h>
#include <uk/syscall.h>
#include <uk/test.h>

#define RIGHTS_TEST_CHAIN_LEN 32

union rights_buffer {
	struct cmsghdr align;
	unsigned char bytes[CMSG_SPACE(2 * sizeof(int))];
};

struct counted_file {
	struct uk_file file;
	struct uk_file_state state;
	uk_file_refcnt ref;
	unsigned int released;
};

static ssize_t counted_read(const struct uk_file *f __unused,
			    const struct iovec *iov, size_t iovcnt,
			    size_t off, long flags __unused)
{
	if (!iovcnt || !iov[0].iov_len || off >= 2)
		return 0;
	*(char *)iov[0].iov_base = "AB"[off];
	return 1;
}

static const struct uk_file_ops counted_ops = {
	.read = counted_read,
	.write = uk_file_nop_write,
	.mem = uk_file_nop_mem,
	.getstat = uk_file_nop_getstat,
	.setstat = uk_file_nop_setstat,
	.ctl = uk_file_nop_ctl,
};

static void counted_release(const struct uk_file *f, int what)
{
	struct counted_file *counted = f->node;

	if (what & UK_FILE_RELEASE_RES)
		counted->released++;
}

static int counted_open(struct counted_file *counted)
{
	int fd;

	counted->state = UK_FILE_STATE_INIT_VALUE(counted->state);
	counted->ref = UK_FILE_REFCNT_INIT_VALUE(counted->ref);
	counted->released = 0;
	counted->file = (struct uk_file){
		.node = counted,
		.ops = &counted_ops,
		.refcnt = &counted->ref,
		.state = &counted->state,
		._release = counted_release,
	};
	fd = uk_fdtab_open(&counted->file, O_RDONLY);
	if (fd < 0)
		UK_CRASH("Cannot open counted test file\n");
	uk_file_release(&counted->file);
	return fd;
}

static void stream_pair(int pair[2])
{
	if (uk_sys_socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair))
		UK_CRASH("Cannot create UNIX stream test sockets\n");
}

static ssize_t send_rights(int sock, const int *fds, size_t count)
{
	union rights_buffer buffer = {
		.align = {
			.cmsg_len = CMSG_LEN(count * sizeof(*fds)),
			.cmsg_level = SOL_SOCKET,
			.cmsg_type = SCM_RIGHTS,
		},
	};
	char byte = 'R';
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = buffer.bytes,
		.msg_controllen = CMSG_SPACE(count * sizeof(*fds)),
	};

	memcpy(CMSG_DATA(&buffer.align), fds, count * sizeof(*fds));
	return uk_syscall_r_sendmsg(sock, (long)&msg, MSG_DONTWAIT);
}

static int received_fd(struct msghdr *msg)
{
	struct cmsghdr *header = CMSG_FIRSTHDR(msg);
	int fd;

	if (!header || msg->msg_controllen < CMSG_LEN(sizeof(fd)) ||
	    header->cmsg_len != CMSG_LEN(sizeof(fd)) ||
	    header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS)
		return -1;
	memcpy(&fd, CMSG_DATA(header), sizeof(fd));
	return fd;
}

UK_TESTCASE(unixsock_rights, transfers_shared_description_and_cloexec)
{
	struct counted_file counted;
	union rights_buffer buffer;
	char byte = 0;
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = buffer.bytes,
		.msg_controllen = sizeof(buffer.bytes),
	};
	int pair[2], source, received;
	ssize_t ret;

	stream_pair(pair);
	source = counted_open(&counted);
	UK_TEST_EXPECT_SNUM_EQ(send_rights(pair[0], &source, 1), 1);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_read(source, (long)&byte, 1), 1);
	UK_TEST_EXPECT_SNUM_EQ(byte, 'A');
	UK_TEST_EXPECT_ZERO(uk_sys_close(source));
	UK_TEST_EXPECT_ZERO(counted.released);
	ret = uk_syscall_r_recvmsg(pair[1], (long)&msg,
				   MSG_PEEK | MSG_DONTWAIT);
	UK_TEST_EXPECT_SNUM_LT(ret, 0);

	ret = uk_syscall_r_recvmsg(pair[1], (long)&msg, MSG_CMSG_CLOEXEC);
	UK_TEST_EXPECT_SNUM_EQ(ret, 1);
	UK_TEST_EXPECT_SNUM_EQ(byte, 'R');
	UK_TEST_EXPECT_ZERO(msg.msg_flags);
	received = received_fd(&msg);
	UK_TEST_EXPECT_SNUM_GE(received, 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_fdtab_getflags(received), O_CLOEXEC);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_read(received, (long)&byte, 1), 1);
	UK_TEST_EXPECT_SNUM_EQ(byte, 'B');
	UK_TEST_EXPECT_ZERO(uk_sys_close(received));
	UK_TEST_EXPECT_SNUM_EQ(counted.released, 1);
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[0]));
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[1]));
}

UK_TESTCASE(unixsock_rights, releases_truncated_rights)
{
	struct counted_file first, second;
	union rights_buffer buffer;
	char byte = 0;
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = buffer.bytes,
		.msg_controllen = CMSG_LEN(sizeof(int)),
	};
	int pair[2], fds[2], received;

	stream_pair(pair);
	fds[0] = counted_open(&first);
	fds[1] = counted_open(&second);
	UK_TEST_EXPECT_SNUM_EQ(send_rights(pair[0], fds, 2), 1);
	UK_TEST_EXPECT_ZERO(uk_sys_close(fds[0]));
	UK_TEST_EXPECT_ZERO(uk_sys_close(fds[1]));
	UK_TEST_EXPECT_ZERO(first.released);
	UK_TEST_EXPECT_ZERO(second.released);

	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_recvmsg(pair[1], (long)&msg, 0), 1);
	UK_TEST_EXPECT_SNUM_EQ(msg.msg_flags, MSG_CTRUNC);
	UK_TEST_EXPECT_SNUM_EQ(msg.msg_controllen, CMSG_LEN(sizeof(int)));
	UK_TEST_EXPECT_SNUM_EQ(second.released, 1);
	UK_TEST_EXPECT_ZERO(first.released);
	received = received_fd(&msg);
	UK_TEST_EXPECT_SNUM_GE(received, 0);
	UK_TEST_EXPECT_ZERO(uk_fdtab_getflags(received));
	UK_TEST_EXPECT_ZERO(uk_sys_close(received));
	UK_TEST_EXPECT_SNUM_EQ(first.released, 1);
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[0]));
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[1]));
}

UK_TESTCASE(unixsock_rights, releases_rights_when_fdtable_is_full)
{
	struct uk_alloc *alloc = uk_alloc_get_default();
	struct counted_file counted;
	union rights_buffer buffer;
	char byte = 0;
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = buffer.bytes,
		.msg_controllen = sizeof(buffer.bytes),
	};
	int pair[2], source, fd, *fillers;
	struct uk_ofile *filler;
	size_t used = 0;
	int close_result = 0;

	stream_pair(pair);
	source = counted_open(&counted);
	UK_TEST_EXPECT_SNUM_EQ(send_rights(pair[0], &source, 1), 1);
	UK_TEST_EXPECT_ZERO(uk_sys_close(source));
	UK_TEST_EXPECT_ZERO(counted.released);

	fillers = uk_malloc(alloc, CONFIG_LIBPOSIX_FDTAB_MAXFDS * sizeof(int));
	filler = uk_fdtab_get(pair[0]);
	if (!fillers || !filler)
		UK_CRASH("Cannot fill UNIX rights test descriptor table\n");
	for (;;) {
		uk_ofile_acquire(filler);
		fd = uk_fdtab_open_desc(filler, 0);
		if (fd < 0) {
			uk_ofile_release(filler);
			break;
		}
		fillers[used++] = fd;
	}
	UK_TEST_EXPECT_SNUM_EQ(fd, -ENFILE);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_recvmsg(pair[1], (long)&msg, 0), 1);
	UK_TEST_EXPECT_SNUM_EQ(byte, 'R');
	UK_TEST_EXPECT_SNUM_EQ(msg.msg_flags, MSG_CTRUNC);
	UK_TEST_EXPECT_ZERO(msg.msg_controllen);
	UK_TEST_EXPECT_SNUM_EQ(counted.released, 1);

	while (used)
		close_result |= uk_sys_close(fillers[--used]);
	UK_TEST_EXPECT_ZERO(close_result);
	uk_ofile_release(filler);
	uk_free(alloc, fillers);
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[0]));
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[1]));
}

UK_TESTCASE(unixsock_rights, releases_queued_chain_once)
{
	struct counted_file counted;
	int pairs[RIGHTS_TEST_CHAIN_LEN][2];
	int source;
	int sent = 0, closed = 0;

	for (size_t i = 0; i < ARRAY_SIZE(pairs); i++)
		stream_pair(pairs[i]);
	source = counted_open(&counted);
	for (size_t i = 0; i + 1 < ARRAY_SIZE(pairs); i++)
		sent += (send_rights(pairs[i][0], &pairs[i + 1][1], 1) == 1);
	sent += (send_rights(pairs[ARRAY_SIZE(pairs) - 1][0], &source, 1) == 1);
	UK_TEST_EXPECT_SNUM_EQ(sent, ARRAY_SIZE(pairs));
	UK_TEST_EXPECT_ZERO(uk_sys_close(source));

	for (size_t i = 0; i < ARRAY_SIZE(pairs); i++)
		closed |= uk_sys_close(pairs[i][0]);
	for (size_t i = 1; i < ARRAY_SIZE(pairs); i++)
		closed |= uk_sys_close(pairs[i][1]);
	UK_TEST_EXPECT_ZERO(closed);
	UK_TEST_EXPECT_ZERO(counted.released);
	UK_TEST_EXPECT_ZERO(uk_sys_close(pairs[0][1]));
	UK_TEST_EXPECT_SNUM_EQ(counted.released, 1);
}

UK_TESTCASE(unixsock_rights, drains_a_retained_socket)
{
	union rights_buffer buffer;
	char byte = 0;
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = buffer.bytes,
		.msg_controllen = sizeof(buffer.bytes),
	};
	const struct uk_file *file;
	struct uk_ofile *of;
	int pair[2], received, retained;
	ssize_t ret;

	stream_pair(pair);
	of = uk_fdtab_get(pair[1]);
	if (!of)
		UK_CRASH("Cannot inspect UNIX rights test receiver\n");
	file = of->file;
	uk_file_acquire_weak(file);
	uk_ofile_release(of);

	UK_TEST_EXPECT_SNUM_EQ(send_rights(pair[0], &pair[1], 1), 1);
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[0]));
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[1]));
	retained = uk_file_try_acquire(file);
	UK_TEST_EXPECT_SNUM_EQ(retained, 1);
	if (!retained)
		goto release_weak;

	/* The in-flight descriptor keeps the receiver alive. Drain it
	 * through the temporary file reference to release the cycle.
	 */
	uk_file_rlock(file);
	ret = posix_socket_recvmsg(file, &msg, MSG_DONTWAIT);
	uk_file_runlock(file);
	UK_TEST_EXPECT_SNUM_EQ(ret, 1);
	received = received_fd(&msg);
	UK_TEST_EXPECT_SNUM_GE(received, 0);
	UK_TEST_EXPECT_ZERO(uk_sys_close(received));
	uk_file_release(file);

	retained = uk_file_try_acquire(file);
	UK_TEST_EXPECT_ZERO(retained);
	if (retained)
		uk_file_release(file);

release_weak:
	uk_file_release_weak(file);
}

uk_testsuite_register(unixsock_rights, NULL);
