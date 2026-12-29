/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Costin Lupu <costin.lupu@cs.pub.ro>
 *          Simon Kuenzer <simon.kuenzer@neclab.eu>
 *
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 * Copyright (c) 2022, NEC Laboratories GmbH, NEC Corrporation,
 *                     All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/membarrier.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#include <uk/alloc.h>
#include <uk/arch.h>
#include <uk/arch/util.h>
#include <uk/lcpu.h>
#include <uk/list.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/syscall.h>
#include <uk/wait.h>
#include <uk/pcpuvar.h>
#include "thread_state.h"

struct uk_sched *uk_sched_head;

#if CONFIG_HAVE_SMP
static __spinlock sched_list_lock = UKARCH_SPINLOCK_INITIALIZER();
static struct uk_sched *sched_by_lcpu[CONFIG_UKPLAT_CPU_MAXCOUNT];

__isr struct uk_sched *uk_sched_get_cpu(__u64 idx)
{
	if (idx >= CONFIG_UKPLAT_CPU_MAXCOUNT)
		return NULL;

	return __atomic_load_n(&sched_by_lcpu[idx], __ATOMIC_ACQUIRE);
}

unsigned int uk_sched_started_count(void)
{
	unsigned int idx, count = 0;

	for (idx = 0; idx < CONFIG_UKPLAT_CPU_MAXCOUNT; idx++) {
		if (uk_sched_get_cpu(idx))
			count++;
	}

	return count;
}

struct uk_sched *uk_sched_select_round_robin(struct uk_sched *fallback)
{
	static unsigned int cursor;
	unsigned int count, pick, idx;
	struct uk_sched *sched;

	count = uk_sched_started_count();
	if (count <= 1)
		return fallback;

	pick = __atomic_fetch_add(&cursor, 1, __ATOMIC_RELAXED) % count;
	for (idx = 0; idx < CONFIG_UKPLAT_CPU_MAXCOUNT; idx++) {
		sched = uk_sched_get_cpu(idx);
		if (sched && !pick--)
			return sched;
	}
	return fallback;
}

__isr void uk_sched_kick_cpu(struct uk_sched *s)
{
	__u64 target = __atomic_load_n(&s->lcpu_idx, __ATOMIC_RELAXED);
	unsigned int count = 1;

	if (target == uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx) ||
	    uk_sched_get_cpu(target) != s)
		return;

	(void)uk_lcpu_wakeup(&target, &count);
}
#endif /* CONFIG_HAVE_SMP */

__uk_pcpuvar struct uk_thread *__uk_sched_thread_current;

int uk_sched_register(struct uk_sched *s)
{
	struct uk_sched *this;
#if CONFIG_HAVE_SMP
	unsigned long flags;

	ukplat_spin_lock_irqsave(&sched_list_lock, flags);
#endif
	this = uk_sched_head;

	if (!this) {
		uk_sched_head = s;
	} else {
		while (this->next)
			this = this->next;
		this->next = s;
	}
	s->next = NULL;
#if CONFIG_HAVE_SMP
	ukplat_spin_unlock_irqrestore(&sched_list_lock, flags);
#endif
	return 0;
}

