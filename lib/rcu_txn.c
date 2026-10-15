// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Single-writer RCU pseudo-transactions: the out-of-line paths
 *
 * Copyright (C) 2026 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 *
 * The inline paths are in <linux/rcu_txn.h>.  This file holds the code that
 * allocates a transaction's descriptor or takes it from a pool.  It also holds
 * the commit that installs proxies, and the resolve sections in which readers
 * read them.
 */

#include <kunit/visibility.h>
#include <linux/align.h>
#include <linux/bug.h>
#include <linux/cache.h>
#include <linux/container_of.h>
#include <linux/cpumask.h>
#include <linux/export.h>
#include <linux/hardirq.h>
#include <linux/irqflags.h>
#include <linux/lockdep.h>
#include <linux/math.h>
#include <linux/overflow.h>
#include <linux/percpu.h>
#include <linux/preempt.h>
#include <linux/rcu_txn.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/srcu.h>
#include <linux/stddef.h>
#include <linux/string.h>

#include "rcu_txn_internal.h"

/*
 * Resolve sections
 * ================
 *
 * See "Readers and reclaim" in <linux/rcu_txn.h>.  The sections have their own
 * atomic SRCU domain.  Its readers are NMI-safe.  Every section disables
 * interrupts, so the wait may run with interrupts disabled, or under a raw
 * spinlock.  The wait also disables interrupts itself: see
 * __rcu_txn_synchronize_resolve().
 *
 * See Documentation/litmus-tests/rcu/RCU-txn+steal.litmus.
 */
DEFINE_STATIC_SRCU_ATOMIC(rcu_txn_resolve_srcu);

/* See rcu_txn_internal.h. */
int __rcu_txn_resolve_enter(void)
{
	RCU_TXN_WARN_ON(!irqs_disabled());
	return srcu_read_lock_atomic(&rcu_txn_resolve_srcu);
}
EXPORT_SYMBOL_IF_KUNIT(__rcu_txn_resolve_enter);

/* See rcu_txn_internal.h. */
void __rcu_txn_resolve_exit(int idx)
{
	RCU_TXN_WARN_ON(!irqs_disabled());
	srcu_read_unlock_atomic(&rcu_txn_resolve_srcu, idx);
}
EXPORT_SYMBOL_IF_KUNIT(__rcu_txn_resolve_exit);

/* See <linux/rcu_txn.h>. */
void *__rcu_txn_resolve_slow(void __rcu **slot, unsigned long tag)
{
	unsigned long flags;
	void *v;
	int idx;

	RCU_LOCKDEP_WARN(!rcu_is_watching(),
			 "rcu_txn: resolve while RCU is not watching");
	idx = srcu_read_lock_atomic_irqsave(&rcu_txn_resolve_srcu, flags);
	/*
	 * The caller's proxy may be stale: see "Readers and reclaim" in
	 * <linux/rcu_txn.h>.  Load the slot again, and resolve what it holds.
	 *
	 * If the slot is settled now, this load-acquire orders the caller's
	 * later loads after it.  A proxy gets the same from the load-acquire
	 * (A) of its selector.
	 */
	v = unrcu_pointer(smp_load_acquire(slot));
	if (rcu_txn_is_proxy(v, tag))
		v = __rcu_txn_proxy_resolve(__rcu_txn_untag(v, tag));
	srcu_read_unlock_atomic_irqrestore(&rcu_txn_resolve_srcu, idx, flags);
	return v;
}
EXPORT_SYMBOL_GPL(__rcu_txn_resolve_slow);

/* See rcu_txn_internal.h. */
void __rcu_txn_synchronize_resolve(void)
{
	unsigned long flags;

	/* An NMI would wait for the section it interrupted. */
	WARN_ON_ONCE(in_nmi());
	/*
	 * The callers of synchronize_srcu_atomic() on one domain take turns.
	 * One drives a grace period, and the others spin until it ends.  This
	 * wait may be called from an interrupt handler.  A handler that
	 * interrupted the driving caller on its own CPU would spin forever.
	 * So every wait runs with interrupts disabled.
	 */
	local_irq_save(flags);
	synchronize_srcu_atomic(&rcu_txn_resolve_srcu);
	local_irq_restore(flags);
}
EXPORT_SYMBOL_IF_KUNIT(__rcu_txn_synchronize_resolve);

