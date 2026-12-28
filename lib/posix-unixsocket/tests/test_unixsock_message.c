/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/crash.h>
#include <uk/posix-fdtab.h>
#include <uk/socket.h>
#include <uk/syscall.h>
#include <uk/test.h>

UK_TESTCASE(unixsock_message, preserves_empty_and_truncated_datagrams)
{
	char payload[] = "abc";
	char received = 0;
	struct iovec iov = { .iov_base = payload };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
	int pair[2];
	ssize_t ret;

	if (uk_sys_socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair))
		UK_CRASH("Cannot create UNIX datagram test sockets\n");

	ret = uk_syscall_r_sendmsg(pair[0], (long)&msg, 0);
	UK_TEST_EXPECT_ZERO(ret);
	iov.iov_len = 3;
	ret = uk_syscall_r_sendmsg(pair[0], (long)&msg, 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, 3);

	iov.iov_base = payload + 2;
	iov.iov_len = 1;
	ret = uk_syscall_r_sendmsg(pair[0], (long)&msg, 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, 1);

	iov.iov_base = &received;
	ret = uk_syscall_r_recvmsg(pair[1], (long)&msg, MSG_TRUNC);
	UK_TEST_EXPECT_ZERO(ret);
	UK_TEST_EXPECT_ZERO(msg.msg_flags);
	ret = uk_syscall_r_recvmsg(pair[1], (long)&msg, MSG_TRUNC);
	UK_TEST_EXPECT_SNUM_EQ(ret, 3);
	UK_TEST_EXPECT(msg.msg_flags & MSG_TRUNC);
	UK_TEST_EXPECT_SNUM_EQ(received, 'a');
	ret = uk_syscall_r_recvmsg(pair[1], (long)&msg, 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, 1);
	UK_TEST_EXPECT_ZERO(msg.msg_flags);
	UK_TEST_EXPECT_SNUM_EQ(received, 'c');
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[0]));
	UK_TEST_EXPECT_ZERO(uk_sys_close(pair[1]));
}

uk_testsuite_register(unixsock_message, NULL);
