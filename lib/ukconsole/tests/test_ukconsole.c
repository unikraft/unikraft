/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#if CONFIG_LIBNOLIBC
#include <stdio.h>
#endif
#include <string.h>

#include <uk/arch/limits.h>
#include <uk/prio.h>
#include <uk/print.h>
#include <uk/console.h>
#include <uk/console/driver.h>
#include <uk/test.h>

#define UK_CONSOLE_TEST_BUF_SIZE 512
static char uk_console_test_out_buf[UK_CONSOLE_TEST_BUF_SIZE];
static char uk_console_test_in_buf[UK_CONSOLE_TEST_BUF_SIZE] =
	"Hello in!";

__ssz uk_console_test_out(struct uk_console *dev __unused,
			  const char *buf, __sz len)
{
	UK_ASSERT(len <= UK_CONSOLE_TEST_BUF_SIZE);

	for (__sz i = 0; i < len; i++)
		uk_console_test_out_buf[i] = buf[i];

	return len;
}

__ssz uk_console_test_in(struct uk_console *dev __unused,
			 char *buf, __sz len)
{
	UK_ASSERT(len <= UK_CONSOLE_TEST_BUF_SIZE);

	for (__sz i = 0; i < len; i++)
		buf[i] = uk_console_test_in_buf[i];

	return len;
}

static struct uk_console_ops uk_console_test_ops = {
	.out = uk_console_test_out,
	.in = uk_console_test_in
};

static struct uk_console uk_console_test_dev;

UK_TESTCASE(uk_console_testsuite, uk_console_devices)
{
	char buf[UK_CONSOLE_TEST_BUF_SIZE];

	uk_console_init(&uk_console_test_dev, "test", &uk_console_test_ops, 0,
			UK_CONSOLE_CLASS_NONE);
	uk_console_register(&uk_console_test_dev);

	UK_TEST_EXPECT(uk_console_get(uk_console_test_dev.id)
		== &uk_console_test_dev);

	uk_console_out_direct(uk_console_get(uk_console_test_dev.id),
			      "Hello out direct!", 15);
	UK_TEST_EXPECT_BYTES_EQ(uk_console_test_out_buf, "Hello out direct!",
				15);

	memset(buf, 0, UK_CONSOLE_TEST_BUF_SIZE);
	uk_console_in_direct(uk_console_get(uk_console_test_dev.id), buf, 9);
	UK_TEST_EXPECT_BYTES_EQ(buf, "Hello in!", 9);
}

UK_TESTCASE(uk_console_testsuite, uk_console_test_enumerate_devices)
{
	__u16 dev_cnt = uk_console_count();
	__u16 i;

	/* All devices with IDs in the range [0; dev_cnt) should exist */

	for (i = 0; i < dev_cnt; i++)
		UK_TEST_EXPECT_NOT_NULL(uk_console_get(i));

	UK_TEST_EXPECT_NULL(uk_console_get(dev_cnt));
}

#if CONFIG_LIBUKPRINT_PRINTK
#define CONSOLE_CAPTURE_LINES 4
#define CONSOLE_CAPTURE_LEN 640

struct console_test_record {
	char text[CONSOLE_CAPTURE_LEN];
	__sz len;
};

struct console_capture {
	struct uk_console dev;
	struct console_test_record records[CONSOLE_CAPTURE_LINES];
	__sz count;
	__bool active;
};

static struct console_capture line_capture;

static __isr __ssz capture_write(struct uk_console *dev, const char *buf,
				 __sz len)
{
	struct console_capture *capture =
		__containerof(dev, struct console_capture, dev);
	struct console_test_record *record;
	__sz index;

	if (!capture->active)
		return len;

	index = capture->count++;
	if (index >= ARRAY_SIZE(capture->records))
		return len;

	record = &capture->records[index];
	record->len = MIN(len, sizeof(record->text) - 1);
	for (__sz i = 0; i < record->len; i++)
		record->text[i] = buf[i];
	record->text[record->len] = '\0';
	return len;
}

static const struct uk_console_ops capture_ops = {
	.out = capture_write,
	.emerg_out = capture_write,
};

static __bool is_captured_line(const struct console_test_record *record,
			       const char *body)
{
	const char *end;

	if (!record->len || !strstr(record->text, body))
		return __false;

	end = &record->text[record->len - 1];
	if (memchr(record->text, '\0', record->len) ||
	    memchr(record->text, '\n', record->len) != end)
		return __false;
#if !CONFIG_LIBUKPRINT_NOCARRIAGERETURN
	if (record->len < 2 || end[-1] != '\r')
		return __false;
#endif
	return __true;
}