/*
 * Local transactions
 * ==================
 *
 * A local handle, initialized by rcu_txn_init_local(), takes its descriptor
 * from its CPU's pool of RCU_TXN_LOCAL_POOL descriptors.  It stays on that CPU
 * until its commit or cancel, which gives the descriptor back to the same
 * pool.  Such a transaction allocates nothing, so its commit cannot fail for
 * want of memory.
 *
 * The descriptors of a pool are static, in the per-CPU data.  A pool never
 * allocates.  rcu_txn_local_build() links them the first time that the CPU
 * uses its pool.
 *
 * A descriptor of a pool is free, held by a handle, settled, or in a batch.
 * A batch is a set of settled descriptors that wait for one grace period.
 * These functions move a descriptor:
 *
 *   free -> held       rcu_txn_init_local().
 *   held -> free       __rcu_txn_local_put(), for a cancel or a commit that
 *                      installed no proxy.
 *   held -> settled    __rcu_txn_local_retire(), for a commit that installed
 *                      proxies, once it settled them.
 *   settled -> batch   rcu_txn_local_queue(), if a batch is idle or done.  Its
 *                      caller then queues the batch with call_rcu_hurry().
 *   batch -> free      rcu_txn_local_reap(), once the callback marked the
 *                      batch done.  This is a grace period after the settles.
 *   settled -> free,   rcu_txn_local_steal(), when a handle finds no free
 *   batch -> free      descriptor and no done batch holds one.  It waits in
 *                      __rcu_txn_synchronize_resolve(), which spins with
 *                      interrupts disabled until the resolve sections in
 *                      flight end.  Then no reader can still read these
 *                      descriptors.
 *
 * Only the pool's CPU moves a descriptor, with interrupts disabled.  So these
 * four states always hold the whole pool.  The callback of a batch moves no
 * descriptor: it only marks the batch done.  It may run on another CPU, as
 * with rcu_nocbs, and a hardirq may interrupt it.  Neither leaves a descriptor
 * in transit.
 *
 * A pool has RCU_TXN_LOCAL_BATCHES batches.  A batch holds any number of
 * descriptors.  While every batch is queued, settled descriptors stay
 * settled.  The next retire or take then tries again.
 *
 * A batch stolen from stays queued until its callback runs, because its
 * rcu_head is still queued.  The batch is then found done and empty.
 *
 * The free list is a stack: rcu_txn_init_local() takes the descriptor on top.
 * So a CPU keeps using the descriptors that it used last, and the bottom of
 * the stack stays untouched.  Descriptors enter the stack as follows:
 *
 * - A cancel, or a commit that installed no proxy, puts its descriptor on
 *   top.
 * - rcu_txn_local_reap() puts the descriptors of a done batch on top, as a
 *   block.  The descriptor that was settled last is on top of the block.
 * - rcu_txn_local_steal() puts what it takes back on top.  The settled list
 *   ends above the batches.  Within each list, the descriptor that was
 *   settled last stays on top.
 *
 * A done batch is taken back when its pool queues settled descriptors, or
 * when the stack is empty.  Until then, a take uses the descriptors that are
 * already in the stack.
 *
 * The lists are singly linked.  Each list also points to its last descriptor,
 * so that a whole list moves in constant time.  A move writes to the last
 * descriptor of the list that moves.  It reads no other descriptor.  A push
 * or a pop writes only to its own descriptor and to the list.
 *
 * A caller must hold at most one local handle per context: task, softirq and
 * hardirq.  CONFIG_DEBUG_RCU_TXN checks this: a second handle in one context
 * warns.  Handles then hold at most three descriptors of a pool, and a steal
 * finds the rest.  A handle that finds nothing is past that bound: it warns,
 * and its commit fails.
 *
 * Steals
 * ------
 * A pool steals when its CPU takes descriptors faster than its batches come
 * back:
 *
 * - A CPU that commits without a pause steals once per RCU_TXN_LOCAL_POOL
 *   commits that installed proxies.
 * - Bursts of at most half a pool do not steal, if a grace period separates
 *   them.  A burst leaves most of its descriptors settled, because every
 *   batch is queued.  The next burst queues them.  So they are free one burst
 *   later.
 *
 * The cost of a steal is its wait, with interrupts disabled.  The wait lasts
 * until the resolve sections in flight on every CPU are over.  Steals of
 * several CPUs take turns: see synchronize_srcu_atomic().
 *
 * See Documentation/litmus-tests/rcu/RCU-txn+steal.litmus and
 * RCU-txn+recycle.litmus.
 */

