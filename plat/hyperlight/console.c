/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Hyperlight console driver.
 *
 * Two output paths:
 *
 *   1. DebugPrint (port 103) — one VM exit per character.  Available from
 *      the very first instruction; used during early boot before the
 *      hcall subsystem is initialised, and for whatever HostWrite does
 *      not send.
 *
 *   2. HostWrite (host function call) — one VM exit per host call's
 *      worth of the buffer. Uses the Postcard hcall protocol
 *      over the G2H virtqueue.  Requires hl_hcall_init() to have been
 *      called.  Standard error goes through HostWriteErr, the same
 *      call under another name, so the host keeps them apart.  A host
 *      that refuses HostWriteErr is taken to lack it: from then on
 *      standard error goes through HostWrite; one that refuses
 *      HostWrite, likewise, gets standard output, and with it standard
 *      error, through DebugPrint.  A snapshot restore asks the new host
 *      afresh (hyperlight_console_resume()).
 *
 * Kernel messages are not the program's output: each goes to the host's
 * log as a Hyperlight guest log message (hl_hcall_log()), at the levels
 * the host asks for.  A crash report goes to standard error instead
 * (ukprint), and so does a message that cannot be sent (before the
 * transport is up, say).
 *
 * Input uses the ReadStdin host function, which hands over the host
 * process's stdin, as bytes, a chunk at a time.  The console_in callback
 * drains each chunk; when the host has no more, the read returns 0 (EOF).
 * ConsoleIsTerminal says whether the streams reach a terminal on the host.
 */

#include <uk/console/driver.h>
#include <string.h>
#include <uk/print.h>
#include <hyperlight/console.h>
#include <hyperlight/hcall.h>
#include <hyperlight/mem.h>
#include <hyperlight/outb.h>

/* Set once the host refuses HostWrite or HostWriteErr: it lacks it.  A
 * host whose function fails looks the same.  Guest memory, so a snapshot
 * keeps them: hyperlight_console_resume() clears them for the next host.
 */
static __bool no_host_write;
static __bool no_host_write_err;

void hyperlight_console_resume(void)
{
	no_host_write = __false;
	no_host_write_err = __false;
}

/*
 * HostWrite once the hcall subsystem is up; what it did not send, and all
 * of it before, goes out through DebugPrint, which needs nothing.
 */
static __ssz hl_console_out(const char *buf, __sz len, int async)
{
	__ssz sent = 0;

	if (hl_hcall_ready() && !no_host_write) {
		sent = async ? hl_call_host_write_async(buf, len, 0) :
			       hl_call_host_write(buf, len);
		if (sent < HL_HCALL_BAD_RESULT)
			return sent;
		if (sent == HL_HCALL_REFUSED)
			no_host_write = __true;
		if (sent < 0)
			sent = 0;
	}

	/* Fallback, for what it did not take: DebugPrint, a character at a
	 * time.  The host prints each word as a code point, so UTF-8 is
	 * decoded first; a byte that does not start a character here (cut
	 * by the write, or not UTF-8) goes as itself, read as Latin-1.
	 */
	for (__sz i = (__sz)sent; i < len;) {
		__u32 cp;
		__sz n = hl_utf8_decode((const __u8 *)buf + i, len - i, &cp);

		if (!n) {
			cp = (__u8)buf[i];
			n = 1;
		}
		hyperlight_debug_putc(cp);
		i += n;
	}
	return len;
}

/*
 * Standard error, kept apart from standard output by HostWriteErr; what
 * that does not send goes the way of standard output.
 */
static __ssz hl_console_err(const char *buf, __sz len, int async)
{
	__ssz sent = 0;

	if (hl_hcall_ready() && !no_host_write_err) {
		sent = async ? hl_call_host_write_async(buf, len, 1) :
			       hl_call_host_write_err(buf, len);
		if (sent < HL_HCALL_BAD_RESULT)
			return sent;
		if (sent == HL_HCALL_REFUSED)
			no_host_write_err = __true;
		if (sent < 0)
			sent = 0;
	}
	if ((__sz)sent < len) {
		__ssz rest = hl_console_out(buf + sent, len - sent, async);

		if (rest < 0)
			return sent ? sent : rest;
	}
	return len;
}

static __ssz hyperlight_console_out(struct uk_console *dev __unused,
				    const char *buf, __sz len)
{
	return hl_console_out(buf, len, 0);
}

static __ssz hyperlight_console_err(struct uk_console *dev __unused,
				    const char *buf, __sz len)
{
	return hl_console_err(buf, len, 0);
}

__ssz hyperlight_stdio_write(const char *buf, __sz len, int err)
{
#if CONFIG_LIBUKCONSOLE_ONLCR
	__sz sent = 0;

	while (sent < len) {
		const char *nl = memchr(buf + sent, '\n', len - sent);
		__sz n = nl ? (__sz)(nl - buf - sent) : len - sent;
		__ssz rc = err ? hl_console_err(buf + sent, n, 1) :
				hl_console_out(buf + sent, n, 1);

		if (rc < 0)
			return sent ? (__ssz)sent : rc;
		sent += rc;
		if ((__sz)rc < n || !nl)
			break;
		rc = err ? hl_console_err("\r\n", 2, 1) :
			   hl_console_out("\r\n", 2, 1);
		if (rc < 0)
			return sent ? (__ssz)sent : rc;
		sent++;
	}
	return sent;
#else
	return err ? hl_console_err(buf, len, 1) : hl_console_out(buf, len, 1);
#endif
}

