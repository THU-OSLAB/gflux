// SPDX-License-Identifier: GPL-2.0
/* Guest adaptation of Flux's syscall/red-zone rewrite policy. Instruction
 * fields come from Linux's x86 decoder, already used by gFlux's XOL path.
 * Records are owned by Linux mm_context, never an implicit host address space.
 */
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/guest_rewrite.h>
#include <asm/insn.h>

enum patch_kind { PATCH_SYSCALL, PATCH_REDZONE };
struct rewrite_patch {
	unsigned long offset;
	u8 length, kind, bytes[MAX_INSN_SIZE];
};
struct rewrite_plan {
	struct rewrite_patch *patches;
	size_t count, capacity;
};
struct rewrite_site {
	unsigned long address;
	u8 length, original[MAX_INSN_SIZE];
};
struct gflux_guest_rewrite_state {
	struct rewrite_site *sites;
	size_t count, capacity;
	u64 epoch;
};

static int reserve_array(void **array, size_t *capacity, size_t count, size_t size)
{
	size_t next, bytes;
	void *replacement;

	if (count <= *capacity)
		return 0;
	if (check_mul_overflow(max(count, (size_t)16), (size_t)2, &next) ||
	    check_mul_overflow(next, size, &bytes))
		return -ENOMEM;
	replacement = kvrealloc(*array, *capacity * size, bytes, GFP_KERNEL);
	if (!replacement)
		return -ENOMEM;
	*array = replacement;
	*capacity = next;
	return 0;
}

static int push_patch(struct rewrite_plan *plan, unsigned long offset,
		      const void *bytes, unsigned int length, enum patch_kind kind)
{
	struct rewrite_patch *patch;
	int error = reserve_array((void **)&plan->patches, &plan->capacity,
				 plan->count + 1, sizeof(*patch));

	if (error)
		return error;
	patch = &plan->patches[plan->count++];
	patch->offset = offset;
	patch->length = length;
	patch->kind = kind;
	memcpy(patch->bytes, bytes, length);
	return 0;
}

static bool ends_region(const struct insn *insn)
{
	u8 op = insn->opcode.bytes[0];

	if (insn->vex_prefix.nbytes)
		return false;
	if (insn->opcode.nbytes == 2)
		return op == 0x0f && insn->opcode.bytes[1] == 0x0b;
	return insn->opcode.nbytes == 1 &&
		(op == 0xc2 || op == 0xc3 || op == 0xca || op == 0xcb ||
		 op == 0xe9 || op == 0xeb || op == 0xea || op == 0xcc ||
		 op == 0xf4 || (op == 0xff &&
		 (X86_MODRM_REG(insn->modrm.value) == 4 || X86_MODRM_REG(insn->modrm.value) == 5)));
}

static int finish_region(struct rewrite_plan *plan, size_t first,
			 bool syscall, bool bad_redzone)
{
	size_t read, write;

	if (syscall)
		return bad_redzone ? -ENOEXEC : 0;
	for (read = first, write = first; read < plan->count; read++)
		if (plan->patches[read].kind != PATCH_REDZONE)
			plan->patches[write++] = plan->patches[read];
	plan->count = write;
	return 0;
}

static bool crosses_page(unsigned long address, unsigned int length)
{
	return offset_in_page(address) + length > PAGE_SIZE;
}

static int plan_redzone(const struct insn *insn, unsigned long address,
			unsigned long offset, struct rewrite_plan *plan, bool *bad)
{
	bool extended_base = X86_REX_B(insn->rex_prefix.value);
	bool extended_index = X86_REX_X(insn->rex_prefix.value);
	s32 displacement = insn->displacement.value;
	s32 adjusted;

	/* VEX/EVEX X and B bits are inverted; VEX2 has neither extension. */
	if (insn->vex_prefix.nbytes >= 3) {
		extended_base = !(insn->vex_prefix.bytes[1] & X86_VEX_B(0xff));
		extended_index = !(insn->vex_prefix.bytes[1] & X86_VEX_X(0xff));
	}
	if (insn->addr_bytes != 8 || !insn->sib.nbytes || extended_base || extended_index ||
	    insn->sib.value != 0x24 || !insn->displacement.nbytes ||
	    displacement >= 0 || displacement < -128)
		return 0;
	/* EVEX disp8 scaling cannot use the scalar eight-byte adjustment. */
	if ((insn->displacement.nbytes != 1 && insn->displacement.nbytes != 4) ||
	    (insn->displacement.nbytes == 1 && insn_is_evex((struct insn *)insn)) ||
	    displacement < -120 || crosses_page(address, insn->length)) {
		*bad = true;
		return 0;
	}
	adjusted = displacement - sizeof(unsigned long);
	return push_patch(plan, offset + insn_offset_displacement((struct insn *)insn),
			  &adjusted, insn->displacement.nbytes, PATCH_REDZONE);
}