/*
 * A descriptor of a pool, with room for RCU_TXN_LOCAL_CAP records.  The fields
 * that the lists of the pool use come first.  The records are aligned on
 * RCU_TXN_RECORD_ALIGN, because a proxy is the address of a record plus a tag.
 */
struct rcu_txn_local_desc {
	struct rcu_txn_local_desc *next;	/* in a list of its CPU */
	unsigned int cpu;			/* the CPU of the pool */
#ifdef CONFIG_DEBUG_RCU_TXN
	unsigned char ctx;	/* enum rcu_txn_ctx of the handle that holds it */
#endif
	TRAILING_OVERLAP(struct rcu_txn_desc, desc, records,
		struct rcu_txn_record __records[RCU_TXN_LOCAL_CAP];
	);
};

static_assert(offsetof(struct rcu_txn_local_desc, __records) ==
	      offsetof(struct rcu_txn_local_desc, desc.records));
/* @desc is not first: its records must still be aligned. */
static_assert(!(offsetof(struct rcu_txn_local_desc, desc.records) %
		RCU_TXN_RECORD_ALIGN));

/*
 * A list of descriptors.  @tail is the last one.  It is valid only while the
 * list is not empty.
 */
struct rcu_txn_local_list {
	struct rcu_txn_local_desc *head;
	struct rcu_txn_local_desc *tail;
};

enum rcu_txn_batch_state {
	RCU_TXN_BATCH_IDLE,		/* may be queued */
	RCU_TXN_BATCH_QUEUED,		/* its callback is pending */
	RCU_TXN_BATCH_DONE,		/* its callback ran */
};

/* The batches of a pool.  Each one waits for its own grace period. */
#define RCU_TXN_LOCAL_BATCHES	2

/* Settled descriptors that wait for one grace period. */
struct rcu_txn_local_batch {
	struct rcu_head rcu;
	struct rcu_txn_local_list descs;	/* changed by its CPU only */
	int state;			/* the callback's only store: DONE */
};

/*
 * A CPU's pool.  It is static: RCU_TXN_LOCAL_POOL descriptors of
 * RCU_TXN_LOCAL_CAP records, and RCU_TXN_LOCAL_BATCHES batches.  That is
 * 27776 bytes per possible CPU on x86_64, without CONFIG_DEBUG_RCU_TXN.
 */
struct rcu_txn_local_cpu {
	struct rcu_txn_local_list free;	/* a stack: see "Local transactions" */
	/* In no batch yet.  The descriptor that was settled last is first. */
	struct rcu_txn_local_list settled;
	unsigned long steals;
	bool ready;			/* rcu_txn_local_build() ran */
#ifdef CONFIG_DEBUG_RCU_TXN
	/* Open local handles of this CPU, per context level. */
	unsigned int open[RCU_TXN_NR_CTX];
#endif
	struct rcu_txn_local_batch batch[RCU_TXN_LOCAL_BATCHES];
	struct rcu_txn_local_desc descs[RCU_TXN_LOCAL_POOL];
};

static DEFINE_PER_CPU(struct rcu_txn_local_cpu, rcu_txn_local_cpu);

/*
 * Put @ld on top of @list.
 *
 * The lists of a pool change only on its CPU, with interrupts disabled.  An
 * interrupt that changed them in the middle of a change would lose a
 * descriptor, or give it twice.
 */
static void rcu_txn_local_push(struct rcu_txn_local_list *list,
			       struct rcu_txn_local_desc *ld)
{
	lockdep_assert_irqs_disabled();
	if (!list->head)
		list->tail = ld;
	ld->next = list->head;
	list->head = ld;
}

/* Take the descriptor on top of @list.  Return NULL if @list is empty. */
static struct rcu_txn_local_desc *
rcu_txn_local_pop(struct rcu_txn_local_list *list)
{
	struct rcu_txn_local_desc *ld = list->head;

	lockdep_assert_irqs_disabled();
	if (ld)
		list->head = ld->next;
	return ld;
}

