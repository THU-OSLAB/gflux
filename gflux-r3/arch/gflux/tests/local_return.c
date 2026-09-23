// SPDX-License-Identifier: GPL-2.0
/* Fault injection compiled only with SELFTEST and MPK; private-state access. */
bool gflux_local_return_probe(struct gflux_context *context)
{
	extern const char __gflux_iret_probe[];
	struct gflux_return_state *state = current->thread.return_state;

	if (context->vector == GFLUX_TRAP_UD &&
	    context->ip == (unsigned long)__gflux_iret_probe &&
	    context->pkru == GFLUX_MPK_APP_PKRU &&
	    gflux_local_return_source(context->ip, context->sp) && state->probe_inflight) {
		state->probe_inflight = false;
		context->ip = (unsigned long)__gflux_iret_pop;
		return true;
	}
	return false;
}

void gflux_local_return_probe_notify(void)
{
	unsigned long flags;
	unsigned int cpu, before;

	/* The test-only UD2 has entered the real exception path with App PKRU
	 * and a live outer Shared frame. Nest a real R0 poll/UINTR delivery here,
	 * then finish both returns. Application execution must still succeed.
	 */
	local_irq_save(flags);
	cpu = smp_processor_id();
	before = kstat_irqs_cpu(GFLUX_IRQ_IPI, cpu);
	BUG_ON(gflux_notify_send(cpu,
		GFLUX_UINTR_VEC_IPI_BASE + GFLUX_IPI_CALLFUNC));
	local_irq_enable();
	BUG_ON(kstat_irqs_cpu(GFLUX_IRQ_IPI, cpu) == before);
	local_irq_restore(flags);
	pr_info_once("gflux local return window injected: app_pkru_exception=1 nested_notify=1\n");
}

static bool local_return_probe_arm(unsigned int pkru)
{
	struct gflux_return_state *state = current->thread.return_state;

	if (pkru != GFLUX_MPK_APP_PKRU || !state->probe_pending)
		return false;
	state->probe_pending = false;
	state->probe_inflight = true;
	return true;
}