struct uk_thread *uk_sched_thread_create_fn0(struct uk_sched *s,
					     uk_thread_fn0_t fn0,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn0(s->a,
				 fn0,
				 s->a_stack, stack_len,
				 s->a_auxstack, auxstack_len,
				 no_uktls ? NULL : s->a_uktls,
				 no_ectx,
				 name,
				 priv,
				 dtor);
	if (!t)
		goto err_out;

	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

struct uk_thread *uk_sched_thread_create_fn1(struct uk_sched *s,
					     uk_thread_fn1_t fn1,
					     void *argp,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn1(s->a,
				 fn1, argp,
				 s->a_stack, stack_len,
				 s->a_auxstack, auxstack_len,
				 no_uktls ? NULL : s->a_uktls,
				 no_ectx,
				 name,
				 priv,
				 dtor);
	if (!t)
		goto err_out;

	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

struct uk_thread *uk_sched_thread_create_fn2(struct uk_sched *s,
					     uk_thread_fn2_t fn2,
					     void *argp0, void *argp1,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn2(s->a,
				 fn2, argp0, argp1,
				 s->a_stack, stack_len,
				 s->a_auxstack, auxstack_len,
				 no_uktls ? NULL : s->a_uktls,
				 no_ectx,
				 name,
				 priv,
				 dtor);
	if (!t)
		goto err_out;

	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

int uk_sched_start(struct uk_sched *s)
{
	struct uk_thread *main_thread;
	uintptr_t tlsp;
	uintptr_t auxsp;
	int ret;
#if CONFIG_HAVE_SMP
	unsigned long flags;
	__u64 idx;
#endif

	UK_ASSERT(s);
	UK_ASSERT(s->sched_start);
	UK_ASSERT(!s->is_started);
	UK_ASSERT(!uk_thread_current()); /* No other thread runs */

#if CONFIG_HAVE_SMP
	idx = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	if (unlikely(idx >= CONFIG_UKPLAT_CPU_MAXCOUNT))
		return -EINVAL;
	if (unlikely(uk_sched_get_cpu(idx)))
		return -EBUSY;
#endif

	/* Allocate an `uk_thread` instance for current context
	 * NOTE: We assume that if we have a TLS pointer, it points to
	 *       an TLS that is derived from the Unikraft TLS template.
	 */
	tlsp = uk_lcpu_tlsp_get();
	auxsp = uk_pcpuvar_current_get(UK_LCPU_AUXSP_SYM);
	main_thread = uk_thread_create_bare(s->a,
					    0x0, 0x0, auxsp,
					    tlsp, !(!tlsp), false,
					    "init", NULL, NULL);
	if (!main_thread) {
		ret = -ENOMEM;
		goto err_out;
	}
	main_thread->sched = s;

	/* Because `main_thread` acts as container for storing the current
	 * context, it does not have IP and SP set. We have to manually mark
	 * the thread as RUNNABLE.
	 */
	uk_thread_set_runnable(main_thread);

	/* Set main_thread as current scheduled thread */
	uk_pcpuvar_current_set(__uk_sched_thread_current, main_thread);

	/* Add main to the scheduler's thread list */
#if CONFIG_HAVE_SMP
	uk_sched_lock_irqsave(s, flags);
#endif
	UK_TAILQ_INSERT_TAIL(&s->thread_list, main_thread, thread_list);
#if CONFIG_HAVE_SMP
	uk_sched_unlock_irqrestore(s, flags);
#endif

	/* Enable scheduler, like time slicing, etc. and notify that `s`
	 * has an (already) scheduled thread
	 */
	ret = s->sched_start(s, main_thread);
	if (ret < 0)
		goto err_unset_thread_current;
#if !CONFIG_HAVE_SMP
	s->is_started = true;
#endif

#if CONFIG_LIBUKSCHED_STATS
	s->start_time = (__u64)ukplat_monotonic_clock();
#endif /* CONFIG_LIBUKSCHED_STATS */

#if CONFIG_HAVE_SMP
	s->is_started = true;
	uk_lcpu_startup_complete();
	__atomic_store_n(&s->lcpu_idx, idx, __ATOMIC_RELAXED);
	__atomic_store_n(&sched_by_lcpu[idx], s, __ATOMIC_RELEASE);
#endif

	return 0;

err_unset_thread_current:
#if CONFIG_HAVE_SMP
	uk_sched_lock_irqsave(s, flags);
	UK_TAILQ_REMOVE(&s->thread_list, main_thread, thread_list);
	uk_sched_unlock_irqrestore(s, flags);
#endif
	uk_pcpuvar_current_set(__uk_sched_thread_current, NULL);
	uk_thread_release(main_thread);
err_out:
	return ret;
}

#if CONFIG_HAVE_SMP
struct uk_sched_exit_wait {
	struct uk_list_head entry;
	__u64 id;
	bool done;
};

static UK_LIST_HEAD(exit_waiters);
static __spinlock exit_waiters_lock = UKARCH_SPINLOCK_INITIALIZER();
static __u64 next_exit_wait_id;

/* The target scheduler lock keeps the request in place until it can reap. */
static __u64 sched_register_exit_wait(struct uk_sched_exit_wait *wait)
{
	struct uk_thread *caller = uk_thread_current();
	unsigned long flags;

	UK_ASSERT(!caller->_waiting_for_exit);
	ukplat_spin_lock_irqsave(&exit_waiters_lock, flags);
	if (++next_exit_wait_id == 0)
		next_exit_wait_id++;
	wait->id = next_exit_wait_id;
	caller->_waiting_for_exit = wait;
	uk_list_add(&wait->entry, &exit_waiters);
	ukplat_spin_unlock_irqrestore(&exit_waiters_lock, flags);
	return wait->id;
}

void _uk_sched_cancel_exit_wait(struct uk_thread *caller)
{
	unsigned long flags;

	if (!caller->_waiting_for_exit)
		return;

	ukplat_spin_lock_irqsave(&exit_waiters_lock, flags);
	uk_list_del(&caller->_waiting_for_exit->entry);
	caller->_waiting_for_exit = NULL;
	ukplat_spin_unlock_irqrestore(&exit_waiters_lock, flags);
}

static void sched_complete_exit_wait(__u64 id)
{
	struct uk_sched_exit_wait *wait;
	unsigned long flags;

	ukplat_spin_lock_irqsave(&exit_waiters_lock, flags);
	uk_list_for_each_entry(wait, &exit_waiters, entry) {
		if (wait->id == id) {
			__atomic_store_n(&wait->done, true, __ATOMIC_RELEASE);
			break;
		}
	}
	ukplat_spin_unlock_irqrestore(&exit_waiters_lock, flags);
}
#endif /* CONFIG_HAVE_SMP */

unsigned int uk_sched_thread_gc(struct uk_sched *sched)
{
	struct uk_thread *thread;
	unsigned int num = 0;
#if UK_SCHED_HAS_REAPER
	unsigned long flags;
	__u64 exit_wait_id;

	if (unlikely(uk_sched_current() != sched))
		return 0;

	for (;;) {
		uk_sched_lock_irqsave(sched, flags);
		thread = UK_TAILQ_FIRST(&sched->exited_threads);
		if (thread) {
			UK_TAILQ_REMOVE(&sched->exited_threads, thread,
					thread_list);
			__atomic_store_n(&thread->sched, NULL,
					 __ATOMIC_RELEASE);
		}
		uk_sched_unlock_irqrestore(sched, flags);
		if (!thread)
			break;

#if CONFIG_HAVE_SMP
		if (thread->flags & UK_THREADF_KILL_PENDING) {
			if (uk_thread_in_waitq(thread))
				uk_waitq_cancel(thread);
			uk_thread_set_exited(thread);
		}
#endif /* CONFIG_HAVE_SMP */
#else /* !UK_SCHED_HAS_REAPER */
	struct uk_thread *tmp;

	UK_TAILQ_FOREACH_SAFE(thread, &sched->exited_threads,
			      thread_list, tmp) {
#endif /* !UK_SCHED_HAS_REAPER */
		UK_ASSERT(thread != uk_thread_current());
		UK_ASSERT(uk_thread_is_exited(thread));

		uk_pr_debug("%p: garbage collect thread %p (%s)\n",
			    sched, thread,
			    thread->name ? thread->name : "<unnamed>");

#if !UK_SCHED_HAS_REAPER
		UK_TAILQ_REMOVE(&sched->exited_threads, thread, thread_list);
#endif
		if (thread->_gc_fn)
			thread->_gc_fn(thread,  thread->_gc_argp);
#if CONFIG_HAVE_SMP
		exit_wait_id = thread->_exit_wait_id;
#endif
		uk_thread_release(thread);
#if CONFIG_HAVE_SMP
		if (exit_wait_id)
			sched_complete_exit_wait(exit_wait_id);
#endif
		++num;
	}

	return num;
}

static void __noreturn sched_thread_leave(struct uk_thread *thread)
{
	struct uk_sched *sched = thread->sched;
#if UK_SCHED_HAS_REAPER
	unsigned long flags;
#endif

	uk_sched_thread_remove(thread);

	uk_pr_debug("%p: thread %p (%s) on gc list\n",
		    sched, thread, thread->name ? thread->name : "<unnamed>");
#if UK_SCHED_HAS_REAPER
	uk_sched_lock_irqsave(sched, flags);
#endif
	UK_TAILQ_INSERT_TAIL(&sched->exited_threads, thread, thread_list);
#if UK_SCHED_HAS_REAPER
	uk_sched_unlock_irqrestore(sched, flags);
	uk_waitq_wake_up(&sched->exit_waitq);
#endif

	sched->yield(sched);
	UK_CRASH("Unexpectedly returned to exited thread %p\n", thread);
}

#if UK_THREAD_HAS_LEAVE_FN
static void __noreturn sched_thread_leave_aux(__u64 arg)
{
	struct uk_thread *thread = (struct uk_thread *)arg;
	uk_thread_leave_t fn = thread->_leave_fn;

	uk_lcpu_tlsp_set(0);
	thread->_leave_fn = NULL;
	fn(thread->_leave_arg);
	sched_thread_leave(thread);
}
#endif /* UK_THREAD_HAS_LEAVE_FN */

static int sched_thread_terminate(struct uk_thread *thread,
				  bool sync __maybe_unused,
				  uk_thread_check_t may_terminate
				  __maybe_unused)
{
	struct uk_sched *sched;
#if UK_SCHED_HAS_REAPER
	unsigned long flags;
#endif

	UK_ASSERT(thread);
#if CONFIG_HAVE_SMP
	flags = uk_lcpu_save_irqf();
	sched = _uk_thread_lock_sched(thread);
	if (unlikely(!sched)) {
		uk_lcpu_restore_irqf(flags);
		return 0;
	}
	if (thread->flags & (UK_THREADF_EXITED | UK_THREADF_EXITING |
			     UK_THREADF_KILL_PENDING)) {
		bool dying = (thread == uk_thread_current()) &&
			     (thread->flags & UK_THREADF_KILL_PENDING);

		ukarch_spin_unlock(&sched->lock);
		uk_lcpu_restore_irqf(flags);
		if (dying) {
			sched->yield(sched);
			UK_CRASH("Resumed a terminating thread %p\n", thread);
		}
		return 0;
	}
	if (may_terminate) {
		int rc = 0;

		if (thread == sched->curr_thread)
			rc = -EBUSY;
		else if (!may_terminate(thread))
			rc = -EPERM;
		if (rc) {
			ukarch_spin_unlock(&sched->lock);
			uk_lcpu_restore_irqf(flags);
			return rc;
		}
	}
	if (sched != uk_sched_current()) {
		struct uk_sched_exit_wait wait = { 0 };

		/* Its scheduler can collect it once it has switched away. */
		if (sync)
			thread->_exit_wait_id = sched_register_exit_wait(&wait);
		thread->flags |= UK_THREADF_KILL_PENDING;
		uk_thread_set_blocked(thread);
		sched->thread_remove(sched, thread);
		UK_TAILQ_REMOVE(&sched->thread_list, thread, thread_list);
		UK_TAILQ_INSERT_TAIL(&sched->exited_threads, thread,
				     thread_list);
		ukarch_spin_unlock(&sched->lock);
		uk_lcpu_restore_irqf(flags);
		uk_waitq_wake_up(&sched->exit_waitq);
		uk_sched_kick_cpu(sched);
		if (sync) {
			while (!__atomic_load_n(&wait.done, __ATOMIC_ACQUIRE))
				uk_sched_yield();
			_uk_sched_cancel_exit_wait(uk_thread_current());
		}
		return 0;
	}
	thread->flags |= UK_THREADF_EXITING;
	ukarch_spin_unlock(&sched->lock);
	uk_lcpu_restore_irqf(flags);
#else /* !CONFIG_HAVE_SMP */
	 /* NOTE: The following assertion can also fail on a double-termination.
	  *       This can happen when the thread was already put on the
	  *       exited_thread list and waits for getting garbage collected.
	  *       Double-termination can be avoided by testing for the exited
	  *       flag.
	  */
	UK_ASSERT(thread->sched);

	sched = thread->sched;
#endif /* !CONFIG_HAVE_SMP */

	uk_pr_debug("%p: thread %p (%s) terminated\n",
		    sched, thread, thread->name ? thread->name : "<unnamed>");

	if (uk_thread_in_waitq(thread))
		uk_waitq_cancel(thread);

	if (thread == uk_thread_current()) {
		/* Call the termination table while the thread is still
		 * assigned to its scheduler because the functions can block.
		 */
		uk_thread_set_exited(thread);
#if UK_THREAD_HAS_LEAVE_FN
		if (thread->_leave_fn) {
			struct ukarch_auxspcb *auxspcb;
			__uptr sp;

			if (SP_IN_AUXSP(uk_arch_read_sp(), thread->auxsp))
				sched_thread_leave_aux((__uptr)thread);
			auxspcb = ukarch_auxsp_get_cb(thread->auxsp);
			sp = ukarch_auxspcb_get_curr_fp(auxspcb);
			uk_arch_jump_to_with_arg(sp,
						 (__uptr)sched_thread_leave_aux,
						 (__uptr)thread);
		}
#endif /* UK_THREAD_HAS_LEAVE_FN */
		sched_thread_leave(thread);
	}

	/* Same-scheduler targets cannot run while their exit hooks run. */
	uk_sched_thread_remove(thread);
	uk_thread_set_exited(thread);
#if CONFIG_LIBUKVMEM_THREAD_VAS
	/* The last VAS reference may require a TLB shootdown. */
	if (thread->vas_ref && uk_lcpu_irqs_disabled()) {
		uk_sched_lock_irqsave(sched, flags);
		UK_TAILQ_INSERT_TAIL(&sched->exited_threads, thread,
				     thread_list);
		uk_sched_unlock_irqrestore(sched, flags);
		uk_waitq_wake_up(&sched->exit_waitq);
		return 0;
	}
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */
	uk_thread_release(thread);
	return 0;
}

void uk_sched_thread_terminate(struct uk_thread *thread)
{
	sched_thread_terminate(thread, false, NULL);
}

void uk_sched_thread_terminate_sync(struct uk_thread *thread)
{
	sched_thread_terminate(thread, true, NULL);
}

#if CONFIG_HAVE_SMP
int uk_sched_thread_terminate_if(struct uk_thread *thread,
				 uk_thread_check_t may_terminate)
{
	UK_ASSERT(may_terminate);

	return sched_thread_terminate(thread, false, may_terminate);
}
#endif /* CONFIG_HAVE_SMP */

/* This function has the __noreturn attribute set */
void uk_sched_thread_exit2(uk_thread_gc_t gc_fn, void *gc_argp)
{
	struct uk_thread *t = uk_thread_current();

	t->_gc_fn   = gc_fn;
	t->_gc_argp = gc_argp;
	uk_sched_thread_terminate(t);
	UK_CRASH("Unexpectedly returned to exited thread %p\n", t);
}

/* This function has the __noreturn attribute set */
void uk_sched_thread_exit(void)
{
	uk_sched_thread_exit2(NULL, NULL);
}

void uk_sched_thread_sleep(__nsec nsec)
{
	struct uk_thread *thread;

	thread = uk_thread_current();
	uk_thread_block_timeout(thread, nsec);
	uk_sched_yield();
}

int uk_sched_thread_add(struct uk_sched *s, struct uk_thread *t)
{
	unsigned long flags;
	int rc;
#if CONFIG_HAVE_SMP
	bool runnable = false;
#endif

	UK_ASSERT(s);
	UK_ASSERT(t);
	UK_ASSERT(!t->sched);

	uk_sched_lock_irqsave(s, flags);

	rc = s->thread_add(s, t);
	if (rc < 0)
		goto out;

#if CONFIG_HAVE_SMP
	runnable = uk_thread_is_runnable(t);
	UK_TAILQ_INSERT_TAIL(&s->thread_list, t, thread_list);
	__atomic_store_n(&t->sched, s, __ATOMIC_RELEASE);
#else
	t->sched = s;
	UK_TAILQ_INSERT_TAIL(&s->thread_list, t, thread_list);
#endif
out:
	uk_sched_unlock_irqrestore(s, flags);
#if CONFIG_HAVE_SMP
	if (runnable)
		uk_sched_kick_cpu(s);
#endif
	return rc;
}

int uk_sched_thread_remove(struct uk_thread *t)
{
	unsigned long flags;
	struct uk_sched *s;

	UK_ASSERT(t);
#if !CONFIG_HAVE_SMP
	UK_ASSERT(t->sched);
#endif

	flags = uk_lcpu_save_irqf();
#if CONFIG_HAVE_SMP
	s = _uk_thread_lock_sched(t);
	if (unlikely(!s)) {
		uk_lcpu_restore_irqf(flags);
		return -ENOENT;
	}
	if (t->flags & UK_THREADF_KILL_PENDING) {
		ukarch_spin_unlock(&s->lock);
		uk_lcpu_restore_irqf(flags);
		return -ENOENT;
	}
	s->thread_remove(s, t);
	UK_TAILQ_REMOVE(&s->thread_list, t, thread_list);
	__atomic_store_n(&t->sched, NULL, __ATOMIC_RELEASE);
	ukarch_spin_unlock(&s->lock);
#else /* !CONFIG_HAVE_SMP */
	s = t->sched;
	s->thread_remove(s, t);
	t->sched = NULL;
	UK_TAILQ_REMOVE(&s->thread_list, t, thread_list);
#endif /* !CONFIG_HAVE_SMP */
	uk_lcpu_restore_irqf(flags);
	return 0;
}

UK_SYSCALL_R_DEFINE(int, sched_yield)
{
	uk_sched_yield();
	return 0;
}

void uk_sched_dumpk_threads(int klvl, struct uk_sched *s)
{
	struct uk_thread *t, *tmp;
#if CONFIG_HAVE_SMP
	unsigned long flags;
#endif

	if (uk_sched_current() == s) {
		/* Let the scheduler update the thread execution time
		 * of the current thread with a forced context switch.
		 */
		uk_sched_yield();
	}

#if CONFIG_HAVE_SMP
	uk_sched_lock_irqsave(s, flags);
#endif
	uk_printk(klvl, "sched %p:\n", s);
	uk_sched_foreach_thread_safe(s, t, tmp) {
		uk_printk(klvl,
			  " + thread %p (%s), ctx: %p, "
			  "execution time: %"__PRInsec".%06"__PRInsec"s, "
			  "flags: %c%c%c%c%c\n",
			  t, t->name ? t->name : "<unnamed>",
			  &t->ctx,
			  ukarch_time_nsec_to_sec(t->exec_time),
			  ukarch_time_nsec_to_usec(t->exec_time) % 1000000,
			  (t->flags & UK_THREADF_RUNNABLE) ? 'R' : '-',
			  (t->flags & UK_THREADF_EXITED)   ? 'D' : '-',
			  (t->flags & UK_THREADF_ECTX)     ? 'E' : '-',
			  (t->flags & UK_THREADF_AUXSP)    ? 'A' : '-',
			  (t->flags & UK_THREADF_UKTLS)    ? 'T' : '-');
	}
#if CONFIG_HAVE_SMP
	uk_sched_unlock_irqrestore(s, flags);
#endif
}

UK_SYSCALL_R_DEFINE(int, sched_getaffinity, int, pid, long, cpusetsize,
						unsigned long*, mask)
{
	UK_WARN_STUBBED();
	/* NOTE: Some applications use this to get the count of CPUs,
	 *       and the result must be positive.
	 *       So just return CPU0 to make them run.
	 */
	UK_ASSERT(cpusetsize > 0);
	UK_ASSERT(mask);
	memset(mask, 0, cpusetsize);

	/* Set CPU0 */
	*mask = 1UL << 0;

	return cpusetsize;
}

UK_SYSCALL_R_DEFINE(int, sched_setaffinity, int, pid, long, cpusetsize,
						unsigned long*, mask)
{
	UK_WARN_STUBBED();
	return 0;
}

#if CONFIG_HAVE_SMP
struct membarrier_request {
	unsigned int completed;
	bool sync_core;
};

static __isr void membarrier_local(bool sync_core)
{
	uk_arch_mb();
	if (!sync_core)
		return;

#if CONFIG_ARCH_X86_64
	{
		__u32 eax, ebx, ecx, edx;

		uk_arch_x86_64_cpuid(0, 0, &eax, &ebx, &ecx, &edx);
	}
#elif CONFIG_ARCH_ARM_64
	uk_arch_arm64_isb();
#endif
}

static __isr void membarrier_ack(struct uk_lcpu_regs *regs __unused, void *arg)
{
	struct membarrier_request *req = arg;

	membarrier_local(req->sync_core);
	__atomic_add_fetch(&req->completed, 1, __ATOMIC_RELEASE);
}

static int membarrier_broadcast(bool sync_core)
{
	struct membarrier_request req = {
		.sync_core = sync_core,
	};
	const struct uk_lcpu_func call = {
		.fn = membarrier_ack,
		.user = &req,
	};
	__u64 targets[CONFIG_UKPLAT_CPU_MAXCOUNT];
	__u64 self = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	unsigned int count = 0, idx;
	int rc = 0;

	for (idx = 0; idx < CONFIG_UKPLAT_CPU_MAXCOUNT; idx++) {
		if (idx != self && uk_sched_get_cpu(idx))
			targets[count++] = idx;
	}
	if (count && unlikely(uk_lcpu_irqs_disabled()))
		return -EWOULDBLOCK;

	uk_arch_mb();
	if (count) {
		rc = uk_lcpu_run(targets, &count, &call, 0);
		/* Wait for replies from the CPUs queued on a partial run. */
		while (__atomic_load_n(&req.completed,
				       __ATOMIC_ACQUIRE) < count)
			uk_arch_spinwait();
	}
	membarrier_local(sync_core);
	return rc;
}
#endif /* CONFIG_HAVE_SMP */

#define MEMBARRIER_SUPPORTED_CMDS (\
	MEMBARRIER_CMD_GLOBAL | \
	MEMBARRIER_CMD_GLOBAL_EXPEDITED | \
	MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED | \
	MEMBARRIER_CMD_PRIVATE_EXPEDITED | \
	MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED | \
	MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE | \
	MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE)

UK_LLSYSCALL_R_DEFINE(int, membarrier, int, cmd, unsigned int, flags,
		      int __unused, cpu_id)
{
#if CONFIG_HAVE_SMP
	bool sync_core = cmd == MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE;
#endif

	/*
	 * membarrier is intended as an optimized alternative to using SMP-safe
	 * memory barriers in threads that might run in parallel.
	 * In essence, it allows threads in the fast path to proceed without
	 * barriers, while providing a safe option to trigger a barrier between
	 * running threads on demand with the `membarrier` syscall.
	 * Only threads actively executing on different cores are affected,
	 * since sleeping threads are implicitly already "barriered".
	 *
	 * Without SMP support membarrier is a no-op, since only a single thread
	 * -- the one calling membarrier -- can run at one time.
	 * With SMP support, membarrier needs to force (a subset of) cores on
	 * the system to execute memory barriers.
	 */
	if (unlikely(flags))
		return -EINVAL;
	switch (cmd) {
	case MEMBARRIER_CMD_QUERY:
		return MEMBARRIER_SUPPORTED_CMDS;
	case MEMBARRIER_CMD_GLOBAL:
	case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
#if CONFIG_HAVE_SMP
		return membarrier_broadcast(sync_core);
#else
		return 0;
#endif
	case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
		/* Registrations not supported; no-op */
		return 0;
	default:
		return -EINVAL;
	}
}