/*
 * Move every descriptor of @from to the top of @to, in the same order.  This
 * takes constant time.
 */
static void rcu_txn_local_splice(struct rcu_txn_local_list *to,
				 struct rcu_txn_local_list *from)
{
	lockdep_assert_irqs_disabled();
	if (!from->head)
		return;
	if (!to->head)
		to->tail = from->tail;
	from->tail->next = to->head;
	to->head = from->head;
	from->head = NULL;
}

/*
 * Link the descriptors of this CPU's pool in its free list.  This runs once
 * per CPU, the first time that the CPU uses its pool.  The descriptor of the
 * lowest address ends on top.
 */
static void rcu_txn_local_build(struct rcu_txn_local_cpu *lc)
{
	unsigned int i;

	for (i = RCU_TXN_LOCAL_POOL; i-- > 0; ) {
		struct rcu_txn_local_desc *ld = &lc->descs[i];

		ld->desc.cap = RCU_TXN_LOCAL_CAP;
		ld->cpu = smp_processor_id();
		rcu_txn_local_push(&lc->free, ld);
	}
	lc->ready = true;
}

static void rcu_txn_local_batch_done(struct rcu_head *rcu)
{
	struct rcu_txn_local_batch *b =
			container_of(rcu, struct rcu_txn_local_batch, rcu);

	/*
	 * This runs a grace period after the settles of the batch's
	 * descriptors.  Store-release (D) pairs with the load-acquire (C) of
	 * rcu_txn_local_reap().  The pair orders the plain stores of a reuse
	 * after this grace period: see RCU-txn+recycle+once-mark.litmus.
	 */
	smp_store_release(&b->state, RCU_TXN_BATCH_DONE);
}

/*
 * If the callback of @b ran, move its descriptors to the top of the free list
 * and make @b idle.  Return true if @b is idle.
 */
static bool rcu_txn_local_reap(struct rcu_txn_local_cpu *lc,
			       struct rcu_txn_local_batch *b)
{
	/* Load-acquire (C) pairs with (D) of rcu_txn_local_batch_done(). */
	switch (smp_load_acquire(&b->state)) {
	case RCU_TXN_BATCH_IDLE:
		return true;
	case RCU_TXN_BATCH_DONE:
		rcu_txn_local_splice(&lc->free, &b->descs);
		WRITE_ONCE(b->state, RCU_TXN_BATCH_IDLE);
		return true;
	}
	return false;
}

/*
 * Move every settled descriptor to one batch, if a batch is idle, and mark
 * that batch queued.  Return the batch.  The caller must then pass it to
 * rcu_txn_local_call_rcu().  Return NULL if no batch is idle.  The descriptors
 * then stay settled: the next retire or take tries again.
 */
static noinline struct rcu_txn_local_batch *
__rcu_txn_local_queue(struct rcu_txn_local_cpu *lc)
{
	unsigned int i;

	lockdep_assert_irqs_disabled();
	for (i = 0; i < RCU_TXN_LOCAL_BATCHES; i++) {
		struct rcu_txn_local_batch *b = &lc->batch[i];

		if (!rcu_txn_local_reap(lc, b))
			continue;
		rcu_txn_local_splice(&b->descs, &lc->settled);
		WRITE_ONCE(b->state, RCU_TXN_BATCH_QUEUED);
		return b;
	}
	return NULL;
}

#if IS_ENABLED(CONFIG_KUNIT)
/* A KUnit test may set a function to call in rcu_txn_local_call_rcu(). */
static void (*rcu_txn_local_window_fn)(void *arg);
static void *rcu_txn_local_window_arg;

/* See rcu_txn_internal.h. */
void __rcu_txn_local_set_window_hook(void (*fn)(void *arg), void *arg)
{
	if (fn) {
		rcu_txn_local_window_arg = arg;
		/* Pairs with the load-acquire of rcu_txn_local_window(). */
		smp_store_release(&rcu_txn_local_window_fn, fn);
		return;
	}
	WRITE_ONCE(rcu_txn_local_window_fn, NULL);
	/* The old function runs with preemption disabled.  Wait for it. */
	synchronize_rcu();
}
EXPORT_SYMBOL_IF_KUNIT(__rcu_txn_local_set_window_hook);

