/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/assert.h>
#include <uk/file/pollqueue.h>

static bool pollq_notify_n(struct uk_pollq *q, uk_pollevent set, int one,
			   bool only_waiting)
{
	bool woken = false;

	uk_rwlock_wlock(&q->waitlock);
	if (q->waitmask & set) {
		struct uk_waitq_ticket *ticket;
		uk_pollevent seen = 0;
		unsigned long flags;

		ukplat_spin_lock_irqsave(&q->waitq.lock, flags);
		uk_list_for_each_entry(ticket, &q->waitq.waiters, link) {
			struct uk_thread *thread =
				uk_thread_of_wait_ticket(ticket);

			seen |= ticket->cookie;
			if (!(ticket->cookie & set))
				continue;
			if (only_waiting) {
				if (!uk_thread_wake_if_waiting(thread))
					continue;
			} else {
				uk_thread_wake(thread);
			}
			woken = true;
			if (one)
				break;
		}
		ukplat_spin_unlock_irqrestore(&q->waitq.lock, flags);
		if (!one || !woken)
			q->waitmask = seen;
	}
	uk_rwlock_wunlock(&q->waitlock);
	return woken;
}

#if CONFIG_LIBUKFILE_CHAINUPDATE
static void pollq_propagate(struct uk_pollq *q,
			    enum uk_poll_chain_op op, uk_pollevent set)
{
	uk_mutex_lock(&q->proplock);
	if (q->propmask & set) {
		struct uk_poll_chain *exclusive = NULL;
		struct uk_poll_chain *t;
		uk_pollevent seen = 0;

		/* Tag this queue in case of chaining loops */
		UK_ASSERT(!q->_tag);
		q->_tag = uk_thread_current();
		/* Walk chain list & propagate updates */
		UK_STAILQ_FOREACH(t, &q->prop, list_entry) {
			uk_pollevent req = set & t->mask;

			seen |= t->mask;
			if (req) {
				switch (t->type) {
				case UK_POLL_CHAINTYPE_UPDATE:
					switch (op) {
					case UK_POLL_CHAINOP_CLEAR:
						uk_pollq_clear(t->queue, req);
						break;
					case UK_POLL_CHAINOP_SET:
						uk_pollq_set(t->queue, req);
						break;
					}
					break;
				case UK_POLL_CHAINTYPE_CALLBACK_EXCLUSIVE:
					if (op != UK_POLL_CHAINOP_SET ||
					    exclusive)
						break;
					if (t->exclusive(req, t))
						exclusive = t;
					break;
				case UK_POLL_CHAINTYPE_CALLBACK:
					t->callback(req, op, t);
					break;
				}
			}
		}
		if (exclusive && UK_STAILQ_NEXT(exclusive, list_entry)) {
			UK_STAILQ_REMOVE(&q->prop, exclusive,
					 struct uk_poll_chain, list_entry);
			UK_STAILQ_INSERT_TAIL(&q->prop, exclusive, list_entry);
		}
		q->propmask = seen; /* Prune propmask */
		q->_tag = NULL; /* Clear tag */
	}
	uk_mutex_unlock(&q->proplock);
}
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */

uk_pollevent uk_pollq_clear(struct uk_pollq *q, uk_pollevent clr)
{
	uk_pollevent prev;

#if CONFIG_LIBUKFILE_POLLED
	if (UK_POLLQ_IS_POLLED(q))
		return 0;
#endif /* CONFIG_LIBUKFILE_POLLED */

#if CONFIG_LIBUKFILE_CHAINUPDATE
	if (q->_tag == uk_thread_current()) /* Chaining update loop, return */
		return 0;
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */

	prev = uk_and(&q->events, ~clr);
#if CONFIG_LIBUKFILE_CHAINUPDATE
	pollq_propagate(q, UK_POLL_CHAINOP_CLEAR, clr);
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */
	return prev;
}

static uk_pollevent pollq_set_n(struct uk_pollq *q, uk_pollevent set, int one,
				bool *woken)
{
	uk_pollevent prev;
	bool notified;

	if (woken)
		*woken = false;
	if (!set)
		return 0;

#if CONFIG_LIBUKFILE_CHAINUPDATE
	if (q->_tag == uk_thread_current()) /* Chaining update loop, return */
		return 0;
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */

#if CONFIG_LIBUKFILE_POLLED
	if (UK_POLLQ_IS_POLLED(q))
		prev = 0;
	else
#endif /* CONFIG_LIBUKFILE_POLLED */
		prev = uk_or(&q->events, set);

	notified = pollq_notify_n(q, set, one, !!woken);
	if (woken)
		*woken = notified;
#if CONFIG_LIBUKFILE_CHAINUPDATE
	pollq_propagate(q, UK_POLL_CHAINOP_SET, set);
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */
	return prev;
}

uk_pollevent uk_pollq_set_n(struct uk_pollq *q, uk_pollevent set, int one)
{
	return pollq_set_n(q, set, one, NULL);
}

bool uk_pollq_set_wake(struct uk_pollq *q, uk_pollevent set, int one)
{
	bool woken;

	pollq_set_n(q, set, one, &woken);
	return woken;
}

uk_pollevent uk_pollq_assign_n(struct uk_pollq *q, uk_pollevent val, int one)
{
	uk_pollevent prev;
	uk_pollevent set;
#if CONFIG_LIBUKFILE_CHAINUPDATE
	uk_pollevent clr;
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */

#if CONFIG_LIBUKFILE_POLLED
	if (UK_POLLQ_IS_POLLED(q))
		return uk_pollq_set_n(q, val, one);
#endif /* CONFIG_LIBUKFILE_POLLED */

#if CONFIG_LIBUKFILE_CHAINUPDATE
	if (q->_tag == uk_thread_current()) /* Chaining update loop, return */
		return 0;
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */

	prev = uk_exchange_n(&q->events, val);
	set = val & ~prev;
	if (set)
		pollq_notify_n(q, set, one, false);
#if CONFIG_LIBUKFILE_CHAINUPDATE
	clr = prev & ~val;
	if (clr)
		pollq_propagate(q, UK_POLL_CHAINOP_CLEAR, clr);
	if (set)
		pollq_propagate(q, UK_POLL_CHAINOP_SET, set);
#endif /* CONFIG_LIBUKFILE_CHAINUPDATE */
	return prev;
}
