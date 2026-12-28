/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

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

uk_testsuite_register(uk_console_testsuite, NULL);