/*
 * The most verbose guest log level the host takes (GuestLogFilter: 0 off,
 * 1 error, 2 warn, 3 info, 4 debug, 5 trace): given at entry, and changed
 * by the host through its scratch slot, which it writes while the guest
 * is stopped, with HL_LOG_FILTER_PENDING set; the guest clears it.  Guest
 * memory, so a snapshot keeps it, and a restoring host that wants another
 * sets it again.
 */
#define HL_LOG_FILTER_PENDING	(1ULL << 63)
#define HL_LOG_FILTER_MAX	5

static __u64 log_filter = 1;

static void hyperlight_console_log_filter_refresh(void)
{
	volatile __u64 *slot = (volatile __u64 *)
		HL_SCRATCH_META_GVA(HL_SCRATCH_GUEST_LOG_LEVEL_OFF);
	__u64 req = *slot;

	if (!(req & HL_LOG_FILTER_PENDING))
		return;
	req &= ~HL_LOG_FILTER_PENDING;
	if (req <= HL_LOG_FILTER_MAX)
		log_filter = req;
	*slot = 0;
}

/* The filter level a message of ukprint level @lvl needs, and its level
 * in the host's log
 */
static void hyperlight_console_log_level(int lvl, __u64 *needs, __u8 *level)
{
	/* GuestLogData's levels, by filter level: 1 error ... 5 trace */
	static const __u8 at_filter[] = {
		0, HL_LOG_ERROR, HL_LOG_WARNING, HL_LOG_INFORMATION,
		HL_LOG_DEBUG, HL_LOG_TRACE,
	};

	switch (lvl) {
	case UK_PRINT_KLVL_NONE:
		/* "Print always": at any level but off, as the most verbose
		 * the host takes, which its own filter lets through
		 */
		*needs = 1, *level = at_filter[log_filter];
		break;
	case UK_PRINT_KLVL_ERR:
		*needs = 1, *level = HL_LOG_ERROR;
		break;
	case UK_PRINT_KLVL_WARN:
		*needs = 2, *level = HL_LOG_WARNING;
		break;
	case UK_PRINT_KLVL_DEBUG:
		*needs = 4, *level = HL_LOG_DEBUG;
		break;
	default: /* INFO */
		*needs = 3, *level = HL_LOG_INFORMATION;
		break;
	}
}

/*
 * A kernel message, to the host's log, if the host wants its level.  One
 * that cannot be sent (before the transport is up, or from inside a host
 * call) is declined: ukprint prints it as text, on standard error.
 */
static int hyperlight_console_log(struct uk_console *dev __unused,
				  const struct uk_console_log_msg *msg)
{
	__u64 needs;
	__u8 level;

	/* The slot is there from entry, the transport or not */
	hyperlight_console_log_filter_refresh();
	hyperlight_console_log_level(msg->level, &needs, &level);
	if (log_filter < needs)
		return 0;
	return hl_hcall_log(level, msg->libname ? msg->libname : "",
			    msg->srcname ? msg->srcname : "", msg->srcline,
			    msg->text, msg->len);
}

/* Called from setup.c, with the level the host gave at entry */
void hyperlight_console_log_init(__u64 max_log_level)
{
	log_filter = max_log_level <= HL_LOG_FILTER_MAX ? max_log_level : 1;
}

/*
 * Console input via the ReadStdin host function.
 *
 * The host hands over its process's stdin a chunk at a time.  Each call
 * here drains up to @len bytes of it.
 *
 * When the buffer is fully drained, we inject an EOT (Ctrl-D, 0x04)
 * byte.  The serial TTY driver recognises EOT as the end of input, so
 * the next read(2) returns 0 -- the POSIX signal for end-of-file; with
 * CONFIG_LIBPOSIX_TTY_SERIAL_EOF_FINAL (on for this platform) every
 * later read does too and stdin stays readable to poll().  Without the
 * EOT, serial_read returns -EAGAIN and the caller busy-loops forever.
 */
static __ssz hyperlight_console_in(struct uk_console *dev __unused,
				   char *buf, __sz len)
{
	int n;

	if (!hl_hcall_ready())
		return 0;

	n = hl_call_read_stdin(buf, len);
	if (n == 0 && len > 0) {
		buf[0] = '\004'; /* EOT: the end of input, see above */
		return 1;
	}
	return (__ssz)n;
}

/*
 * Whether a stream reaches a terminal: the host's ConsoleIsTerminal says
 * for its own stdin, stdout and stderr, which the console's streams are.
 * Asked each time, as a restored guest runs for another host process.
 * Normal thread queries park; early boot and non-parkable contexts do not.
 */
static __bool hyperlight_console_terminal(struct uk_console *dev __unused,
					  int stream)
{
	struct hl_param p[1];
	__s32 terminal;

	if (!hl_hcall_ready())
		return __true;
	p[0].type = HL_PV_HLINT;
	p[0].i32_val = stream;
	if (hl_hcall_platform_int("ConsoleIsTerminal", p, 1, &terminal) < 0) {
		uk_pr_err("hyperlight: terminal query failed\n");
		return __false;
	}
	return terminal != 0;
}

static struct uk_console_ops hyperlight_console_ops = {
	.out = hyperlight_console_out,
	.in = hyperlight_console_in,
	.err = hyperlight_console_err,
	.log = hyperlight_console_log,
	.terminal = hyperlight_console_terminal,
};

static struct uk_console hyperlight_console;

/* Called from setup.c during early boot */
void _ukplat_init_console(void)
{
	uk_console_init(&hyperlight_console, "Hyperlight",
			&hyperlight_console_ops,
			UK_CONSOLE_FLAG_STDOUT | UK_CONSOLE_FLAG_STDIN);
	uk_console_register(&hyperlight_console);
}