static int analyze(const u8 *code, unsigned long address, size_t length,
		   struct rewrite_plan *plan)
{
	static const u8 sigreturn_prefix[] = { 0x48, 0xc7, 0xc0, 0x0f, 0, 0, 0 };
	static const u8 call_gate[] = { 0xff, 0x14, 0x25, 0x08, 0, 0x10, 0 };
	static const u8 jump_gate[] = { 0xff, 0x24, 0x25, 0x18, 0, 0x10, 0 };
	size_t offset = 0, first = 0;
	bool syscall = false, bad_redzone = false;
	int error;

	while (offset < length) {
		struct insn insn;
		bool sigreturn = offset >= sizeof(sigreturn_prefix) &&
			!memcmp(code + offset - sizeof(sigreturn_prefix), sigreturn_prefix,
				sizeof(sigreturn_prefix));

		error = insn_decode(&insn, code + offset, min_t(size_t, MAX_INSN_SIZE, length - offset),
				    INSN_MODE_64);
		/* ELF executable segments are page-rounded. An odd zero-filled
		 * tail ends in an incomplete ADD encoding; libopcodes prints .byte
		 * there. Accept only all-zero padding, not arbitrary decode failures.
		 */
		if (error == -ENODATA && !memchr_inv(code + offset, 0, length - offset))
			break;
		if (error || !insn.length || insn.emulate_prefix_size) {
			if (current->mm)
				pr_warn_ratelimited("guest rewrite decode rejected: address=%lx offset=%zu error=%d\n",
					    address, offset, error);
			return -ENOEXEC;
		}
		if (!insn.vex_prefix.nbytes && insn.opcode.nbytes == 2 &&
		    insn.opcode.bytes[0] == 0x0f && insn.opcode.bytes[1] == 0x05) {
			if (insn.length != 2 || code[offset] != 0x0f || crosses_page(address + offset, 2))
				return -ENOEXEC;
			if (sigreturn) {
				u32 slot = GFLUX_REWRITE_SIGRETURN_NOSTACK;

				if (crosses_page(address + offset - sizeof(slot), sizeof(slot)))
					return -ENOEXEC;
				error = push_patch(plan, offset - sizeof(slot), &slot, sizeof(slot), PATCH_SYSCALL);
				if (error)
					return error;
			}
			error = push_patch(plan, offset, (u8[]){ 0xff, sigreturn ? 0xe0 : 0xd0 },
					   2, PATCH_SYSCALL);
			if (error)
				return error;
			syscall = true;
		} else if (sigreturn && insn.length == sizeof(call_gate) &&
			   !memcmp(code + offset, call_gate, sizeof(call_gate))) {
			if (crosses_page(address + offset, sizeof(call_gate)))
				return -ENOEXEC;
			error = push_patch(plan, offset, jump_gate, sizeof(jump_gate), PATCH_SYSCALL);
			if (error)
				return error;
			syscall = true;
		}
		error = plan_redzone(&insn, address + offset, offset, plan, &bad_redzone);
		if (error)
			return error;
		offset += insn.length;
		if (ends_region(&insn)) {
			error = finish_region(plan, first, syscall, bad_redzone);
			if (error)
				return error;
			first = plan->count;
			syscall = bad_redzone = false;
		}
	}
	return finish_region(plan, first, syscall, bad_redzone);
}

static bool contains(unsigned long start, unsigned long end, const struct rewrite_site *site)
{
	return site->address >= start && site->address < end && site->length <= end - site->address;
}

/* Called only once unmap has committed, not from the speculative arch_unmap
 * hook. Internal brk/ELF unmaps must discard records too, including without a
 * syscall wrapper. Lock ordering is mmap_lock -> record mutex; never fault on
 * application memory while holding the latter.
 */
void gflux_guest_discard_exec(struct mm_struct *mm, unsigned long start, unsigned long end)
{
	struct gflux_guest_rewrite_state *state;
	size_t read, write;

	mutex_lock(&mm->context.host_rewrite_state_mutex);
	state = mm->context.guest_rewrite;
	if (state) {
		state->epoch++;
		for (read = 0, write = 0; read < state->count; read++) {
			struct rewrite_site *site = &state->sites[read];

			if (site->address >= end || site->address + site->length <= start)
				state->sites[write++] = *site;
		}
		state->count = write;
	}
	mutex_unlock(&mm->context.host_rewrite_state_mutex);
}

