/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Hyperlight host-call (hcall) API.
 *
 * Allows the guest to call functions registered on the host side.
 * Communication uses the G2H virtqueue (transport.h) with Hyperlight's
 * Postcard protocol:
 *
 *   1. Guest encodes a Postcard FunctionCall, followed by the bytes of
 *      any VecBytes parameter, into the request buffer.
 *   2. Guest publishes the request with a writable reply buffer in one
 *      chain and writes to port 109 (VirtqNotify) → VM exit.
 *   3. Host reads the request, dispatches the call, and writes the
 *      result (Postcard FunctionCallResult, then any VecBytes bytes)
 *      to the reply buffer.
 *   4. Guest resumes and decodes the reply.
 */

#ifndef __HYPERLIGHT_HCALL_H__
#define __HYPERLIGHT_HCALL_H__

#include <uk/arch/types.h>

/**
 * Initialise the hcall subsystem: attach to the virtqueue transport the
 * host published in scratch.
 *
 * Must be called before any hl_call_host_* function.
 */
void hl_hcall_init(void);

/**
 * Check whether host calls can be made: the hcall subsystem has been
 * initialised, and the transport has not been marked lost (see
 * hl_transport_ready()).
 * Asked before each call, not cached: the console falls back to
 * DebugPrint when it turns false.
 */
int hl_hcall_ready(void);

/**
 * Largest payload one host call can carry, in either direction: a string
 * or vecbytes parameter on the way out, a string or vecbytes result on the
 * way back.  Derived from the G2H pool size the host chose, less a
 * reserve for the control framing and the other parameters, so a
 * transfer of this size always fits.  A result can be up to the reserve
 * larger: hluk caps its data transfers at this same figure (fs_*,
 * net_recvfrom, HostCall), so a buffer of this size holds them; a
 * larger result of any other (the environment, the mount table) is
 * refused by hl_hcall_string() and hl_hcall_vecbytes().  Valid once
 * hl_hcall_init() has run; 0 before.
 */
__u64 hl_hcall_max_payload(void);

/**
 * Whether @a len bytes at @a s are well-formed UTF-8: no overlong forms,
 * no surrogates, nothing past U+10FFFF.  A string parameter must be: the
 * host decodes it as a string, and refuses the whole message, and the
 * guest function call in flight, on one that is not.  The hl_hcall_*
 * calls check theirs and fail.
 */
int hl_utf8_valid(const __u8 *s, __u64 len);

/**
 * Decode the well-formed UTF-8 character (as hl_utf8_valid() takes it)
 * at the start of the @a len bytes at @a s into @a cp.
 *
 * @return its length in bytes, 0 if the bytes do not start one.
 */
__u64 hl_utf8_decode(const __u8 *s, __u64 len, __u32 *cp);

/**
 * Queue the result of guest function call @a cid (see
 * hl_transport_respond()), under the lock host calls take, so it cannot
 * meet one half made.
 * @a bytes selects a VecBytes result rather than pre-encoded control bytes.
 */
int hl_hcall_respond(__u32 cid, const __u8 *payload, __u64 len, int bytes);

/**
 * Call GetExnStackTop() to query the scratch exception stack top GVA.
 *
 * The host reads the value from hyperlight-common so the guest does
 * not need to hardcode layout constants.
 *
 * @return  Exception stack top GVA, or 0 on failure.
 */
__u64 hl_call_get_exn_stack_top(void);

/**
 * Call the GetCmdLine host function to retrieve the command line.
 *
 * @param out_buf   Buffer to receive the null-terminated string
 * @param buf_sz    Size of out_buf
 * @return          Length of the returned string (excluding NUL),
 *                  or -1 on error.
 */
int hl_call_get_cmdline(char *out_buf, __sz buf_sz);

/**
 * Call GetEnvVars() to retrieve host-provided environment variables.
 *
 * Stores KEY=VALUE entries separated by NUL, followed by a terminating
 * NUL, and returns the length not counting that terminator -- with
 * snprintf() semantics: a return value of @a buf_sz or more means the
 * data did not fit and nothing was stored.  A buffer of
 * hl_hcall_max_payload() bytes holds what the host is documented to
 * send (under that many bytes, separators included).
 *
 * @param out_buf   Buffer to receive the NUL-separated entries
 * @param buf_sz    Size of out_buf
 * @return          Length of the data, or -1 on error; 0 if no
 *                  variables are set.
 */