UK_TESTCASE(uk_console_testsuite, writes_complete_kernel_lines)
{
	struct console_capture *capture = &line_capture;
	char long_message[256];

	uk_console_init(&capture->dev, "capture", &capture_ops,
			UK_CONSOLE_FLAG_STDOUT | UK_CONSOLE_FLAG_EMERG_STDOUT,
			UK_CONSOLE_CLASS_NONE);
	uk_console_register(&capture->dev);

	/* Start both writers at a line boundary. */
	uk_pr_crit("Kernel console line capture\n");
	uk_pr_crit_isr("Emergency console line capture\n");

	capture->active = __true;
	uk_pr_crit("first console line\nsecond console line\n");
	uk_pr_crit_isr("emergency console line\n");
	memset(long_message, 'x', sizeof(long_message) - 1);
	long_message[sizeof(long_message) - 1] = '\0';
	uk_pr_crit("%s\n", long_message);
	capture->active = __false;
	uk_console_unregister(&capture->dev);

	UK_TEST_EXPECT_SNUM_EQ(capture->count, CONSOLE_CAPTURE_LINES);
	UK_TEST_EXPECT(is_captured_line(&capture->records[0],
					"first console line"));
	UK_TEST_EXPECT(is_captured_line(&capture->records[1],
					"second console line"));
	UK_TEST_EXPECT(is_captured_line(&capture->records[2],
					"emergency console line"));
	UK_TEST_EXPECT(is_captured_line(&capture->records[3], "xxxxxxxx"));
}
#endif /* CONFIG_LIBUKPRINT_PRINTK */

struct vector_console {
	struct uk_console dev;
	char bytes[8];
	__sz room;
	__sz written;
	unsigned int calls;
	unsigned int masked_calls;
	unsigned int fail_at;
};

static __isr __ssz vector_console_write(struct uk_console *dev,
					const char *buf, __sz len)
{
	struct vector_console *test =
		__containerof(dev, struct vector_console, dev);

	test->calls++;
	test->masked_calls += !!uk_lcpu_irqs_disabled();
	if (test->calls == test->fail_at)
		return -EIO;
	len = MIN(len, test->room);
	for (__sz i = 0; i < len; i++)
		test->bytes[test->written + i] = buf[i];
	test->written += len;
	test->room -= len;
	return len;
}

static const struct uk_console_ops vector_ops = {
	.out = vector_console_write,
	.emerg_out = vector_console_write,
};

UK_TESTCASE(uk_console_testsuite, writes_vectors_with_irqs_masked)
{
	struct vector_console test = { .room = sizeof(test.bytes) };
	const struct uk_console_iovec line[] = {
		{ .buf = "ab", .len = 2 },
		{ .buf = "\r\n", .len = 2 },
	};
	int masked_before = uk_lcpu_irqs_disabled();
	__ssz ret;

	uk_console_init(&test.dev, "vector", &vector_ops, 0,
			UK_CONSOLE_CLASS_NONE);
	ret = uk_console_out_directv(&test.dev, line, ARRAY_SIZE(line));
	UK_TEST_EXPECT_SNUM_EQ(ret, 4);
	UK_TEST_EXPECT_SNUM_EQ(uk_console_emerg_out_direct(&test.dev, "!", 1),
			       1);
	UK_TEST_EXPECT_SNUM_EQ(test.calls, 3);
	UK_TEST_EXPECT_SNUM_EQ(test.masked_calls, 3);
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_irqs_disabled(), masked_before);
	UK_TEST_EXPECT_BYTES_EQ(test.bytes, "ab\r\n!", 5);
}

UK_TESTCASE(uk_console_testsuite, validates_vectors_and_handles_short_writes)
{
	struct vector_console test = { .room = 3 };
	const struct uk_console_iovec line[] = {
		{ .buf = "ab", .len = 2 },
		{ .buf = "\r\n", .len = 2 },
		{ .buf = "ignored", .len = 7 },
	};
	const struct uk_console_iovec invalid[] = {
		{ .buf = "a", .len = 1 },
		{ .buf = NULL, .len = 1 },
	};
	const struct uk_console_iovec overflow[] = {
		{ .buf = "a", .len = (__sz)__SSZ_MAX },
		{ .buf = "b", .len = 1 },
	};
	__ssz ret;

	uk_console_init(&test.dev, "short", &vector_ops, 0,
			UK_CONSOLE_CLASS_NONE);
	ret = uk_console_out_directv(&test.dev, invalid, ARRAY_SIZE(invalid));
	UK_TEST_EXPECT_SNUM_EQ(ret, -EINVAL);
	ret = uk_console_out_directv(&test.dev, overflow, ARRAY_SIZE(overflow));
	UK_TEST_EXPECT_SNUM_EQ(ret, -EOVERFLOW);
	UK_TEST_EXPECT_ZERO(test.calls);

	ret = uk_console_out_directv(&test.dev, line, ARRAY_SIZE(line));
	UK_TEST_EXPECT_SNUM_EQ(ret, 3);
	UK_TEST_EXPECT_SNUM_EQ(test.calls, 2);
	UK_TEST_EXPECT_BYTES_EQ(test.bytes, "ab\r", 3);
	test.room = 4;
	test.fail_at = 4;
	ret = uk_console_out_directv(&test.dev, line, ARRAY_SIZE(line));
	UK_TEST_EXPECT_SNUM_EQ(ret, -EIO);
	UK_TEST_EXPECT_SNUM_EQ(test.calls, 4);
	UK_TEST_EXPECT_SNUM_EQ(test.masked_calls, 4);
	UK_TEST_EXPECT_SNUM_EQ(uk_console_out_direct(&test.dev, "!", 1), 1);
}

