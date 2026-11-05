// SPDX-License-Identifier: GPL-2.0
/*
 * Asynchronous current-ASID tickets and batched cross-root acknowledgements.
 * Published requests remain immutable until ACK. Linux retains old frames
 * until a gather/lazy completion; scheduler entry drains before changing task
 * or ASID. IRQ consumers allocate nothing and never take a writer's PTE lock.
 */
#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/cpu.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/preempt.h>
#include <linux/string.h>
#include <asm/irqflags.h>
#include <asm/processor.h>
#include <asm/upf.h>
#include <asm/upf-tlb.h>
#include <asm/uintr.h>
#include <uapi/asm/flux_ops.h>

#define UPF_TLB_SHARED_KEY (-1)

/*
 * One permanent software publisher per CPU. It may remain in flight while
 * that task continues updating PTEs, but must drain before a context switch.
 */
struct upf_tlb_request {
	unsigned long addresses[FLUX_UPF_TLB_BATCH_PAGES];
	unsigned int count;
	int proc_key;
	bool icache;
	atomic_long_t pending;
};

static DEFINE_PER_CPU_ALIGNED(struct upf_tlb_request, upf_tlb_request);
static atomic_long_t upf_tlb_doorbells = ATOMIC_LONG_INIT(0);
static_assert(NR_CPUS <= BITS_PER_LONG);

static void publish_other_roots(const unsigned long *addresses,
				unsigned int count, int proc_key, bool shared,
				unsigned long pending);

void flux_upf_service_tlb(void)
{
	unsigned long bit = BIT(raw_smp_processor_id());
	unsigned long flags;
	int cpu;

	if (!(atomic_long_read_acquire(&upf_tlb_doorbells) & bit))
		return;
	/* A nested consumer must not ACK a publisher slot already reused by it. */
	local_irq_save(flags);
	/* Complete the hint clear before examining any publisher's payload. */
	atomic_long_fetch_andnot(bit, &upf_tlb_doorbells);
	for_each_possible_cpu(cpu) {
		struct upf_tlb_request *request =
			&per_cpu(upf_tlb_request, cpu);
		unsigned int i;

		if (!(atomic_long_read_acquire(&request->pending) & bit))
			continue;
		if (request->icache) {
			asm volatile("fence.i" ::: "memory");
		} else if (request->proc_key == UPF_TLB_SHARED_KEY ||
			   request->proc_key == current_proc_key()) {
			BUG_ON(!request->count ||
			       request->count > FLUX_UPF_TLB_BATCH_PAGES);
			for (i = 0; i < request->count; i++)
				flux_upf_local_flush(request->addresses[i]);
		}
		/*
		 * A departed root is fenced by the native switch before re-entry.
		 * ACK covers the entire vector, after its last payload access.
		 */
		atomic_long_fetch_andnot_release(bit, &request->pending);
	}
	local_irq_restore(flags);
}

/*
 * Retire each token, not just the last one. The oldest entry supplies bounded
 * backpressure when the software window or hardware ticket table is full.
 */
static void complete_oldest_ticket(struct flux_upf_tlb_batch *batch)
{
	BUG_ON(!batch->ticket_count || batch->issuer_key != current_proc_key());
	flux_upf_wait_flush(batch->tickets[batch->ticket_head]);
	batch->ticket_head =
		(batch->ticket_head + 1) % ARRAY_SIZE(batch->tickets);
	batch->ticket_count--;
}

static void complete_mailbox(void)
{
	struct upf_tlb_request *request = this_cpu_ptr(&upf_tlb_request);

	/* Reciprocal software shootdowns must keep servicing their consumers. */
	while (atomic_long_read_acquire(&request->pending)) {
		flux_upf_service_tlb();
		cpu_relax();
	}
}

static void complete_requests(struct flux_upf_tlb_batch *batch)
{
	while (batch->ticket_count)
		complete_oldest_ticket(batch);
	complete_mailbox();
}