int hl_call_get_env_vars(char *out_buf, __sz buf_sz);

/**
 * Call ReadStdin() to read bytes from the host's stdin buffer.
 *
 * Used by the console input driver.  The host returns up to
 * @a buf_sz bytes from its stdin buffer; when the buffer is
 * drained, returns 0 (EOF).
 *
 * @param out_buf   Buffer to receive stdin data
 * @param buf_sz    Maximum bytes to read
 * @return          Number of bytes read, or 0 on EOF/error.
 */
int hl_call_read_stdin(char *out_buf, __sz buf_sz);

/**
 * Call GetPagingBudget() to query how many bytes the guest should
 * allocate from scratch for the paging frame allocator.
 *
 * @return  Number of bytes (page-aligned), or 0 if the host function
 *          is not registered (caller should compute a dynamic default).
 */
__u64 hl_call_get_paging_budget(void);

/**
 * Call GetInitrdBase() to query the GPA where the host mapped the
 * initrd via map_file_cow.
 *
 * @return  GPA of the initrd, or 0 if no initrd is mapped.
 */
__u64 hl_call_get_initrd_base(void);

/**
 * Call GetInitrdSize() to query the size of the mapped initrd.
 *
 * @return  Size in bytes, or 0 if no initrd is mapped.
 */
__u64 hl_call_get_initrd_size(void);

/**
 * Call GetWallClockNs() to query the host's wall-clock time.
 *
 * @return  Nanoseconds since the Unix epoch, or 0 if the host function
 *          is not registered (wall clock will fall back to monotonic).
 */
__u64 hl_call_get_wall_clock_ns(void);

/**
 * Call GetRandomBytes() to fill @a out_buf with @a len bytes of the host's
 * entropy.  Usable from early boot: it needs no heap.
 *
 * @return  0 on success, -1 if the host has no such function or could not
 *          provide @a len bytes.
 */
int hl_call_get_random_bytes(__u8 *out_buf, __sz len);
int hl_call_get_random_bytes_async(__u8 *out_buf, __sz len);

/**
 * Call HostWrite -- send standard output to the host, as bytes.
 *
 * Used by the console driver as an alternative to DebugPrint (port 103).
 * DebugPrint does one VM exit per character; HostWrite does one VM exit per
 * hl_hcall_max_payload() bytes.  Bytes, not a string: a program's output
 * need not be UTF-8, and a write can end inside a character.
 *
 * @param buf   Bytes to write
 * @param len   How many
 * @return      How many bytes, from the start, the host took: all of
 *              them, unless a call failed part way or the host wrote
 *              fewer than it was given; or if none, HL_HCALL_REFUSED
 *              when the host answered with an error (such as not having
 *              the function) and -1 otherwise.
 */
__ssz hl_call_host_write(const char *buf, __sz len);

/**
 * Call HostWriteErr -- HostWrite for the guest's standard error.
 *
 * The same as hl_call_host_write(), through the "HostWriteErr" host
 * function, so the host can keep standard error apart.
 */
__ssz hl_call_host_write_err(const char *buf, __sz len);

/* Normal stream I/O; the console callbacks above remain immediate. */
int hl_call_read_stdin_async(char *out_buf, __sz buf_sz);
__ssz hl_call_host_write_async(const char *buf, __sz len, int err);

/* GuestLogData levels (hyperlight-common guest_log_level.rs). */
#define HL_LOG_TRACE		0
#define HL_LOG_DEBUG		1
#define HL_LOG_INFORMATION	2
#define HL_LOG_WARNING		3
#define HL_LOG_ERROR		4
#define HL_LOG_CRITICAL		5