UK_TESTCASE(uk_console_testsuite, broadcasts_complete_vectors)
{
	struct vector_console failed = { 0 };
	struct vector_console output = { 0 };
	const struct uk_console_iovec record[] = {
		{ .buf = "ab", .len = 2 },
		{ .buf = "\r\n", .len = 2 },
	};
	const struct uk_console_iovec invalid[] = {
		{ .buf = "a", .len = 1 },
		{ .buf = NULL, .len = 1 },
	};
	__ssz invalid_result, result;
	unsigned int invalid_calls;

	uk_console_init(&failed.dev, "failed", &vector_ops,
			UK_CONSOLE_FLAG_STDOUT, UK_CONSOLE_CLASS_NONE);
	uk_console_init(&output.dev, "output", &vector_ops,
			UK_CONSOLE_FLAG_STDOUT, UK_CONSOLE_CLASS_NONE);
	uk_console_register(&failed.dev);
	uk_console_register(&output.dev);
	failed.calls = 0;
	failed.fail_at = 1;
	output.calls = 0;
	output.masked_calls = 0;
	output.room = sizeof(output.bytes);
	invalid_result = uk_console_outv(invalid, ARRAY_SIZE(invalid));
	invalid_calls = failed.calls + output.calls;
	result = uk_console_outv(record, ARRAY_SIZE(record));
	uk_console_unregister(&output.dev);
	uk_console_unregister(&failed.dev);

	UK_TEST_EXPECT_SNUM_EQ(invalid_result, -EINVAL);
	UK_TEST_EXPECT_ZERO(invalid_calls);
	UK_TEST_EXPECT_SNUM_EQ(result, 4);
	UK_TEST_EXPECT_SNUM_EQ(failed.calls, 1);
	UK_TEST_EXPECT_ZERO(failed.written);
	UK_TEST_EXPECT_SNUM_EQ(output.calls, 2);
	UK_TEST_EXPECT_SNUM_EQ(output.masked_calls, 2);
	UK_TEST_EXPECT_BYTES_EQ(output.bytes, "ab\r\n", 4);
}

#if CONFIG_LIBNOLIBC
struct stdio_console_trace {
	char sequence[4];
	unsigned int calls;
};

struct stdio_console {
	struct uk_console dev;
	struct stdio_console_trace *trace;
	char id;
};

static __ssz stdio_console_write(struct uk_console *dev,
				 const char *buf __unused, __sz len)
{
	struct stdio_console *test =
		__containerof(dev, struct stdio_console, dev);
	struct stdio_console_trace *trace = test->trace;

	if (trace) {
		if (trace->calls < sizeof(trace->sequence))
			trace->sequence[trace->calls] = test->id;
		trace->calls++;
	}
	return len;
}

static const struct uk_console_ops stdio_ops = {
	.out = stdio_console_write,
};

UK_TESTCASE(uk_console_testsuite, writes_stdio_body_and_crlf_per_device)
{
	struct stdio_console first = { .id = 'a' };
	struct stdio_console second = { .id = 'b' };
	struct stdio_console_trace fputs_trace = { 0 };
	struct stdio_console_trace puts_trace = { 0 };
	int fputs_result, puts_result;

	uk_console_init(&first.dev, "stdio-a", &stdio_ops,
			UK_CONSOLE_FLAG_STDOUT, UK_CONSOLE_CLASS_NONE);
	uk_console_init(&second.dev, "stdio-b", &stdio_ops,
			UK_CONSOLE_FLAG_STDOUT, UK_CONSOLE_CLASS_NONE);
	uk_console_register(&first.dev);
	uk_console_register(&second.dev);

	first.trace = &fputs_trace;
	second.trace = &fputs_trace;
	fputs_result = fputs("fputs console line\n", stdout);
	first.trace = &puts_trace;
	second.trace = &puts_trace;
	puts_result = puts("puts console line");
	uk_console_unregister(&second.dev);
	uk_console_unregister(&first.dev);

	UK_TEST_EXPECT_SNUM_GE(fputs_result, 0);
	UK_TEST_EXPECT_SNUM_GE(puts_result, 0);
	UK_TEST_EXPECT_SNUM_EQ(fputs_trace.calls, 4);
	UK_TEST_EXPECT_BYTES_EQ(fputs_trace.sequence, "aabb", 4);
	UK_TEST_EXPECT_SNUM_EQ(puts_trace.calls, 4);
	UK_TEST_EXPECT_BYTES_EQ(puts_trace.sequence, "aabb", 4);
}
#endif /* CONFIG_LIBNOLIBC */

uk_testsuite_register(uk_console_testsuite, NULL);
