/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors. All rights reserved. */

/* SIGIO for open files with O_ASYNC */

#include <errno.h>
#include <signal.h>

#include <uk/alloc.h>
#include <uk/init.h>
#include <uk/list.h>
#include <uk/sched.h>
#include <uk/wait.h>

#include "fdio-impl.h"

struct uk_ofile_sigio {
	struct uk_ofile *of;
	/* Reports the poll events of the file */
	struct uk_poll_chain ticket;
	/* Entry in sigio_pending */
	struct uk_list_head pending;
};

/* Files with an event that the owner has not been told yet. Protected by
 * fdio_owner_lock.
 */
static UK_LIST_HEAD(sigio_pending);
static DEFINE_WAIT_QUEUE(sigio_waitq);

/* Sending a signal can report an event as well, for example on a signalfd.
 * That must not happen here, with the lock of a poll queue held. Leave it to
 * the service thread.
 */
static void sigio_event(uk_pollevent events __unused, enum uk_poll_chain_op op,
			struct uk_poll_chain *ticket)
{
	struct uk_ofile_sigio *sigio = ticket->arg;
	unsigned long flags;

	if (op != UK_POLL_CHAINOP_SET)
		return;

	uk_spin_lock_irqsave(&fdio_owner_lock, flags);
	if (uk_list_empty(&sigio->pending))
		uk_list_add_tail(&sigio->pending, &sigio_pending);
	uk_spin_unlock_irqrestore(&fdio_owner_lock, flags);
	uk_waitq_wake_up(&sigio_waitq);
}

/* Take the next file from the list. The file can be closed as soon as the lock
 * is released, so return its owner and keep only that.
 */
static struct uk_sigowner sigio_next_owner(void)
{
	struct uk_sigowner owner = { 0 };
	struct uk_ofile_sigio *sigio;
	unsigned long flags;

	uk_spin_lock_irqsave(&fdio_owner_lock, flags);
	sigio = uk_list_first_entry_or_null(&sigio_pending,
					    struct uk_ofile_sigio, pending);
	if (sigio) {
		uk_list_del_init(&sigio->pending);
		owner = sigio->of->signal_owner;
		if (uk_sigowner_acquire(owner))
			owner.id = 0; /* It has ended */
	}
	uk_spin_unlock_irqrestore(&fdio_owner_lock, flags);
	return owner;
}

static __noreturn void sigio_service_loop(void *unused __unused)
{
	struct uk_sigowner owner;

	for (;;) {
		uk_waitq_wait_event(&sigio_waitq,
				    !uk_list_empty(&sigio_pending));
		owner = sigio_next_owner();
		uk_sigowner_signal(owner, SIGIO);
		uk_sigowner_release(owner);
	}
}

static int sigio_enable(struct uk_ofile *of)
{
	uk_pollevent events = UKFD_POLL_ALWAYS | EPOLLPRI;
	struct uk_ofile_sigio *sigio;

	sigio = uk_malloc(uk_alloc_get_default(), sizeof(*sigio));
	if (unlikely(!sigio))
		return -ENOMEM;

	if (_CAN_READ(of->mode))
		events |= UKFD_POLLIN;
	if (_CAN_WRITE(of->mode))
		events |= UKFD_POLLOUT;

	sigio->of = of;
	sigio->ticket = UK_POLL_CHAIN_CALLBACK(events, sigio_event, sigio);
	UK_INIT_LIST_HEAD(&sigio->pending);
	uk_pollq_register(&of->file->state->pollq, &sigio->ticket);
	uk_store_n(&of->sigio, sigio);
	return 0;
}

static void sigio_disable(struct uk_ofile *of)
{
	struct uk_ofile_sigio *sigio = of->sigio;
	unsigned long flags;

	/* No event is reported anymore after this */
	uk_pollq_unregister(&of->file->state->pollq, &sigio->ticket);

	uk_spin_lock_irqsave(&fdio_owner_lock, flags);
	uk_list_del(&sigio->pending);
	uk_spin_unlock_irqrestore(&fdio_owner_lock, flags);

	uk_store_n(&of->sigio, NULL);
	uk_free(uk_alloc_get_default(), sigio);
}

int fdio_sigio_set(struct uk_ofile *of, bool enable)
{
	int rc = 0;

	_of_lock(of);
	if (enable && !of->sigio)
		rc = sigio_enable(of);
	else if (!enable && of->sigio)
		sigio_disable(of);
	_of_unlock(of);
	return rc;
}

void uk_ofile_sigio_release(struct uk_ofile *of)
{
	if (of->sigio)
		sigio_disable(of);
}

static int sigio_service_init(struct uk_init_ctx *context __unused)
{
	struct uk_thread *thread;

	thread = uk_sched_thread_create_fn1(uk_sched_current(),
					    sigio_service_loop, NULL, 0, 0,
					    false, false, "sigio", NULL, NULL);
	return thread ? 0 : -ENOMEM;
}

uk_late_initcall_prio(sigio_service_init, 0x0, UK_PRIO_EARLIEST);