static void submit_current_asid(struct flux_upf_tlb_batch *batch,
				const unsigned long *addresses,
				unsigned int count)
{
	/* Read ownership after the preceding PTE stores, never at leaf lookup. */
	u64 mask = flux_upf_active_harts();
	unsigned int i;

	if (is_power_of_2(mask)) {
		/* The current CPU is necessarily this root's sole recorded hart. */
		for (i = 0; i < count; i++)
			flux_upf_local_flush(addresses[i]);
		return;
	}
	if (IS_ENABLED(CONFIG_GFLUX_UPF_TLB_UIPI)) {
		unsigned long pending = flux_upf_hart_cpus(mask);

		pending &= ~BIT(raw_smp_processor_id());
		for (i = 0; i < count; i++)
			flux_upf_local_flush(addresses[i]);
		if (pending)
			publish_other_roots(addresses, count, current_proc_key(),
					    false, pending);
		return;
	}
	for (i = 0; i < count; i++) {
		unsigned long ticket;

		if (batch->ticket_count == ARRAY_SIZE(batch->tickets))
			complete_oldest_ticket(batch);
		do {
			ticket = flux_upf_remote_flush(addresses[i], mask);
			if (!ticket) {
				if (batch->ticket_count)
					complete_oldest_ticket(batch);
				else
					flux_upf_service_tlb();
			}
		} while (!ticket);
		if (!batch->ticket_count)
			batch->issuer_key = current_proc_key();
		batch->tickets[(batch->ticket_head + batch->ticket_count) %
			       ARRAY_SIZE(batch->tickets)] = ticket;
		batch->ticket_count++;
	}
}

static unsigned long tlb_pending_cpus(int proc_key, int current_key,
				      bool shared)
{
	unsigned long pending = 0;
	int cpu;

	/* Pair with destination-key publication before the native switch. */
	smp_mb();
	for_each_online_cpu(cpu) {
		int active = READ_ONCE(per_cpu(tls_pcpu, cpu).current_proc_key);

		if (cpu == raw_smp_processor_id() ||
		    (shared ? active == current_key : active != proc_key))
			continue;
		pending |= BIT(cpu);
	}
	return pending;
}

static void publish_other_roots(const unsigned long *addresses,
				unsigned int count, int proc_key, bool shared,
				unsigned long pending)
{
	struct upf_tlb_request *request = this_cpu_ptr(&upf_tlb_request);
	int cpu;

	/* Reuse only after the old payload's last reader has acknowledged it. */
	complete_mailbox();
	memcpy(request->addresses, addresses, count * sizeof(*addresses));
	request->count = count;
	request->icache = false;
	request->proc_key = shared ? UPF_TLB_SHARED_KEY : proc_key;
	atomic_long_set_release(&request->pending, pending);
	/* The pending store must be visible before a peer can consume its hint. */
	atomic_long_fetch_or_release(pending, &upf_tlb_doorbells);
	/* Publish the complete vector before ringing any receiver's doorbell. */
	for_each_possible_cpu(cpu) {
		if (pending & BIT(cpu))
			flux_uintr_send_ipi(raw_smp_processor_id(), cpu,
					    FLUX_IPI_TLB);
	}
}

/*
 * The caller pins the CPU only while publishing/collecting. No ticket or
 * software request survives a scheduler switch, so other tasks cannot strand
 * the bounded window under a foreign ASID. Submission itself does not wait.
 */
static void submit_pages(struct flux_upf_tlb_batch *batch,
			 const unsigned long *addresses, unsigned int count,
			 int proc_key, bool shared)
{
	unsigned long all = FLUX_UPF_FLUSH_ALL;
	unsigned long pending;
	int current_key = current_proc_key();

	BUG_ON(!count || count > FLUX_UPF_TLB_BATCH_PAGES);
	if (count >= FLUX_UPF_TLB_FULL_THRESHOLD) {
		addresses = &all;
		count = 1;
	}
	flux_upf_service_tlb();
	if (shared || proc_key == current_key) {
		submit_current_asid(batch, addresses, count);
		if (!shared)
			return;
	}
	pending = tlb_pending_cpus(proc_key, current_key, shared);
	if (pending)
		publish_other_roots(addresses, count, proc_key, shared,
				    pending);
}