static void rcu_txn_local_window(void)
{
	/* Pairs with the store-release of the function above. */
	void (*fn)(void *arg) = smp_load_acquire(&rcu_txn_local_window_fn);

	if (unlikely(fn))
		fn(rcu_txn_local_window_arg);
}
#else
static void rcu_txn_local_window(void)
{
}
#endif

/*
 * Call __rcu_txn_local_queue() unless every batch is queued.  In a burst of
 * commits, every batch is queued for most calls.  This test then saves a
 * function call.
 *
 * A batch whose callback runs right after the test is not seen as done.  Its
 * descriptors stay where they are: the next retire or take tries again.
 */
static inline struct rcu_txn_local_batch *
rcu_txn_local_queue(struct rcu_txn_local_cpu *lc)
{
	unsigned int i;

	for (i = 0; i < RCU_TXN_LOCAL_BATCHES; i++) {
		if (READ_ONCE(lc->batch[i].state) != RCU_TXN_BATCH_QUEUED)
			return __rcu_txn_local_queue(lc);
	}
	return NULL;
}

/*
 * Queue the callback of @b, which rcu_txn_local_queue() returned.  @b may be
 * NULL.
 *
 * The caller restores the interrupt state first.  With interrupts disabled,
 * call_rcu_hurry() only stages the callback for an irq_work, which costs an
 * interrupt.  A caller that was entered with interrupts disabled still pays
 * that.
 *
 * So an interrupt may run on this CPU between rcu_txn_local_queue() and this
 * call.  That is safe:
 *
 * - The interrupt finds @b queued, so it does not queue @b again.  It may
 *   steal the descriptors of @b.  A steal does not use the rcu_head of @b.
 * - The callback cannot run before this call.  So @b is not marked done
 *   early.  No descriptor enters @b while it is queued.  So each descriptor
 *   of @b was settled before this call, and the grace period of the callback
 *   covers it.
 * - The handle keeps preemption disabled until its commit or cancel returns.
 *   So the task stays on the pool's CPU, and it is not scheduled out before
 *   this call.
 */
static void rcu_txn_local_call_rcu(struct rcu_txn_local_batch *b)
{
	if (b) {
		/* A KUnit test may act here, as an interrupt would. */
		rcu_txn_local_window();
		/* Not lazy: a pool waits for these. */
		call_rcu_hurry(&b->rcu, rcu_txn_local_batch_done);
	}
}

/*
 * Take back every descriptor that waits for a grace period, without waiting
 * for one.  Wait for the resolve sections in flight instead.  Each descriptor
 * was settled on this CPU before that wait.
 */
static void rcu_txn_local_steal(struct rcu_txn_local_cpu *lc)
{
	struct rcu_txn_local_list stolen = { };
	unsigned int i;

	/* The settled list goes last, so that it ends on top. */
	for (i = 0; i < RCU_TXN_LOCAL_BATCHES; i++)
		rcu_txn_local_splice(&stolen, &lc->batch[i].descs);
	rcu_txn_local_splice(&stolen, &lc->settled);
	if (!stolen.head)
		return;
	__rcu_txn_synchronize_resolve();
	rcu_txn_local_splice(&lc->free, &stolen);
	WRITE_ONCE(lc->steals, lc->steals + 1);
}

/*
 * Take a descriptor from this CPU's pool.  The caller disables interrupts.
 * Return NULL if handles hold the whole pool.  Set @queued to the batch that
 * this queued, or to NULL: see rcu_txn_local_queue().
 */
static struct rcu_txn_local_desc *
rcu_txn_local_take(struct rcu_txn_local_cpu *lc,
		   struct rcu_txn_local_batch **queued)
{
	unsigned int i;

	lockdep_assert_irqs_disabled();
	*queued = NULL;
	if (unlikely(!lc->ready))
		rcu_txn_local_build(lc);
	/* Descriptors settled while every batch was queued. */
	if (lc->settled.head)
		*queued = rcu_txn_local_queue(lc);
	for (i = 0; !lc->free.head && i < RCU_TXN_LOCAL_BATCHES; i++)
		rcu_txn_local_reap(lc, &lc->batch[i]);
	if (!lc->free.head)
		rcu_txn_local_steal(lc);
	/* The top of the stack: the descriptor that came back last. */
	return rcu_txn_local_pop(&lc->free);
}