int gflux_guest_invalidate_exec(void *address, unsigned long length, bool restore)
{
	struct gflux_guest_rewrite_state *state;
	struct rewrite_site *snapshot = NULL;
	unsigned long start = (unsigned long)address, end;
	size_t read, count = 0;
	int error = 0;

	if (!length)
		return 0;
	if (!current->mm || check_add_overflow(start, length, &end))
		return -EINVAL;
	lockdep_assert_held(&current->mm->context.host_rewrite_mutex);
	if (!restore) {
		gflux_guest_discard_exec(current->mm, start, end);
		return 0;
	}
	mutex_lock(&current->mm->context.host_rewrite_state_mutex);
	state = current->mm->context.guest_rewrite;
	if (state && state->count) {
		snapshot = kvmalloc_array(state->count, sizeof(*snapshot), GFP_KERNEL);
		if (!snapshot)
			error = -ENOMEM;
		else
			for (read = 0; read < state->count; read++)
				if (contains(start, end, &state->sites[read]))
					snapshot[count++] = state->sites[read];
	}
	mutex_unlock(&current->mm->context.host_rewrite_state_mutex);
	if (error)
		return error;
	/* No record lock spans a user access: copy_to_user can fault and sleep.
	 * The owning mm transaction mutex also excludes fork's metadata snapshot.
	 */
	for (read = 0; read < count; read++) {
		struct rewrite_site *site = &snapshot[read];

		if (gflux_guest_rewrite_copy_to_user((void __user *)site->address,
						   site->original, site->length)) {
			error = -EFAULT;
			break;
		}
	}
	if (!error)
		gflux_guest_discard_exec(current->mm, start, end);
	kvfree(snapshot);
	return error;
}

int gflux_guest_rewrite_exec(void *address, unsigned long length)
{
	extern const char gflux_vdso_start[], gflux_vdso_end[];
	struct gflux_guest_rewrite_state *state;
	struct rewrite_plan plan = { };
	unsigned long end;
	u8 *code;
	size_t i;
	u64 epoch;
	int error;

	/* The built-in vDSO is trusted image code with explicit r3 call gates.
	 * This early copy happens before the Linux page allocator is available.
	 */
	if (!current->mm && length == gflux_vdso_end - gflux_vdso_start &&
	    !memcmp(address, gflux_vdso_start, length))
		return 0;
	if (!length)
		return 0;
	if (IS_ENABLED(CONFIG_GFLUX_MPK))
		return -EOPNOTSUPP; /* Native MPK scanner/residual handlers still required. */
	if (!current->mm || !address || check_add_overflow((unsigned long)address, length, &end))
		return -EINVAL;
	lockdep_assert_held(&current->mm->context.host_rewrite_mutex);
	error = gflux_guest_invalidate_exec(address, length, true);
	if (error)
		return error;
	mutex_lock(&current->mm->context.host_rewrite_state_mutex);
	state = current->mm->context.guest_rewrite;
	if (!state) {
		state = kzalloc(sizeof(*state), GFP_KERNEL);
		current->mm->context.guest_rewrite = state;
	}
	epoch = state ? state->epoch : 0;
	mutex_unlock(&current->mm->context.host_rewrite_state_mutex);
	if (!state)
		return -ENOMEM;
	code = kvmalloc(length, GFP_KERNEL);
	if (!code)
		return -ENOMEM;
	if (gflux_guest_rewrite_copy_from_user(code, (const void __user *)address, length)) {
		error = -EFAULT;
		goto out;
	}
	error = analyze(code, (unsigned long)address, length, &plan);
	if (error || !plan.count)
		goto out;
	mutex_lock(&current->mm->context.host_rewrite_state_mutex);
	if (epoch != state->epoch) {
		error = -EAGAIN;
		goto unlock;
	}
	if (plan.count > SIZE_MAX - state->count) {
		error = -ENOMEM;
		goto unlock;
	}
	error = reserve_array((void **)&state->sites, &state->capacity,
			      state->count + plan.count, sizeof(*state->sites));
	if (error)
		goto unlock;
	for (i = 0; i < plan.count; i++) {
		const struct rewrite_patch *patch = &plan.patches[i];
		struct rewrite_site *site = &state->sites[state->count++];

		site->address = (unsigned long)address + patch->offset;
		site->length = patch->length;
		memcpy(site->original, code + patch->offset, patch->length);
	}
unlock:
	mutex_unlock(&current->mm->context.host_rewrite_state_mutex);
	if (error)
		goto out;
	for (i = 0; i < plan.count; i++) {
		const struct rewrite_patch *patch = &plan.patches[i];

		if (gflux_guest_rewrite_copy_to_user((u8 __user *)address + patch->offset,
						   patch->bytes, patch->length)) {
			error = -EFAULT;
			/* Failure leaves the caller's range NX, even if rollback faults. */
			gflux_guest_invalidate_exec(address, length, true);
			break;
		}
	}
	mutex_lock(&current->mm->context.host_rewrite_state_mutex);
	if (epoch != state->epoch && !error)
		error = -EAGAIN;
	mutex_unlock(&current->mm->context.host_rewrite_state_mutex);
out:
	kvfree(plan.patches);
	kvfree(code);
	return error;
}