/**
 * Send a kernel message to the host's log, as a Hyperlight guest log
 * message (GuestLogData), which the host logs as the `hyperlight_guest`
 * target.  Bytes of @a msg that are not UTF-8 are sent as '?': the host
 * refuses a message that is not, and the guest function call in flight
 * with it.
 *
 * @param level   HL_LOG_*
 * @param source  The library that printed it ("" for none)
 * @param file    Its source file ("" for none)
 * @param line    Its line
 * @param msg     The message, @a len bytes
 * @return 0 if the host has it; -1 if it was not sent: before the
 *         transport is up, while a guest function result is queued, or
 *         from inside a host call (a message printed by one).
 */
int hl_hcall_log(__u8 level, const char *source, const char *file,
		 __u32 line, const char *msg, __sz len);

/*
 * Postcard ReturnType tags (hyperlight-common function_types.rs).
 * Used as expected_return_type in FunctionCall.
 */
#define HL_RT_INT	0
#define HL_RT_UINT	1
#define HL_RT_LONG	2
#define HL_RT_ULONG	3
#define HL_RT_FLOAT	4
#define HL_RT_DOUBLE	5
#define HL_RT_STRING	6
#define HL_RT_BOOL	7
#define HL_RT_VOID	8

/* Kernel parameter identifiers, translated to Postcard WireValue tags. */
#define HL_PV_HLINT	1
#define HL_PV_HLUINT	2
#define HL_PV_HLLONG	3
#define HL_PV_HLULONG	4
#define HL_PV_HLFLOAT	5
#define HL_PV_HLDOUBLE	6
#define HL_PV_HLSTRING	7
#define HL_PV_HLBOOL	8
/* A contiguous external byte value. */
#define HL_PV_HLVECBYTES 9

#define HL_RT_VECBYTES		9	/* ReturnType for Vec<u8> */

/* ── Generic host function call API ──────────────────────────────── */

/**
 * Maximum parameters per host function call.
 */
#define HL_MAX_PARAMS	11

/**
 * Typed parameter for generic host function calls.
 */
struct hl_param {
	__u8 type;		/* HL_PV_* discriminant */
	union {
		__s32 i32_val;
		__u32 u32_val;
		__s64 i64_val;
		__u64 u64_val;
		struct { const char *ptr; __u32 len; } str;
		struct { const __u8 *ptr; __u32 len; } vec;
	};
};

/* Fault in caller buffers before modifying shared transport/batch storage. */
void hl_hcall_prepare(const struct hl_param *params, int nparams,
		      void *out, __sz cap);

struct uk_thread;
void hl_hcall_interrupt_thread(struct uk_thread *thread);
int hl_hcall_console_try(const char *name, const struct hl_param *params,
			 int nparams, void *out, __sz cap, __sz *len);

/* hl_hcall_* failures besides -1, the call did not reach the host. */
#define HL_HCALL_REFUSED	(-2)	/* it answered with an error */
#define HL_HCALL_BAD_RESULT	(-3)	/* it ran it; the result is unusable */

/**
 * Call a host function returning i32.
 *
 * @param func_name  Host function name
 * @param params     Array of typed parameters
 * @param nparams    Number of parameters (0..HL_MAX_PARAMS)
 * @param out        Output: the i32 return value
 * @return           0 on success; HL_HCALL_REFUSED if the host answered
 *                   with an error (such as not having the function),
 *                   HL_HCALL_BAD_RESULT if it ran the call but the
 *                   result does not decode, or does not fit, -1 if the
 *                   call did not reach it.  The same for every hl_hcall_*.
 */
int hl_hcall_int(const char *func_name,
		 const struct hl_param *params, int nparams,
		 __s32 *out);

/*
 * A typed integer call using the async completion envelope: tag 0 + LE i32,
 * or tag 2 + request ID. Batchable calls park before submission; immediate
 * batch results resume in the same VM entry. Only the calling thread parks.
 * Requires CONFIG_LIBDEVFS; returns 0 or a negative errno.
 */
int hl_hcall_async_int(const char *name, const struct hl_param *params,
		      int nparams, __s32 *result);