#ifdef CONFIG_DEBUG_RCU_TXN
/*
 * Count the handle that takes @ld, at its context level.  Warn if that level
 * already holds a local handle on this CPU.  The caller disables interrupts.
 */
static void rcu_txn_local_debug_open(struct rcu_txn_local_cpu *lc,
				     struct rcu_txn_local_desc *ld)
{
	ld->ctx = __rcu_txn_ctx();
	WARN(lc->open[ld->ctx]++,
	     "rcu_txn: second local handle in one context on CPU %u -- task, softirq and hardirq may each hold one\n",
	     ld->cpu);
}

/* The handle that took @ld gives it back.  The caller disables interrupts. */
static void rcu_txn_local_debug_close(struct rcu_txn_local_cpu *lc,
				      struct rcu_txn_local_desc *ld)
{
	lc->open[ld->ctx]--;
}
#else
static void rcu_txn_local_debug_open(struct rcu_txn_local_cpu *lc,
				     struct rcu_txn_local_desc *ld)
{
}

static void rcu_txn_local_debug_close(struct rcu_txn_local_cpu *lc,
				      struct rcu_txn_local_desc *ld)
{
}
#endif

/**
 * rcu_txn_init_local() - initialize a transaction handle that allocates nothing
 * @t: the handle
 *
 * Use it for a transaction that must not fail for want of memory, such as a
 * removal on a teardown path.  The transaction holds at most
 * RCU_TXN_LOCAL_CAP records.  Its descriptor comes from this CPU's pool.
 * Preemption stays disabled until rcu_txn_commit() or rcu_txn_cancel(), which
 * give the descriptor back to the pool.  Nothing is allocated.  So
 * rcu_txn_record() cannot fail and rcu_txn_commit() returns 0, except for the
 * bugs listed below.
 *
 * When its pool has no free descriptor, rcu_txn_init_local() steals: it takes
 * back the descriptors that wait for a grace period.  It first spins, with
 * interrupts disabled, until the resolve sections in flight are over.  See
 * "Steals", under "Local transactions" above.
 *
 * The writer must not sleep before the commit or the cancel.  It may take or
 * hold a lock that never sleeps, such as a raw spinlock or a bit spinlock.  A
 * CPU's task, softirq and hardirq contexts may each hold one local handle at
 * a time.  CONFIG_DEBUG_RCU_TXN warns about a second one.
 *
 * Each of these is a bug.  It warns and puts the handle in the OOM state.
 * Its commit then publishes nothing, and returns -ENOMEM:
 *
 * - a record or a reserve beyond RCU_TXN_LOCAL_CAP;
 * - a call from NMI;
 * - a CPU whose open local handles hold its whole pool.
 *
 * Context: Any but NMI.  Disables preemption until commit or cancel.
 */
void rcu_txn_init_local(struct rcu_txn *t)
{
	struct rcu_txn_local_batch *queued;
	struct rcu_txn_local_cpu *lc;
	struct rcu_txn_local_desc *ld;
	unsigned long flags;

	rcu_txn_init(t, GFP_NOWAIT);	/* unused: the handle never grows */
	t->local = true;
	preempt_disable();		/* commit or cancel enables it again */
	/* An NMI may have interrupted a change to this CPU's pool. */
	if (WARN_ON_ONCE(in_nmi())) {
		t->state = RCU_TXN_OOM;
		return;
	}
	local_irq_save(flags);
	lc = this_cpu_ptr(&rcu_txn_local_cpu);
	ld = rcu_txn_local_take(lc, &queued);
	if (ld)
		rcu_txn_local_debug_open(lc, ld);
	local_irq_restore(flags);
	rcu_txn_local_call_rcu(queued);
	/* This CPU's handles hold its whole pool. */
	if (WARN_ON_ONCE(!ld)) {
		t->state = RCU_TXN_OOM;
		return;
	}
	__rcu_txn_group_init(&ld->desc.group);
	t->desc = &ld->desc;
	t->records = ld->desc.records;
	t->cap = RCU_TXN_LOCAL_CAP;
}
EXPORT_SYMBOL_GPL(rcu_txn_init_local);