static void submit_pending(struct flux_upf_tlb_batch *batch)
{
	unsigned int count = batch->count;

	if (!count)
		return;
	batch->count = 0;
	submit_pages(batch, batch->addresses, count, batch->proc_key,
		     batch->shared);
}

void flux_upf_flush_lazy_mmu_mode(void)
{
	struct flux_upf_tlb_batch *batch = &current->thread.upf_tlb;

	if (!batch->count && !batch->ticket_count &&
	    !atomic_long_read(&raw_cpu_ptr(&upf_tlb_request)->pending))
		return;
	preempt_disable();
	submit_pending(batch);
	complete_requests(batch);
	preempt_enable();
}

void flux_upf_sync_leaf(const struct flux_upf_leaf *leaf)
{
	struct flux_upf_tlb_batch *batch = &current->thread.upf_tlb;

	BUG_ON(in_interrupt());
	preempt_disable();
	/*
	 * Returning from a replacement/directory withdrawal is a reuse boundary.
	 * Older asynchronous revocations and this one must all be complete.
	 */
	submit_pending(batch);
	submit_pages(batch, &leaf->address, 1, leaf->proc_key, leaf->shared);
	complete_requests(batch);
	preempt_enable();
}

void flux_upf_defer_leaf(const struct flux_upf_leaf *leaf)
{
	struct flux_upf_tlb_batch *batch = &current->thread.upf_tlb;

	BUG_ON(in_interrupt());
	if (!batch->depth) {
		flux_upf_sync_leaf(leaf);
		return;
	}
	preempt_disable();
	if (batch->count && (batch->proc_key != leaf->proc_key ||
			     batch->shared != leaf->shared))
		submit_pending(batch);
	if (!batch->count) {
		batch->proc_key = leaf->proc_key;
		batch->shared = leaf->shared;
	} else if (batch->addresses[batch->count - 1] == leaf->address) {
		goto done;
	}
	batch->addresses[batch->count++] = leaf->address;
	if (batch->count == ARRAY_SIZE(batch->addresses))
		submit_pending(batch);
done:
	preempt_enable();
}

void flux_upf_enter_lazy_mmu_mode(void)
{
	BUG_ON(in_interrupt());
	current->thread.upf_tlb.depth++;
}

void flux_upf_leave_lazy_mmu_mode(void)
{
	struct flux_upf_tlb_batch *batch = &current->thread.upf_tlb;

	BUG_ON(!batch->depth);
	if (!--batch->depth)
		flux_upf_flush_lazy_mmu_mode();
}

/*
 * FENCE.I is local and not ASID scoped. The mailbox is reused only after TLB
 * completion; inactive-root re-entry also executes FENCE.I at a real switch.
 */
void flux_upf_sync_icache(void)
{
	struct upf_tlb_request *request;
	unsigned long pending = 0;
	int cpu;

	BUG_ON(in_interrupt());
	preempt_disable();
	flux_upf_flush_lazy_mmu_mode();
	flux_upf_service_tlb();
	asm volatile("fence rw,rw; fence.i" ::: "memory");
	request = this_cpu_ptr(&upf_tlb_request);
	for_each_online_cpu(cpu)
		if (cpu != raw_smp_processor_id())
			pending |= BIT(cpu);
	request->icache = true;
	atomic_long_set_release(&request->pending, pending);
	atomic_long_fetch_or_release(pending, &upf_tlb_doorbells);
	for_each_online_cpu(cpu) {
		if (pending & BIT(cpu))
			flux_uintr_send_ipi(raw_smp_processor_id(), cpu,
					    FLUX_IPI_TLB);
	}
	complete_mailbox();
	preempt_enable();
}