int gflux_guest_rewrite_clone(struct mm_struct *oldmm, struct mm_struct *mm)
{
	struct gflux_guest_rewrite_state *old = oldmm->context.guest_rewrite, *state;
	size_t bytes;

	lockdep_assert_held(&oldmm->context.host_rewrite_mutex);
	mmap_assert_write_locked(oldmm);
	if (!old || !old->count)
		return 0;
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	bytes = array_size(old->count, sizeof(*old->sites));
	state->sites = kvmalloc(bytes, GFP_KERNEL);
	if (!state->sites) {
		kfree(state);
		return -ENOMEM;
	}
	memcpy(state->sites, old->sites, bytes);
	state->count = state->capacity = old->count;
	mm->context.guest_rewrite = state;
	return 0;
}

void gflux_guest_rewrite_destroy(struct mm_struct *mm)
{
	struct gflux_guest_rewrite_state *state = mm->context.guest_rewrite;

	if (state) {
		kvfree(state->sites);
		kfree(state);
		mm->context.guest_rewrite = NULL;
	}
}

#ifdef CONFIG_GFLUX_GUEST_SELFTEST
static void __init check_plan(const u8 *input, size_t length, unsigned long address,
			      const u8 *expected, int error)
{
	struct rewrite_plan plan = { };
	u8 output[64];
	size_t i;

	BUG_ON(length > sizeof(output));
	BUG_ON(analyze(input, address, length, &plan) != error);
	if (!error) {
		memcpy(output, input, length);
		for (i = 0; i < plan.count; i++) {
			struct rewrite_patch *patch = &plan.patches[i];

			BUG_ON(patch->offset + patch->length > length);
			memcpy(output + patch->offset, patch->bytes, patch->length);
		}
		BUG_ON(memcmp(output, expected, length));
	}
	kvfree(plan.patches);
}

static int __init guest_rewrite_selftest(void)
{
	static const u8 simple[] = { 0xb8, 1, 0, 0, 0, 0x0f, 0x05, 0xc3 };
	static const u8 simple_result[] = { 0xb8, 1, 0, 0, 0, 0xff, 0xd0, 0xc3 };
	static const u8 embedded[] = { 0xb8, 0x0f, 0x05, 0, 0, 0xc3 };
	static const u8 redzone[] = { 0x48, 0x8b, 0x44, 0x24, 0xf8, 0x0f, 0x05, 0xc3 };
	static const u8 redzone_result[] = { 0x48, 0x8b, 0x44, 0x24, 0xf0, 0xff, 0xd0, 0xc3 };
	static const u8 redzone_only[] = { 0x48, 0x8b, 0x44, 0x24, 0xf8, 0xc3 };
	static const u8 bad_redzone[] = { 0x48, 0x8b, 0x44, 0x24, 0x80, 0x0f, 0x05, 0xc3 };
	static const u8 sigreturn[] = { 0x48, 0xc7, 0xc0, 15, 0, 0, 0, 0x0f, 0x05 };
	static const u8 sigreturn_result[] = { 0x48, 0xc7, 0xc0, 0x20, 2, 0, 0, 0xff, 0xe0 };
	static const u8 prefixed[] = { 0xf3, 0x0f, 0x05 };
	static const u8 syscall[] = { 0x0f, 0x05 };
	static const u8 padding[] = { 0x90, 0, 0, 0 };
	static const u8 truncated[] = { 0x0f };

	check_plan(simple, sizeof(simple), PAGE_SIZE, simple_result, 0);
	check_plan(embedded, sizeof(embedded), PAGE_SIZE, embedded, 0);
	check_plan(redzone, sizeof(redzone), PAGE_SIZE, redzone_result, 0);
	check_plan(redzone_only, sizeof(redzone_only), PAGE_SIZE, redzone_only, 0);
	check_plan(bad_redzone, sizeof(bad_redzone), PAGE_SIZE, NULL, -ENOEXEC);
	check_plan(sigreturn, sizeof(sigreturn), PAGE_SIZE, sigreturn_result, 0);
	check_plan(prefixed, sizeof(prefixed), PAGE_SIZE, NULL, -ENOEXEC);
	check_plan(syscall, sizeof(syscall), PAGE_SIZE - 1, NULL, -ENOEXEC);
	check_plan(padding, sizeof(padding), PAGE_SIZE, padding, 0);
	check_plan(truncated, sizeof(truncated), PAGE_SIZE, NULL, -ENOEXEC);
	pr_info("gflux guest rewrite analysis passed: boundaries=1 redzone=1 sigreturn=1 rejection=1\n");
	return 0;
}
late_initcall(guest_rewrite_selftest);
#endif