static struct rcu_txn_local_desc *rcu_txn_local_of(struct rcu_txn_desc *desc)
{
	struct rcu_txn_local_desc *ld =
			container_of(desc, struct rcu_txn_local_desc, desc);

	/* Its handle kept preemption disabled since it took the descriptor. */
	RCU_TXN_WARN_ON(ld->cpu != smp_processor_id());
	return ld;
}

/* See <linux/rcu_txn.h>. */
void __rcu_txn_local_put(struct rcu_txn_desc *desc)
{
	struct rcu_txn_local_desc *ld = rcu_txn_local_of(desc);
	struct rcu_txn_local_cpu *lc;
	unsigned long flags;

	local_irq_save(flags);
	lc = this_cpu_ptr(&rcu_txn_local_cpu);
	rcu_txn_local_debug_close(lc, ld);
	rcu_txn_local_push(&lc->free, ld);
	local_irq_restore(flags);
}
EXPORT_SYMBOL_GPL(__rcu_txn_local_put);

/* See rcu_txn_internal.h. */
void __rcu_txn_local_retire(struct rcu_txn_desc *desc)
{
	struct rcu_txn_local_desc *ld = rcu_txn_local_of(desc);
	struct rcu_txn_local_batch *queued;
	struct rcu_txn_local_cpu *lc;
	unsigned long flags;

	local_irq_save(flags);
	lc = this_cpu_ptr(&rcu_txn_local_cpu);
	rcu_txn_local_debug_close(lc, ld);
	rcu_txn_local_push(&lc->settled, ld);
	queued = rcu_txn_local_queue(lc);
	local_irq_restore(flags);
	rcu_txn_local_call_rcu(queued);
}
EXPORT_SYMBOL_IF_KUNIT(__rcu_txn_local_retire);

/* Return the length of @list.  Stop counting past a pool's size. */
static unsigned int rcu_txn_local_len(struct rcu_txn_local_list *list)
{
	struct rcu_txn_local_desc *ld;
	unsigned int n = 0;

	for (ld = list->head; ld && n <= RCU_TXN_LOCAL_POOL; ld = ld->next)
		n++;
	return n;
}

/* See rcu_txn_internal.h. */
unsigned int __rcu_txn_local_count(void)
{
	struct rcu_txn_local_cpu *lc;
	unsigned long flags;
	unsigned int n, i;

	local_irq_save(flags);
	lc = this_cpu_ptr(&rcu_txn_local_cpu);
	if (unlikely(!lc->ready))
		rcu_txn_local_build(lc);
	n = rcu_txn_local_len(&lc->free) + rcu_txn_local_len(&lc->settled);
	for (i = 0; i < RCU_TXN_LOCAL_BATCHES; i++)
		n += rcu_txn_local_len(&lc->batch[i].descs);
	local_irq_restore(flags);
	return n;
}
EXPORT_SYMBOL_IF_KUNIT(__rcu_txn_local_count);

/* The steals of every pool so far. */
unsigned long __rcu_txn_local_steals(void)
{
	unsigned long steals = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		steals += READ_ONCE(per_cpu_ptr(&rcu_txn_local_cpu, cpu)->steals);
	return steals;
}
EXPORT_SYMBOL_IF_KUNIT(__rcu_txn_local_steals);

/*
 * Allocate a transaction descriptor for at least @cap records, with its flip
 * group initialized.  Its capacity is what the allocation holds, which may be
 * more.  Return NULL if it cannot allocate.
 *
 * The descriptor needs two alignments:
 *
 * - RCU_TXN_RECORD_ALIGN (16 bytes) for its records.  A proxy is the address
 *   of a record plus a tag, so the low bits of that address must be zero.
 * - A cache line (SMP_CACHE_BYTES) for the descriptor as a whole.  Readers
 *   on other CPUs read its flip group and its records through installed
 *   proxies.  If the descriptor shared a cache line with another object,
 *   writes to that object would slow these readers down (false sharing).
 *
 * kmalloc() aligns an object at least on the largest power of two that
 * divides its size.  So the size is made a multiple of both alignments:
 *
 * - The size of a descriptor is a multiple of RCU_TXN_RECORD_ALIGN, and so
 *   is the offset of its records.  The static_assert()s that follow struct
 *   rcu_txn_desc check both.
 * - The size is rounded up to a multiple of SMP_CACHE_BYTES below.
 *
 * kmalloc_size_roundup() then keeps the size a multiple of both.  It returns
 * a power of two, or 96, or 192.  A power of two keeps both.  96 is a
 * multiple of 32, and no multiple of a larger cache line size is rounded up
 * to 96.  192 is a multiple of 64, and no multiple of a larger cache line
 * size is rounded up to 192.
 */