/* Hostfs operations for a mount the host did not mark immediate. The host
 * is asked at once, and the calling thread parks only if the answer is not
 * ready yet (see hl_io_try_host()). Boot/restore, interrupt-disabled and
 * exiting callers cannot park: for them a host that is not ready answers
 * EAGAIN. Hostfs itself keeps to hl_hcall_int()/hl_hcall_vecbytes() on a
 * mount whose host answers at once (see hostfs_call_int()). Return 0 or a
 * negative errno.
 */
int hl_hcall_fs_int(const char *name, const struct hl_param *params,
		    int nparams, __s32 *out);

/* A file call answered at once kept the CPU: nothing else in the guest ran
 * meanwhile, and a thread that only reads or writes files would never let
 * another run. It cannot yield where it made the call, under the file
 * layer's locks: a thread that has yielded can be ended as one that parked
 * could, and would leave them held. So the caller says it owes a turn, and
 * gives it on the way out of its system call, holding nothing.
 */
void hl_hcall_yield_at_exit(void);

/* The caller needs something the host can only do between two entries (it
 * gives the sandbox a memory region then): on the way out of its system
 * call, holding nothing, the thread sleeps for a moment, so that the guest
 * halts and the entry ends.  Where a thread cannot sleep this does nothing,
 * and the caller finds out at the next entry there happens to be.
 */
void hl_hcall_host_turn_at_exit(void);
int hl_hcall_fs_vecbytes(const char *name, const struct hl_param *params,
			 int nparams, void *out, __sz cap, __sz *len);

/* Socket operations use owned completion buffers before resuming the caller.
 * Non-parkable contexts and old hosts retain the immediate typed calls.
 * Known, and accepted for now: posix-socket holds the socket's file lock
 * across these, so a thread ended while parked in one (its process exits)
 * leaves that lock held, for any process sharing the socket.
 */
int hl_hcall_net_int(const char *name, const struct hl_param *params,
		     int nparams, __s32 *out);
int hl_hcall_net_vecbytes(const char *name, const struct hl_param *params,
			  int nparams, void *out, __sz cap, __sz *len);

/* Runtime platform queries may park; boot/restore remain immediate. */
int hl_hcall_platform_int(const char *name, const struct hl_param *params,
			 int nparams, __s32 *out);
int hl_hcall_platform_vecbytes(const char *name, const struct hl_param *params,
			      int nparams, void *out, __sz cap, __sz *len);

/**
 * Call a host function returning u64.
 */
int hl_hcall_ulong(const char *func_name,
		   const struct hl_param *params, int nparams,
		   __u64 *out);

/**
 * Call a host function returning String.
 *
 * @param out_buf    Buffer to receive the string (NUL-terminated)
 * @param buf_sz     Size of out_buf
 * @param out_len    Output: length of string (excluding NUL), or NULL;
 *                   also set, with HL_HCALL_BAD_RESULT, when it does not
 *                   fit
 * @return           as hl_hcall_int()
 */
int hl_hcall_string(const char *func_name,
		    const struct hl_param *params, int nparams,
		    char *out_buf, __sz buf_sz, __sz *out_len);

/**
 * Call a host function returning Vec<u8>.
 *
 * @param out_buf    Buffer to receive the bytes
 * @param buf_sz     Size of out_buf
 * @param out_len    Output: number of bytes written
 * @return           as hl_hcall_int(); HL_HCALL_BAD_RESULT if the result
 *                   is larger than @a buf_sz
 */
int hl_hcall_vecbytes(const char *func_name,
		      const struct hl_param *params, int nparams,
		      __u8 *out_buf, __sz buf_sz, __sz *out_len);

/**
 * Call a host function that answers either with its result or with the ID
 * of a request it keeps running: a Vec<u8> that is a 0 and the result, or
 * a 2 and the ID (8 bytes, little endian).
 *
 * @param out_len  the result's length when it came at once
 * @param pending  the request to wait for (never 0), or 0 when the result
 *                 came at once
 * @return         as hl_hcall_vecbytes()
 */
int hl_hcall_try(const char *func_name,
		 const struct hl_param *params, int nparams,
		 __u8 *out_buf, __sz buf_sz, __sz *out_len, __u64 *pending);

#endif /* __HYPERLIGHT_HCALL_H__ */