static struct rcu_txn_desc *rcu_txn_desc_alloc(unsigned int cap, gfp_t gfp)
{
	struct rcu_txn_desc *desc;
	size_t size;

	/* An overflow saturates, and kmalloc() then fails. */
	size = size_add(struct_size(desc, records, cap), SMP_CACHE_BYTES - 1);
	size = kmalloc_size_roundup(round_down(size, SMP_CACHE_BYTES));
	desc = kmalloc(size, gfp);
	if (!desc)
		return NULL;
	WARN_ON_ONCE(!IS_ALIGNED((unsigned long)desc, SMP_CACHE_BYTES));
	__rcu_txn_group_init(&desc->group);
	desc->cap = (size - sizeof(*desc)) / sizeof(desc->records[0]);
	return desc;
}

/*
 * Free a descriptor that installed no proxy.  It owes no grace period.
 * commit() and cancel() may run under a raw or a bit spinlock.  kfree() is
 * not allowed under a raw spinlock.  Once the per-CPU sheaves are full, SLUB
 * takes a spinlock_t, and PROVE_RAW_LOCK_NESTING reports it.  On PREEMPT_RT,
 * this also holds under a bit spinlock.  kfree_rcu() is allowed under both.
 * It delays the free by a grace period.
 */
void __rcu_txn_free_desc(struct rcu_txn_desc *desc)
{
	kfree_rcu(desc, rcu_head);
}
EXPORT_SYMBOL_GPL(__rcu_txn_free_desc);

/* See <linux/rcu_txn.h>. */
bool __rcu_txn_resize(struct rcu_txn *t, unsigned int cap)
{
	struct rcu_txn_desc *desc;

	/* A local handle has RCU_TXN_LOCAL_CAP records, and no more. */
	if (WARN_ON_ONCE(t->local))
		goto fail;
	desc = rcu_txn_desc_alloc(cap, t->gfp);
	if (!desc)
		goto fail;
	if (t->nr)		/* @records is NULL until first allocated */
		memcpy(desc->records, t->records,
		       (size_t)t->nr * sizeof(*desc->records));
	if (t->desc)		/* NULL until first allocated */
		__rcu_txn_free_desc(t->desc);	/* record() may hold a lock */
	t->desc = desc;
	t->records = desc->records;
	t->cap = desc->cap;
	return true;

fail:
	t->state = RCU_TXN_OOM;	/* sticky */
	return false;
}
EXPORT_SYMBOL_GPL(__rcu_txn_resize);

/* See <linux/rcu_txn.h>. */
bool __rcu_txn_grow(struct rcu_txn *t)
{
	return __rcu_txn_resize(t, t->cap ? t->cap * 2 : RCU_TXN_CAP);
}
EXPORT_SYMBOL_GPL(__rcu_txn_grow);

/* See <linux/rcu_txn.h>. */
void __rcu_txn_commit_desc(struct rcu_txn_desc *desc, unsigned int nr,
			   bool local)
{
	struct rcu_txn_record *records = desc->records;
	unsigned int i;

	__rcu_txn_assert_distinct_slots(records, nr);
	/* Install: readers still resolve to old, the selector being 0. */
	for (i = 0; i < nr; i++) {
		__rcu_txn_excl_slot_installable(&records[i]);
		__rcu_txn_record_install(&desc->group, &records[i]);
	}
	/* Commit: the flip.  Every proxy resolves to new. */
	__rcu_txn_group_commit(&desc->group);
	/* Settle. */
	for (i = 0; i < nr; i++) {
		__rcu_txn_excl_slot_ours(&records[i]);
		__rcu_txn_record_settle(&records[i]);
	}
	/* A reader may still hold a proxy, which lives in the descriptor. */
	if (local)
		__rcu_txn_local_retire(desc);
	else
		kfree_rcu(desc, rcu_head);
}
EXPORT_SYMBOL_GPL(__rcu_txn_commit_desc);
